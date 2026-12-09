#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <libavcodec/avcodec.h>
#include <libavcodec/bsf.h>

#include "config.h"
#include "common/av_common.h"
#include "common/common.h"
#include "common/global.h"
#include "common/msg.h"
#include "demux/packet.h"
#include "demux/stheader.h"
#include "filters/f_decoder_wrapper.h"
#include "filters/filter_internal.h"
#include "options/m_config.h"
#include "options/options.h"
#include "video/dovi_stats.h"
#include "video/hwdec.h"
#include "video/mp_image.h"
#include "video/out/webos_starfish.h"

#if HAVE_LIBDOVI
#include <libdovi/rpu_parser.h>
#endif

#define REORDER_DEPTH 8
#define NAL_PREFIX_SEI 39
#define NAL_RPU 62
#define NAL_ENHANCEMENT 63

enum rewrite {
    REWRITE_NONE,
    REWRITE_TO_81,
    REWRITE_STRIP,
};

struct priv {
    struct mp_decoder public;
    struct mp_log *log;
    struct mp_codec_params *codec;
    struct mpv_global *global;
    struct starfish *starfish;
    struct m_config_cache *opts;
    struct mp_image_params params;
    AVBSFContext *bsf;
    AVPacket *in, *out;
    struct demux_packet *held;
    uint8_t *rewritten;
    size_t rewritten_cap;
    double pending[REORDER_DEPTH + 1];
    int num_pending;
    enum rewrite rewrite;
    bool strip_hdr10plus;
    bool need_keyframe;
    bool eof;
};

static const struct {
    const char *codec;
    enum starfish_video_codec id;
    const char *bsf;
} codecs[] = {
    {"h264", STARFISH_H264, "h264_mp4toannexb"},
    {"hevc", STARFISH_H265, "hevc_mp4toannexb"},
    {"vp8", STARFISH_VP8, NULL},
    {"vp9", STARFISH_VP9, NULL},
    {"av1", STARFISH_AV1, NULL},
};

static void wakeup(void *ctx)
{
    mp_filter_wakeup(ctx);
}

static bool init_bsf(struct priv *p, const char *name)
{
    const AVBitStreamFilter *filter = av_bsf_get_by_name(name);
    if (!filter || av_bsf_alloc(filter, &p->bsf) < 0)
        return false;
    AVCodecParameters *par = mp_codec_params_to_av(p->codec);
    if (!par)
        return false;
    avcodec_parameters_copy(p->bsf->par_in, par);
    avcodec_parameters_free(&par);
    p->bsf->time_base_in = mp_get_codec_timebase(p->codec);
    if (av_bsf_init(p->bsf) < 0)
        return false;
    p->in = av_packet_alloc();
    p->out = av_packet_alloc();
    return p->in && p->out;
}

static bool has_iso_config(const struct mp_codec_params *c)
{
    const uint8_t *d = c->extradata;
    int size = c->extradata_size;
    if (!size && c->lav_codecpar) {
        d = c->lav_codecpar->extradata;
        size = c->lav_codecpar->extradata_size;
    }
    return d && size >= 4 && d[0] == 1;
}

static bool convert(struct priv *p, struct demux_packet *pkt)
{
    if (!p->bsf)
        return true;
    av_packet_unref(p->out);
    mp_set_av_packet(p->in, pkt, &p->bsf->time_base_in);
    AVPacket *ref = av_packet_clone(p->in);
    mp_set_av_packet(p->in, NULL, NULL);
    bool ok = ref && av_bsf_send_packet(p->bsf, ref) >= 0 &&
              av_bsf_receive_packet(p->bsf, p->out) >= 0;
    av_packet_free(&ref);
    return ok;
}

static const uint8_t *next_start_code(const uint8_t *p, const uint8_t *end)
{
    for (; end - p >= 3; p++) {
        if (!p[0] && !p[1] && p[2] == 1)
            return p;
    }
    return end;
}

static void append(struct priv *p, size_t *len, const uint8_t *data, size_t n)
{
    if (*len + n > p->rewritten_cap) {
        p->rewritten_cap = (*len + n) * 2;
        p->rewritten = realloc(p->rewritten, p->rewritten_cap);
        MP_HANDLE_OOM(p->rewritten);
    }
    memcpy(p->rewritten + *len, data, n);
    *len += n;
}

static void append_nal(struct priv *p, size_t *len, const uint8_t *nal, size_t n)
{
    static const uint8_t start[4] = {0, 0, 0, 1};
    append(p, len, start, sizeof(start));
    append(p, len, nal, n);
}

static void count(struct priv *p, bool ok)
{
    struct mp_dovi_stats *st = p->global->dovi;
    mp_mutex_lock(&st->lock);
    if (ok)
        st->converted++;
    else
        st->convert_errors++;
    mp_mutex_unlock(&st->lock);
}

static size_t unescape(uint8_t *out, const uint8_t *in, size_t n)
{
    size_t len = 0;
    for (size_t i = 0; i < n; i++) {
        if (i >= 2 && in[i] == 3 && !in[i - 1] && !in[i - 2])
            continue;
        out[len++] = in[i];
    }
    return len;
}

static size_t escape(uint8_t *out, const uint8_t *in, size_t n)
{
    size_t len = 0;
    int zeros = 0;
    for (size_t i = 0; i < n; i++) {
        if (zeros >= 2 && in[i] <= 3) {
            out[len++] = 3;
            zeros = 0;
        }
        zeros = in[i] ? 0 : zeros + 1;
        out[len++] = in[i];
    }
    return len;
}

static bool sei_value(const uint8_t *d, size_t n, size_t *pos, size_t *value)
{
    *value = 0;
    while (*pos < n && d[*pos] == 0xff) {
        *value += 255;
        (*pos)++;
    }
    if (*pos >= n)
        return false;
    *value += d[(*pos)++];
    return true;
}

static bool append_without_hdr10plus(struct priv *p, size_t *len, const uint8_t *nal, size_t n)
{
    static const uint8_t hdr10plus[6] = {0xb5, 0x00, 0x3c, 0x00, 0x01, 0x04};
    uint8_t *raw = talloc_size(NULL, n * 3);
    uint8_t *kept = raw + n;
    size_t size = unescape(raw, nal, n);
    size_t pos = 2, used = 2;
    bool found = false, valid = size > 2;
    if (valid)
        memcpy(kept, raw, 2);
    while (valid && pos < size && raw[pos] != 0x80) {
        size_t start = pos, type, payload;
        valid = sei_value(raw, size, &pos, &type) && sei_value(raw, size, &pos, &payload) &&
                payload <= size - pos;
        if (!valid)
            break;
        if (type == 4 && payload >= sizeof(hdr10plus) &&
            !memcmp(raw + pos, hdr10plus, sizeof(hdr10plus)))
        {
            found = true;
        } else {
            memcpy(kept + used, raw + start, pos + payload - start);
            used += pos + payload - start;
        }
        pos += payload;
    }
    if (valid && found && used > 2) {
        kept[used++] = 0x80;
        uint8_t *out = talloc_size(raw, used * 3 / 2 + 1);
        append_nal(p, len, out, escape(out, kept, used));
    }
    talloc_free(raw);
    return valid && found;
}

static void filter_nal(struct priv *p, size_t *len, const uint8_t *nal, size_t n)
{
    int type = (nal[0] >> 1) & 0x3f;
    if (type == NAL_ENHANCEMENT)
        return;
    if (type == NAL_RPU) {
        if (p->rewrite == REWRITE_STRIP)
            return;
        if (p->rewrite == REWRITE_TO_81) {
#if HAVE_LIBDOVI
            DoviRpuOpaque *rpu = dovi_parse_unspec62_nalu(nal, n);
            const DoviData *out = NULL;
            const char *err = dovi_rpu_get_error(rpu);
            if (!err && dovi_convert_rpu_with_mode(rpu, 2) == 0)
                out = dovi_write_unspec62_nalu(rpu);
            if (!err)
                err = dovi_rpu_get_error(rpu);
            if (out && !err) {
                append_nal(p, len, out->data, out->len);
                count(p, true);
            } else {
                MP_WARN(p, "Dropping Dolby Vision RPU: %s\n", err ? err : "?");
                count(p, false);
            }
            if (out)
                dovi_data_free(out);
            dovi_rpu_free(rpu);
#endif
            return;
        }
    }
    if (type == NAL_PREFIX_SEI && p->strip_hdr10plus &&
        append_without_hdr10plus(p, len, nal, n))
        return;
    append_nal(p, len, nal, n);
}

static void rewrite_packet(struct priv *p, const uint8_t *data, int size,
                           const uint8_t **out, int *out_size)
{
    *out = data;
    *out_size = size;
    if (p->rewrite == REWRITE_NONE && !p->strip_hdr10plus)
        return;
    const uint8_t *end = data + size;
    const uint8_t *s = next_start_code(data, end);
    size_t len = 0;
    while (s < end) {
        const uint8_t *nal = s + 3;
        s = next_start_code(nal, end);
        const uint8_t *nal_end = s;
        while (nal_end > nal && !nal_end[-1])
            nal_end--;
        if (nal_end > nal)
            filter_nal(p, &len, nal, nal_end - nal);
    }
    if (!len)
        return;
    *out = p->rewritten;
    *out_size = len;
}

static enum starfish_submit submit(struct priv *p, struct demux_packet *pkt)
{
    const uint8_t *data = p->bsf ? p->out->data : pkt->buffer;
    int len = p->bsf ? p->out->size : pkt->len;
    rewrite_packet(p, data, len, &data, &len);
    double pts = pkt->pts != MP_NOPTS_VALUE ? pkt->pts : pkt->dts;
    return starfish_submit(p->starfish, STARFISH_VIDEO, data, len, pts);
}

static void release(void *arg)
{
}

static void emit(struct mp_filter *f)
{
    struct priv *p = f->priv;

    int best = 0;
    for (int n = 1; n < p->num_pending; n++) {
        if (p->pending[n] < p->pending[best])
            best = n;
    }
    double pts = p->pending[best];
    p->pending[best] = p->pending[--p->num_pending];

    struct mp_image t = {0};
    mp_image_set_params(&t, &p->params);
    t.planes[3] = (void *)p->starfish;
    struct mp_image *mpi = mp_image_new_custom_ref(&t, NULL, release);
    MP_HANDLE_OOM(mpi);
    mpi->pts = pts;
    mp_pin_in_write(f->ppins[1], MAKE_FRAME(MP_FRAME_VIDEO, mpi));
}

static void process(struct mp_filter *f)
{
    struct priv *p = f->priv;

    starfish_poll(p->starfish);
    m_config_cache_update(p->opts);
    starfish_set_video_delay(p->starfish, ((struct MPOpts *)p->opts->opts)->audio_delay);

    if (!mp_pin_in_needs_data(f->ppins[1]))
        return;

    if (p->num_pending > REORDER_DEPTH || (p->eof && p->num_pending)) {
        emit(f);
        return;
    }

    if (p->eof) {
        p->eof = false;
        starfish_submit_eos(p->starfish);
        mp_pin_in_write(f->ppins[1], MP_EOF_FRAME);
        return;
    }

    if (!p->held) {
        struct mp_frame frame = mp_pin_out_read(f->ppins[0]);
        if (frame.type == MP_FRAME_NONE)
            return;
        if (frame.type == MP_FRAME_EOF) {
            p->eof = true;
            mp_filter_internal_mark_progress(f);
            return;
        }
        if (frame.type != MP_FRAME_PACKET) {
            MP_ERR(p, "unexpected frame type\n");
            mp_frame_unref(&frame);
            return;
        }
        struct demux_packet *pkt = frame.data;
        if (p->need_keyframe && !pkt->keyframe) {
            talloc_free(pkt);
            mp_filter_internal_mark_progress(f);
            return;
        }
        p->need_keyframe = false;
        if (!convert(p, pkt)) {
            MP_WARN(p, "bitstream conversion failed, dropping packet\n");
            talloc_free(pkt);
            mp_filter_internal_mark_progress(f);
            return;
        }
        p->held = pkt;
    }

    switch (submit(p, p->held)) {
    case STARFISH_AGAIN:
        return;
    case STARFISH_ERROR:
        mp_filter_internal_mark_failed(f);
        return;
    case STARFISH_OK:
        break;
    }
    double pts = p->held->pts != MP_NOPTS_VALUE ? p->held->pts : p->held->dts;
    if (pts != MP_NOPTS_VALUE)
        p->pending[p->num_pending++] = pts;
    TA_FREEP(&p->held);
    mp_filter_internal_mark_progress(f);
}

static void reset(struct mp_filter *f)
{
    struct priv *p = f->priv;

    TA_FREEP(&p->held);
    p->num_pending = 0;
    p->eof = false;
    p->need_keyframe = true;
    if (p->bsf)
        av_bsf_flush(p->bsf);
    starfish_flush(p->starfish, STARFISH_VIDEO);
}

static void destroy(struct mp_filter *f)
{
    struct priv *p = f->priv;

    TA_FREEP(&p->held);
    av_bsf_free(&p->bsf);
    av_packet_free(&p->in);
    av_packet_free(&p->out);
    free(p->rewritten);
    if (p->starfish) {
        starfish_set_wakeup(p->starfish, STARFISH_VIDEO, NULL, NULL);
        starfish_close(p->starfish, STARFISH_VIDEO);
        starfish_expect(STARFISH_VIDEO, false);
        starfish_put(p->starfish);
    }
}

static const struct mp_filter_info vd_starfish_filter = {
    .name = "vd_starfish",
    .priv_size = sizeof(struct priv),
    .process = process,
    .reset = reset,
    .destroy = destroy,
};

static bool env_is(const char *name, const char *value)
{
    const char *v = getenv(name);
    return v && !strcmp(v, value);
}

static enum rewrite plan(struct mp_log *log, const struct mp_codec_params *c, bool *dv_out)
{
    *dv_out = false;
    if (c->dv_profile == 0)
        return REWRITE_NONE;
    bool tv_dv = env_is("FLUXA_WEBOS_DV", "1");
    bool tv_hdr = !env_is("FLUXA_WEBOS_HDR", "0");
    bool strip = !tv_hdr || !tv_dv || env_is("FLUXA_DV_MODE", "strip");
    if (strip) {
        if (c->dv_profile == 5) {
            mp_err(log, "Dolby Vision profile 5 cannot be shown without a Dolby Vision display\n");
            return -1;
        }
        return REWRITE_STRIP;
    }
    *dv_out = true;
    if (c->dv_profile == 7) {
#if HAVE_LIBDOVI
        return REWRITE_TO_81;
#else
        *dv_out = false;
        return REWRITE_STRIP;
#endif
    }
    return REWRITE_NONE;
}

static void fill_hdr(struct starfish_hdr *h, const struct mp_codec_params *c)
{
    const AVCodecParameters *par = c->lav_codecpar;
    bool pq = c->color.transfer == PL_COLOR_TRC_PQ;
    bool hlg = c->color.transfer == PL_COLOR_TRC_HLG;
    *h = (struct starfish_hdr){
        .type = pq ? "HDR10" : hlg ? "HLG" : "none",
        .transfer = par ? par->color_trc : pq ? 16 : hlg ? 18 : 2,
        .color_primaries = par ? par->color_primaries : 2,
        .matrix = par ? par->color_space : 2,
        .full_range = c->repr.levels == PL_COLOR_LEVELS_FULL,
    };
    const struct pl_hdr_metadata *m = &c->color.hdr;
    h->max_cll = lrintf(m->max_cll);
    h->max_fall = lrintf(m->max_fall);
    if (m->prim.red.x > 0) {
        h->has_primaries = true;
        h->primaries[0][0] = m->prim.red.x;
        h->primaries[0][1] = m->prim.red.y;
        h->primaries[1][0] = m->prim.green.x;
        h->primaries[1][1] = m->prim.green.y;
        h->primaries[2][0] = m->prim.blue.x;
        h->primaries[2][1] = m->prim.blue.y;
        h->white_point[0] = m->prim.white.x;
        h->white_point[1] = m->prim.white.y;
    }
    if (m->max_luma > 0) {
        h->has_luminance = true;
        h->min_luma = m->min_luma;
        h->max_luma = m->max_luma;
    }
}

static struct mp_decoder *create(struct mp_filter *parent,
                                 struct mp_codec_params *codec,
                                 const char *decoder)
{
    int index = -1;
    for (int n = 0; n < MP_ARRAY_SIZE(codecs); n++) {
        if (codec->codec && strcmp(codec->codec, codecs[n].codec) == 0)
            index = n;
    }
    if (index < 0 || codec->dovi_layer == 2)
        return NULL;
    if (index == 0 && codec->lav_codecpar && codec->lav_codecpar->profile == AV_PROFILE_H264_HIGH_10) {
        mp_warn(parent->log, "H.264 High 10 is not supported by the TV decoder\n");
        return NULL;
    }

    struct mp_stream_info *info = mp_filter_find_stream_info(parent);
    if (!info || !info->hwdec_devs)
        return NULL;
    struct hwdec_imgfmt_request req = {.imgfmt = IMGFMT_STARFISH};
    hwdec_devices_request_for_img_fmt(info->hwdec_devs, &req);
    struct starfish_sink *sink = (struct starfish_sink *)hwdec_devices_get_by_imgfmt_and_type(
        info->hwdec_devs, IMGFMT_STARFISH, AV_HWDEVICE_TYPE_NONE);
    if (!sink)
        return NULL;

    bool dv = false;
    enum rewrite mode = plan(parent->log, codec, &dv);
    if ((int)mode < 0)
        return NULL;

    struct mp_filter *f = mp_filter_create(parent, &vd_starfish_filter);
    if (!f)
        return NULL;
    mp_filter_add_pin(f, MP_PIN_IN, "in");
    mp_filter_add_pin(f, MP_PIN_OUT, "out");
    f->log = mp_log_new(f, parent->log, NULL);

    struct priv *p = f->priv;
    p->log = f->log;
    p->codec = codec;
    p->global = f->global;
    p->opts = m_config_cache_alloc(p, f->global, &mp_opt_root);
    p->public.f = f;
    p->need_keyframe = true;
    p->rewrite = mode;
    p->strip_hdr10plus = codecs[index].id == STARFISH_H265;

    if (codecs[index].bsf && has_iso_config(codec) && !init_bsf(p, codecs[index].bsf)) {
        MP_ERR(p, "could not set up %s\n", codecs[index].bsf);
        talloc_free(f);
        return NULL;
    }

    int w = codec->lav_codecpar && codec->lav_codecpar->width ? codec->lav_codecpar->width : codec->disp_w;
    int h = codec->lav_codecpar && codec->lav_codecpar->height ? codec->lav_codecpar->height : codec->disp_h;
    if (w <= 0 || h <= 0) {
        talloc_free(f);
        return NULL;
    }

    p->starfish = starfish_get(f->log);
    if (!p->starfish) {
        talloc_free(f);
        return NULL;
    }
    starfish_expect(STARFISH_VIDEO, true);
    starfish_set_wakeup(p->starfish, STARFISH_VIDEO, wakeup, f);

    struct starfish_hdr hdr;
    bool hdr_video = dv || codec->color.transfer == PL_COLOR_TRC_PQ ||
                     codec->color.transfer == PL_COLOR_TRC_HLG;
    if (hdr_video)
        fill_hdr(&hdr, codec);

    struct starfish_video_info vi = {
        .codec = codecs[index].id,
        .w = w,
        .h = h,
        .fps_num = codec->fps > 0 ? lrint(codec->fps * 1000) : 0,
        .fps_den = codec->fps > 0 ? 1000 : 0,
        .dv_profile = dv ? (codec->dv_profile == 7 ? 8 : codec->dv_profile) : 0,
        .hdr = hdr_video ? &hdr : NULL,
    };
    if (!starfish_video_open(p->starfish, &vi)) {
        talloc_free(f);
        return NULL;
    }

    p->params = (struct mp_image_params){
        .imgfmt = IMGFMT_STARFISH,
        .w = codec->disp_w > 0 ? codec->disp_w : w,
        .h = codec->disp_h > 0 ? codec->disp_h : h,
        .p_w = codec->par_w > 0 ? codec->par_w : 1,
        .p_h = codec->par_h > 0 ? codec->par_h : 1,
        .color = codec->color,
        .repr = codec->repr,
        .chroma_location = codec->chroma_location,
        .rotate = codec->rotate,
    };
    MP_VERBOSE(p, "%s %dx%d on the TV video pipeline\n", codec->codec, w, h);
    return &p->public;
}

const struct mp_decoder_fns vd_starfish = {
    .create = create,
};
