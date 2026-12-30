/*
 * Copyright (C) 2012 Naoya OYAMA
 *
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

#include <string.h>
#include <assert.h>

#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/intreadwrite.h>
#include <libavutil/opt.h>
#include <math.h>

#include "audio/aframe.h"
#include "audio/chmap_avchannel.h"
#include "audio/format.h"
#include "common/av_common.h"
#include "common/codecs.h"
#include "common/msg.h"
#include "demux/packet.h"
#include "demux/stheader.h"
#include "filters/f_decoder_wrapper.h"
#include "filters/filter_internal.h"
#include "options/options.h"

#define OUTBUF_SIZE 65536
#define TRUEHD_MAJOR_SYNC_WARN_INTERVAL 6000

struct raw_params {
    int format;
    int rate;
    int channels;
    uint8_t adts[7];
    bool have_adts;
};

struct spdifContext {
    struct mp_log   *log;
    struct mp_codec_params *codec;
    enum AVCodecID   codec_id;
    AVFormatContext *lavf_ctx;
    AVPacket        *avpkt;
    int              out_buffer_len;
    uint8_t          out_buffer[OUTBUF_SIZE];
    bool             need_close;
    bool             use_dts_hd;
    bool             raw;
    struct raw_params raw_params;
    bool             codec_params_probed;
    int              codec_profile;
    int              codec_rate;
    unsigned int     dropped_startup_packets;
    struct mp_aframe *fmt;
    int              sstride;
    struct mp_aframe_pool *pool;

    struct mp_decoder public;
};

#if LIBAVFORMAT_VERSION_MAJOR < 61
static int write_packet(void *p, uint8_t *buf, int buf_size)
#else
static int write_packet(void *p, const uint8_t *buf, int buf_size)
#endif
{
    struct spdifContext *ctx = p;

    int buffer_left = OUTBUF_SIZE - ctx->out_buffer_len;
    if (buf_size > buffer_left) {
        MP_ERR(ctx, "spdif packet too large.\n");
        buf_size = buffer_left;
    }

    memcpy(&ctx->out_buffer[ctx->out_buffer_len], buf, buf_size);
    ctx->out_buffer_len += buf_size;
    return buf_size;
}

static void close_lavf_context(struct spdifContext *spdif_ctx, bool write_trailer)
{
    AVFormatContext *lavf_ctx  = spdif_ctx->lavf_ctx;

    if (lavf_ctx) {
        if (write_trailer && spdif_ctx->need_close)
            av_write_trailer(lavf_ctx);
        if (lavf_ctx->pb)
            av_freep(&lavf_ctx->pb->buffer);
        avio_context_free(&lavf_ctx->pb);
        avformat_free_context(lavf_ctx);
        spdif_ctx->lavf_ctx = NULL;
    }
    spdif_ctx->need_close = false;
    TA_FREEP(&spdif_ctx->fmt);
}

// (called on both filter destruction _and_ if lavf fails to init)
static void ad_spdif_destroy(struct mp_filter *da)
{
    struct spdifContext *spdif_ctx = da->priv;

    close_lavf_context(spdif_ctx, true);
    mp_free_av_packet(&spdif_ctx->avpkt);
}

static void ad_spdif_reset(struct mp_filter *da)
{
    struct spdifContext *spdif_ctx = da->priv;

    close_lavf_context(spdif_ctx, false);
    spdif_ctx->dropped_startup_packets = 0;
}

static bool truehd_has_major_sync(const AVPacket *pkt)
{
    return pkt->size >= 8 && AV_RB32(pkt->data + 4) == 0xf8726fba;
}

static void determine_codec_params(struct mp_filter *da, AVPacket *pkt,
                                   int *out_profile, int *out_rate)
{
    struct spdifContext *spdif_ctx = da->priv;
    int profile = AV_PROFILE_UNKNOWN;
    AVCodecContext *ctx = NULL;
    AVFrame *frame = NULL;

    AVCodecParserContext *parser = av_parser_init(spdif_ctx->codec_id);
    if (parser) {
        // Don't make it wait for the next frame.
        parser->flags |= PARSER_FLAG_COMPLETE_FRAMES;

        ctx = avcodec_alloc_context3(NULL);
        if (!ctx) {
            av_parser_close(parser);
            goto done;
        }

        uint8_t *d = NULL;
        int s = 0;
        if (av_parser_parse2(parser, ctx, &d, &s, pkt->data, pkt->size, 0, 0, 0) > 0) {
            *out_profile = profile = ctx->profile;
            *out_rate = ctx->sample_rate;
            spdif_ctx->codec->codec_profile = avcodec_profile_name(spdif_ctx->codec_id, profile);
        }

        avcodec_free_context(&ctx);
        av_parser_close(parser);
    }

    if (profile != AV_PROFILE_UNKNOWN)
        return;

    const AVCodec *codec = avcodec_find_decoder(spdif_ctx->codec_id);
    if (!codec)
        goto done;

    frame = av_frame_alloc();
    if (!frame)
        goto done;

    ctx = avcodec_alloc_context3(codec);
    if (!ctx)
        goto done;

    if (avcodec_open2(ctx, codec, NULL) < 0)
        goto done;

    if (avcodec_send_packet(ctx, pkt) < 0)
        goto done;
    if (avcodec_receive_frame(ctx, frame) < 0)
        goto done;

    *out_profile = profile = ctx->profile;
    *out_rate = ctx->sample_rate;

    struct mp_codec_params *c = spdif_ctx->codec;
    c->codec_profile = av_get_profile_name(ctx->codec, ctx->profile);
    if (!c->codec_profile)
        c->codec_profile = avcodec_profile_name(ctx->codec_id, ctx->profile);
    c->codec = ctx->codec_descriptor->name;
    c->codec_desc = ctx->codec_descriptor->long_name;
    mp_chmap_from_av_layout(&c->channels, &ctx->ch_layout);

done:
    av_frame_free(&frame);
    avcodec_free_context(&ctx);
}

static bool dts_profile_maybe_hd(int profile)
{
    return profile == AV_PROFILE_DTS_HD_HRA ||
           profile == AV_PROFILE_DTS_HD_MA  ||
           profile == AV_PROFILE_DTS_HD_MA_X ||
           profile == AV_PROFILE_DTS_HD_MA_X_IMAX ||
           profile == AV_PROFILE_UNKNOWN;
}

// Some codecs do not need every probed value for spdif muxer setup.
static bool codec_params_warning_needed(struct spdifContext *spdif_ctx,
                                        int profile, int rate)
{
    switch (spdif_ctx->codec_id) {
    case AV_CODEC_ID_DTS:
        if (spdif_ctx->use_dts_hd && dts_profile_maybe_hd(profile))
            return profile == AV_PROFILE_UNKNOWN;

        return rate <= 0;
    case AV_CODEC_ID_AC3:
        return rate <= 0;
    default:
        return false;
    }
}

static bool parse_raw(struct mp_codec_params *c, struct raw_params *r)
{
    static const int rates[] = {
        96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000,
        11025, 8000, 7350,
    };

    *r = (struct raw_params){
        .rate = c->samplerate,
        .channels = c->channels.num,
    };

    if (strcmp(c->codec, "mp3") == 0) {
        r->format = AF_FORMAT_S_MP3_RAW;
        return r->rate > 0 && r->channels >= 1 && r->channels <= 2;
    }

    r->format = AF_FORMAT_S_AAC_RAW;
    if (!c->extradata_size) {
        int profile = c->lav_codecpar ? c->lav_codecpar->profile : AV_PROFILE_UNKNOWN;
        if (profile == AV_PROFILE_AAC_HE)
            r->format = AF_FORMAT_S_AAC_HE_RAW;
        if (profile == AV_PROFILE_AAC_HE_V2)
            r->format = AF_FORMAT_S_AAC_HE_V2_RAW;
        return r->rate > 0 && r->channels >= 1 && r->channels <= 8;
    }

    if (c->extradata_size < 2)
        return false;
    uint8_t *e = c->extradata;
    int type = e[0] >> 3;
    int freq = ((e[0] & 7) << 1) | (e[1] >> 7);
    int chans = (e[1] >> 3) & 15;
    if (freq >= MP_ARRAY_SIZE(rates) || chans < 1 || chans > 7)
        return false;
    r->rate = rates[freq];
    r->channels = chans == 7 ? 8 : chans;

    if (type == 5 || type == 29) {
        if (c->extradata_size < 3)
            return false;
        int ext = ((e[1] & 7) << 1) | (e[2] >> 7);
        if (ext >= MP_ARRAY_SIZE(rates))
            return false;
        r->rate = rates[ext];
        r->format = AF_FORMAT_S_AAC_HE_RAW;
        if (type == 29) {
            r->format = AF_FORMAT_S_AAC_HE_V2_RAW;
            r->channels = 2;
        }
    } else if (type != 2) {
        return false;
    }

    uint8_t *h = r->adts;
    h[0] = 0xFF;
    h[1] = 0xF1;
    h[2] = (1 << 6) | (freq << 2) | (chans >> 2);
    h[3] = (chans & 3) << 6;
    h[4] = 0;
    h[5] = 0x1F;
    h[6] = 0xFC;
    r->have_adts = true;
    return true;
}

static struct mp_aframe *pack_raw(struct mp_filter *da, struct demux_packet *mpkt)
{
    struct spdifContext *ctx = da->priv;
    struct raw_params *r = &ctx->raw_params;

    if (!ctx->fmt) {
        ctx->fmt = mp_aframe_create();
        talloc_steal(ctx, ctx->fmt);
        struct mp_chmap chmap;
        mp_chmap_from_channels(&chmap, r->channels);
        mp_aframe_set_chmap(ctx->fmt, &chmap);
        mp_aframe_set_format(ctx->fmt, r->format);
        mp_aframe_set_rate(ctx->fmt, r->rate);
        ctx->sstride = mp_aframe_get_sstride(ctx->fmt);
    }

    int align = af_format_sample_alignment(r->format);
    int samples = r->format == AF_FORMAT_S_MP3_RAW ? 1152 : align;
    if (mpkt->duration > 0)
        samples = lrint(mpkt->duration * r->rate);
    samples = MPMAX((samples + align - 1) / align * align, align);

    bool adts = r->have_adts &&
                !(mpkt->len >= 2 && mpkt->buffer[0] == 0xFF &&
                  (mpkt->buffer[1] & 0xF0) == 0xF0);
    int size = mpkt->len + (adts ? 7 : 0);
    while (size + 8 > samples * ctx->sstride)
        samples += align;

    struct mp_aframe *out = mp_aframe_new_ref(ctx->fmt);
    if (mp_aframe_pool_allocate(ctx->pool, out, samples) < 0) {
        talloc_free(out);
        return NULL;
    }
    uint8_t **data = mp_aframe_get_data_rw(out);
    if (!data) {
        talloc_free(out);
        return NULL;
    }
    uint8_t *d = data[0];
    memset(d, 0, samples * ctx->sstride);
    AV_WL32(d, size);
    AV_WL32(d + 4, samples);
    d += 8;
    if (adts) {
        memcpy(d, r->adts, 7);
        d[3] |= size >> 11;
        d[4] = (size >> 3) & 0xFF;
        d[5] |= (size & 7) << 5;
        d += 7;
    }
    memcpy(d, mpkt->buffer, mpkt->len);
    mp_aframe_set_pts(out, mpkt->pts);
    return out;
}

static int init_filter(struct mp_filter *da)
{
    struct spdifContext *spdif_ctx = da->priv;

    AVPacket *pkt = spdif_ctx->avpkt;

    if (!spdif_ctx->codec_params_probed) {
        spdif_ctx->codec_profile = AV_PROFILE_UNKNOWN;
        determine_codec_params(da, pkt, &spdif_ctx->codec_profile,
                               &spdif_ctx->codec_rate);
        spdif_ctx->codec_params_probed = true;
        MP_VERBOSE(da, "In: profile=%d samplerate=%d\n",
                   spdif_ctx->codec_profile, spdif_ctx->codec_rate);
        if (codec_params_warning_needed(spdif_ctx, spdif_ctx->codec_profile,
                                        spdif_ctx->codec_rate))
            MP_WARN(da, "Failed to parse codec parameters.\n");
    }

    int profile = spdif_ctx->codec_profile;
    int c_rate = spdif_ctx->codec_rate;

    AVFormatContext *lavf_ctx  = avformat_alloc_context();
    if (!lavf_ctx)
        goto fail;

    spdif_ctx->lavf_ctx = lavf_ctx;

    lavf_ctx->oformat = av_guess_format("spdif", NULL, NULL);
    if (!lavf_ctx->oformat)
        goto fail;

    void *buffer = av_mallocz(OUTBUF_SIZE);
    MP_HANDLE_OOM(buffer);
    lavf_ctx->pb = avio_alloc_context(buffer, OUTBUF_SIZE, 1, spdif_ctx, NULL,
                                      write_packet, NULL);
    if (!lavf_ctx->pb) {
        av_free(buffer);
        goto fail;
    }

    // Request minimal buffering
    lavf_ctx->pb->direct = 1;

    AVStream *stream = avformat_new_stream(lavf_ctx, 0);
    if (!stream)
        goto fail;

    stream->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
    stream->codecpar->codec_id   = spdif_ctx->codec_id;

    AVDictionary *format_opts = NULL;

    spdif_ctx->fmt = mp_aframe_create();
    talloc_steal(spdif_ctx, spdif_ctx->fmt);

    int num_channels = 0;
    int sample_format = 0;
    int samplerate = 0;
    switch (spdif_ctx->codec_id) {
    case AV_CODEC_ID_AAC:
        sample_format                   = AF_FORMAT_S_AAC;
        samplerate                      = 48000;
        num_channels                    = 2;
        break;
    case AV_CODEC_ID_AC3:
        sample_format                   = AF_FORMAT_S_AC3;
        samplerate                      = c_rate > 0 ? c_rate : 48000;
        num_channels                    = 2;
        break;
    case AV_CODEC_ID_DTS: {
        // Apparently, DTS-HD over SPDIF is specified to be 7.1 (8 channels)
        // for DTS-HD MA, and stereo (2 channels) for DTS-HD HRA. The bit
        // streaming rate as well as the signaled channel count are defined
        // based on this value.
        int dts_hd_spdif_channel_count = profile == AV_PROFILE_DTS_HD_HRA ?
                                         2 : 8;
        if (spdif_ctx->use_dts_hd && dts_profile_maybe_hd(profile)) {
            av_dict_set_int(&format_opts, "dtshd_rate",
                            dts_hd_spdif_channel_count * 96000, 0);
            sample_format               = AF_FORMAT_S_DTSHD;
            samplerate                  = 192000;
            num_channels                = dts_hd_spdif_channel_count;
        } else {
            sample_format               = AF_FORMAT_S_DTS;
            samplerate                  = c_rate > 44100 ? 48000 : 44100;
            num_channels                = 2;
        }
        break;
    }
    case AV_CODEC_ID_EAC3:
        sample_format                   = AF_FORMAT_S_EAC3;
        samplerate                      = 192000;
        num_channels                    = 2;
        break;
    case AV_CODEC_ID_MP3:
        sample_format                   = AF_FORMAT_S_MP3;
        samplerate                      = 48000;
        num_channels                    = 2;
        break;
    case AV_CODEC_ID_TRUEHD:
        sample_format                   = AF_FORMAT_S_TRUEHD;
        samplerate                      = 192000;
        num_channels                    = 8;
        break;
    default:
        abort();
    }

    stream->codecpar->sample_rate = samplerate;

    struct mp_chmap chmap;
    mp_chmap_from_channels(&chmap, num_channels);
    mp_aframe_set_chmap(spdif_ctx->fmt, &chmap);
    mp_aframe_set_format(spdif_ctx->fmt, sample_format);
    mp_aframe_set_rate(spdif_ctx->fmt, samplerate);

    spdif_ctx->sstride = mp_aframe_get_sstride(spdif_ctx->fmt);

    if (avformat_write_header(lavf_ctx, &format_opts) < 0) {
        MP_FATAL(da, "libavformat spdif initialization failed.\n");
        av_dict_free(&format_opts);
        goto fail;
    }
    av_dict_free(&format_opts);

    spdif_ctx->need_close = true;

    return 0;

fail:
    ad_spdif_destroy(da);
    mp_filter_internal_mark_failed(da);
    return -1;
}

static void ad_spdif_process(struct mp_filter *da)
{
    struct spdifContext *spdif_ctx = da->priv;

    if (!mp_pin_can_transfer_data(da->ppins[1], da->ppins[0]))
        return;

    struct mp_frame inframe = mp_pin_out_read(da->ppins[0]);
    if (inframe.type == MP_FRAME_EOF) {
        mp_pin_in_write(da->ppins[1], inframe);
        return;
    } else if (inframe.type != MP_FRAME_PACKET) {
        if (inframe.type) {
            MP_ERR(da, "unknown frame type\n");
            mp_filter_internal_mark_failed(da);
        }
        return;
    }

    struct demux_packet *mpkt = inframe.data;
    struct mp_aframe *out = NULL;
    double pts = mpkt->pts;
    bool drop_packet = false;

    if (spdif_ctx->raw) {
        out = pack_raw(da, mpkt);
        goto done;
    }

    if (!spdif_ctx->avpkt) {
        spdif_ctx->avpkt = av_packet_alloc();
        MP_HANDLE_OOM(spdif_ctx->avpkt);
    }
    mp_set_av_packet(spdif_ctx->avpkt, mpkt, NULL);
    spdif_ctx->avpkt->pts = spdif_ctx->avpkt->dts = 0;
    if (!spdif_ctx->lavf_ctx) {
        // A fresh TrueHD spdif muxer needs a major sync to initialize its
        // stream parameters, so wait for major sync before initializing.
        if (spdif_ctx->codec_id == AV_CODEC_ID_TRUEHD &&
            !truehd_has_major_sync(spdif_ctx->avpkt))
        {
            spdif_ctx->dropped_startup_packets++;
            if (spdif_ctx->dropped_startup_packets %
                TRUEHD_MAJOR_SYNC_WARN_INTERVAL == 0)
            {
                MP_WARN(da, "Still waiting for TrueHD major sync after "
                         "dropping %u packets.\n",
                        spdif_ctx->dropped_startup_packets);
            }
            drop_packet = true;
            goto done;
        }
        if (init_filter(da) < 0)
            goto done;
        mp_assert(spdif_ctx->avpkt);
        mp_assert(spdif_ctx->lavf_ctx);
    }

    spdif_ctx->out_buffer_len  = 0;
    int ret = av_write_frame(spdif_ctx->lavf_ctx, spdif_ctx->avpkt);
    avio_flush(spdif_ctx->lavf_ctx->pb);
    if (ret < 0) {
        MP_ERR(da, "spdif mux error: '%s'\n", mp_strerror(AVUNERROR(ret)));
        goto done;
    }
    if (spdif_ctx->dropped_startup_packets) {
        MP_VERBOSE(da, "dropped %u TrueHD packet%s before major sync\n",
                   spdif_ctx->dropped_startup_packets,
                   spdif_ctx->dropped_startup_packets == 1 ? "" : "s");
        spdif_ctx->dropped_startup_packets = 0;
    }

    out = mp_aframe_new_ref(spdif_ctx->fmt);
    int samples = spdif_ctx->out_buffer_len / spdif_ctx->sstride;
    if (mp_aframe_pool_allocate(spdif_ctx->pool, out, samples) < 0) {
        TA_FREEP(&out);
        goto done;
    }

    uint8_t **data = mp_aframe_get_data_rw(out);
    if (!data) {
        TA_FREEP(&out);
        goto done;
    }

    memcpy(data[0], spdif_ctx->out_buffer, spdif_ctx->out_buffer_len);
    mp_aframe_set_pts(out, pts);

done:
    talloc_free(mpkt);
    if (out) {
        mp_pin_in_write(da->ppins[1], MAKE_FRAME(MP_FRAME_AUDIO, out));
    } else if (drop_packet) {
        mp_filter_internal_mark_progress(da);
    } else {
        mp_filter_internal_mark_failed(da);
    }
}

static const int codecs[] = {
    AV_CODEC_ID_AAC,
    AV_CODEC_ID_AC3,
    AV_CODEC_ID_DTS,
    AV_CODEC_ID_EAC3,
    AV_CODEC_ID_MP3,
    AV_CODEC_ID_TRUEHD,
    AV_CODEC_ID_NONE
};

static bool find_codec(const char *name)
{
    for (int n = 0; codecs[n] != AV_CODEC_ID_NONE; n++) {
        const char *format = mp_codec_from_av_codec_id(codecs[n]);
        if (format && name && strcmp(format, name) == 0)
            return true;
    }
    return false;
}

// codec is the libavcodec name of the source audio codec.
// pref is a ","-separated list of names, some of them which do not match with
// libavcodec names (like dts-hd).
struct mp_decoder_list *select_spdif_codec(struct mp_codec_params *c, const char *pref)
{
    const char *codec = c->codec;
    struct mp_decoder_list *list = talloc_zero(NULL, struct mp_decoder_list);

    if (!find_codec(codec))
        return list;

    bool spdif_allowed = false, dts_hd_allowed = false, offload = false;
    bstr sel = bstr0(pref);
    while (sel.len) {
        bstr decoder;
        bstr_split_tok(sel, ",", &decoder, &sel);
        if (decoder.len) {
            if (bstr_equals0(decoder, codec))
                spdif_allowed = true;
            if (bstr_equals0(decoder, "dts-hd") && strcmp(codec, "dts") == 0)
                spdif_allowed = dts_hd_allowed = true;
            if (bstr_equals0(decoder, "offload"))
                offload = true;
        }
    }

    struct raw_params raw;
    if (offload && (strcmp(codec, "aac") == 0 || strcmp(codec, "mp3") == 0) &&
        parse_raw(c, &raw))
    {
        char name[80];
        snprintf(name, sizeof(name), "spdif_raw_%s", codec);
        mp_add_decoder(list, codec, name, "compressed offload pass-through");
        return list;
    }

    if (!spdif_allowed)
        return list;

    const char *suffix_name = dts_hd_allowed ? "dts_hd" : codec;
    char name[80];
    snprintf(name, sizeof(name), "spdif_%s", suffix_name);
    mp_add_decoder(list, codec, name,
                   "libavformat/spdifenc audio pass-through decoder");
    return list;
}

static const struct mp_filter_info ad_spdif_filter = {
    .name = "ad_spdif",
    .priv_size = sizeof(struct spdifContext),
    .process = ad_spdif_process,
    .reset = ad_spdif_reset,
    .destroy = ad_spdif_destroy,
};

static struct mp_decoder *create(struct mp_filter *parent,
                                 struct mp_codec_params *codec,
                                 const char *decoder)
{
    struct mp_filter *da = mp_filter_create(parent, &ad_spdif_filter);
    if (!da)
        return NULL;

    mp_filter_add_pin(da, MP_PIN_IN, "in");
    mp_filter_add_pin(da, MP_PIN_OUT, "out");

    da->log = mp_log_new(da, parent->log, NULL);

    struct spdifContext *spdif_ctx = da->priv;
    spdif_ctx->log = da->log;
    spdif_ctx->codec = codec;
    spdif_ctx->pool = mp_aframe_pool_create(spdif_ctx);
    spdif_ctx->public.f = da;

    if (strcmp(decoder, "spdif_dts_hd") == 0)
        spdif_ctx->use_dts_hd = true;
    if (strncmp(decoder, "spdif_raw_", 10) == 0)
        spdif_ctx->raw = parse_raw(codec, &spdif_ctx->raw_params);

    spdif_ctx->codec_id = mp_codec_to_av_codec_id(codec->codec);


    if (spdif_ctx->codec_id == AV_CODEC_ID_NONE) {
        talloc_free(da);
        return NULL;
    }

    const AVCodecDescriptor *desc = avcodec_descriptor_get(spdif_ctx->codec_id);
    if (desc)
        codec->codec_desc = desc->long_name;

    return &spdif_ctx->public;
}

const struct mp_decoder_fns ad_spdif = {
    .create = create,
};
