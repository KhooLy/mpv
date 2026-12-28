/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * mpv is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with mpv.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <math.h>
#include <stdio.h>
#include <string.h>

#include <libavcodec/avcodec.h>
#include <libplacebo/colorspace.h>

#include "common/common.h"
#include "misc/thread_tools.h"
#include "mpv_talloc.h"
#include "osdep/io.h"
#include "osdep/timer.h"
#include "thumbnail.h"

#define SHEET_SIDE 5
#define SHEET_TILES (SHEET_SIDE * SHEET_SIDE)
#define SHEET_QUALITY 4

#define MAGIC "mpvthum1"

struct sheet_header {
    char magic[8];
    double interval, step;
    int32_t width, max_count, keyframes;
    int32_t w, h, count, sys, present, timed;
    int32_t reserved;
};

static void copy_tile(struct thumb_sheets *s, AVFrame *frame, int tile, uint8_t *buf,
                      bool store)
{
    for (int n = 0; n < 3; n++) {
        int w = n ? s->w / 2 : s->w, h = n ? s->h / 2 : s->h;
        uint8_t *at = frame->data[n] + tile / SHEET_SIDE * h * frame->linesize[n] +
                      tile % SHEET_SIDE * w;
        for (int y = 0; y < h; y++, at += frame->linesize[n], buf += w)
            memcpy(store ? at : buf, store ? buf : at, w);
    }
}

static AVPacket *encode_sheet(struct thumb_sheets *s, const int32_t *index, int tiles)
{
    const AVCodec *codec = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
    AVCodecContext *avctx = codec ? avcodec_alloc_context3(codec) : NULL;
    AVFrame *frame = av_frame_alloc();
    AVPacket *pkt = av_packet_alloc();
    bool ok = false;
    if (!avctx || !frame || !pkt)
        goto done;
    frame->format = avctx->pix_fmt = AV_PIX_FMT_YUV420P;
    frame->width = avctx->width = SHEET_SIDE * s->w;
    frame->height = avctx->height = (tiles + SHEET_SIDE - 1) / SHEET_SIDE * s->h;
    frame->color_range = avctx->color_range = AVCOL_RANGE_MPEG;
    avctx->strict_std_compliance = FF_COMPLIANCE_UNOFFICIAL;
    avctx->time_base = (AVRational){1, 1};
    avctx->thread_count = 1;
    avctx->flags |= AV_CODEC_FLAG_QSCALE;
    frame->quality = avctx->global_quality = SHEET_QUALITY * FF_QP2LAMBDA;
    if (avcodec_open2(avctx, codec, NULL) < 0 || av_frame_get_buffer(frame, 0) < 0)
        goto done;
    memset(frame->data[0], 16, frame->linesize[0] * frame->height);
    for (int n = 1; n < 3; n++)
        memset(frame->data[n], 128, frame->linesize[n] * frame->height / 2);
    for (int i = 0; i < tiles; i++)
        copy_tile(s, frame, i, s->slots[index[i]], true);
    ok = avcodec_send_frame(avctx, frame) >= 0 && avcodec_receive_packet(avctx, pkt) >= 0;
done:
    av_frame_free(&frame);
    avcodec_free_context(&avctx);
    if (!ok)
        av_packet_free(&pkt);
    return pkt;
}

static AVFrame *decode_sheet(uint8_t *data, int size)
{
    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_MJPEG);
    AVCodecContext *avctx = codec ? avcodec_alloc_context3(codec) : NULL;
    AVFrame *frame = av_frame_alloc();
    AVPacket *pkt = av_packet_alloc();
    bool ok = false;
    if (avctx && frame && pkt) {
        avctx->thread_count = 1;
        pkt->data = data;
        pkt->size = size;
        ok = avcodec_open2(avctx, codec, NULL) >= 0 &&
             avcodec_send_packet(avctx, pkt) >= 0 &&
             avcodec_receive_frame(avctx, frame) >= 0;
    }
    av_packet_free(&pkt);
    avcodec_free_context(&avctx);
    if (!ok)
        av_frame_free(&frame);
    return frame;
}

bool thumb_sheets_save(struct thumb_sheets *s, const char *path, struct mp_cancel *cancel)
{
    void *tmp = talloc_new(NULL);
    int32_t *index = talloc_array(tmp, int32_t, s->count);
    struct sheet_header head = {
        .interval = s->interval, .step = s->step,
        .width = s->width, .max_count = s->max_count, .keyframes = s->keyframes,
        .w = s->w, .h = s->h, .count = s->count, .sys = s->sys, .timed = !!s->times,
    };
    memcpy(head.magic, MAGIC, sizeof(head.magic));
    for (int i = 0; i < s->count; i++) {
        if (s->slots[i])
            index[head.present++] = i;
    }
    char *part = talloc_asprintf(tmp, "%s.%llx.tmp", path, (unsigned long long)mp_time_ns());
    FILE *f = head.present ? fopen(part, "wb") : NULL;
    if (!f) {
        talloc_free(tmp);
        return false;
    }
    bool ok = fwrite(&head, sizeof(head), 1, f) == 1;
    if (s->times)
        ok = ok && fwrite(s->times, sizeof(double), s->count, f) == s->count;
    ok = ok && fwrite(index, sizeof(int32_t), head.present, f) == head.present;
    for (int i = 0; ok && i < head.present; i += SHEET_TILES) {
        AVPacket *pkt = NULL;
        if (!cancel || !mp_cancel_test(cancel))
            pkt = encode_sheet(s, index + i, MPMIN(SHEET_TILES, head.present - i));
        int32_t size = pkt ? pkt->size : 0;
        ok = pkt && fwrite(&size, sizeof(size), 1, f) == 1 &&
             fwrite(pkt->data, 1, size, f) == size;
        av_packet_free(&pkt);
    }
    ok = fclose(f) == 0 && ok;
    ok = ok && rename(part, path) == 0;
    if (!ok)
        unlink(part);
    talloc_free(tmp);
    return ok;
}

static bool header_valid(const struct sheet_header *h)
{
    return !memcmp(h->magic, MAGIC, sizeof(h->magic)) &&
           h->w >= 16 && h->w <= 1920 && !(h->w & 1) &&
           h->h >= 16 && h->h <= 7680 && !(h->h & 1) &&
           h->count > 0 && h->count <= 100000 &&
           h->present > 0 && h->present <= h->count &&
           isfinite(h->step) && h->step > 0 &&
           h->sys >= 0 && h->sys < PL_COLOR_SYSTEM_RGB;
}

struct thumb_sheets *thumb_sheets_load(const char *path, int64_t budget)
{
    struct sheet_header head;
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    struct thumb_sheets *s = talloc_zero(NULL, struct thumb_sheets);
    uint8_t *data = NULL;
    bool ok = false;
    if (fread(&head, sizeof(head), 1, f) != 1 || !header_valid(&head))
        goto done;
    *s = (struct thumb_sheets){
        .interval = head.interval, .step = head.step,
        .width = head.width, .max_count = head.max_count, .keyframes = head.keyframes,
        .w = head.w, .h = head.h, .count = head.count, .sys = head.sys,
    };
    size_t slot_size = s->w * s->h * 3 / 2;
    if ((int64_t)slot_size * head.present > budget)
        goto done;
    s->slots = talloc_zero_array(s, uint8_t *, s->count);
    if (head.timed) {
        s->times = talloc_array(s, double, s->count);
        if (fread(s->times, sizeof(double), s->count, f) != s->count)
            goto done;
    }
    int32_t *index = talloc_array(s, int32_t, head.present);
    if (fread(index, sizeof(int32_t), head.present, f) != head.present)
        goto done;
    for (int i = 0; i < head.present; i++) {
        if (index[i] < 0 || index[i] >= s->count || (i && index[i] <= index[i - 1]))
            goto done;
    }
    for (int i = 0; i < head.present; i += SHEET_TILES) {
        int tiles = MPMIN(SHEET_TILES, head.present - i);
        int32_t size;
        if (fread(&size, sizeof(size), 1, f) != 1 || size <= 0 || size > 64 * 1024 * 1024)
            goto done;
        av_free(data);
        data = av_mallocz(size + AV_INPUT_BUFFER_PADDING_SIZE);
        if (!data || fread(data, 1, size, f) != size)
            goto done;
        AVFrame *frame = decode_sheet(data, size);
        bool fits = frame && frame->width == SHEET_SIDE * s->w &&
                    frame->height == (tiles + SHEET_SIDE - 1) / SHEET_SIDE * s->h &&
                    (frame->format == AV_PIX_FMT_YUV420P || frame->format == AV_PIX_FMT_YUVJ420P);
        for (int n = 0; fits && n < tiles; n++) {
            uint8_t *buf = talloc_size(s->slots, slot_size);
            copy_tile(s, frame, n, buf, false);
            s->slots[index[i + n]] = buf;
        }
        av_frame_free(&frame);
        if (!fits)
            goto done;
    }
    s->present = head.present;
    ok = true;
done:
    av_free(data);
    fclose(f);
    if (!ok)
        TA_FREEP(&s);
    return s;
}
