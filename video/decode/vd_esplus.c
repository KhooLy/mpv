#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <libavcodec/avcodec.h>
#include <libavcodec/bsf.h>
#include <libavutil/opt.h>

#include "common/av_common.h"
#include "common/common.h"
#include "common/msg.h"
#include "demux/packet.h"
#include "demux/stheader.h"
#include "filters/f_decoder_wrapper.h"
#include "filters/filter_internal.h"
#include "video/hwdec.h"
#include "video/mp_image.h"
#include "video/out/tizen_esplus.h"
#include "video/out/tizen_hdr10plus.h"

#define REORDER_DEPTH 8

struct priv {
    struct mp_decoder public;
    struct mp_log *log;
    struct mp_codec_params *codec;
    struct esplus *esplus;
    struct mp_image_params params;
    AVBSFContext *bsf;
    AVBSFContext *retime; // writes another picture rate into the headers
    AVPacket *retimed;
    int rate;             // 0: the headers stay as they are
    bool use_retimed;
    int w, h;
    AVPacket *in, *out;
    struct demux_packet *held;
    double pending[REORDER_DEPTH + 1];
    int num_pending;
    bool need_keyframe;
    bool eof;
    struct esplus_hdr10p *hdr10p; // Dolby Vision: its brightness data as HDR10+
    const uint8_t *send;          // the bytes for `held`
    int send_len;
};

static const struct {
    const char *codec;
    int mime;
    const char *bsf;
} codecs[] = {
    {"h263", 1, NULL},
    {"h263p", 1, NULL},
    {"h264", 2, "h264_mp4toannexb"},
    {"hevc", 3, "hevc_mp4toannexb"},
    {"mpeg1video", 4, NULL},
    {"mpeg2video", 5, NULL},
    {"mpeg4", 6, NULL},
    {"vp8", 7, NULL},
    {"vp9", 8, NULL},
    {"wmv3", 9, NULL},
    {"vc1", 9, NULL},
    {"av1", 10, NULL},
    {"mjpeg", 11, NULL},
    {"vvc", 12, "vvc_mp4toannexb"},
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

// The TV copies the pictures for the app at the rate the headers give. At the video's own
// rate it looks once per picture, and one that comes 1 ms early or late is never copied.
static bool set_rate(struct priv *p, int rate)
{
    av_bsf_free(&p->retime);
    p->rate = 0;
    if (!rate || !p->bsf)
        return !rate;
    bool hevc = p->bsf->par_out->codec_id == AV_CODEC_ID_HEVC;
    const AVBitStreamFilter *filter =
        av_bsf_get_by_name(hevc ? "hevc_metadata" : "h264_metadata");
    if (!filter || av_bsf_alloc(filter, &p->retime) < 0)
        return false;
    avcodec_parameters_copy(p->retime->par_in, p->bsf->par_out);
    p->retime->time_base_in = p->bsf->time_base_out;
    // H.264 counts fields: two ticks a picture.
    AVRational tick = {rate * 1000 * (hevc ? 1 : 2), 1001};
    if (av_opt_set_q(p->retime->priv_data, "tick_rate", tick, 0) < 0 ||
        av_bsf_init(p->retime) < 0)
    {
        av_bsf_free(&p->retime);
        return false;
    }
    if (!p->retimed)
        p->retimed = av_packet_alloc();
    p->rate = p->retimed ? rate : 0;
    return !!p->retimed;
}

// Whether an Annex B packet has a sequence parameter set; they come first.
static bool has_sps(const AVPacket *pkt, bool hevc)
{
    int end = MPMIN(pkt->size - 4, 2000);
    for (int n = 0; n < end; n++) {
        const uint8_t *d = pkt->data + n;
        if (d[0] || d[1] || d[2] != 1)
            continue;
        if (hevc ? ((d[3] >> 1) & 0x3f) == 33 : (d[3] & 0x1f) == 7)
            return true;
    }
    return false;
}

static void choose_rate(struct priv *p)
{
    double fps = p->codec->fps;
    int rate = 0;
    // Twice a film's rate leaves room for a picture that comes early or late. Above
    // 1920x1080 the TV leaves out pictures of anything over 30 a second.
    if (esplus_pictures() && fps > 0 && fps < 31)
        rate = esplus_test > 1 ? esplus_test : 0;
    if (rate == p->rate)
        return;
    if (set_rate(p, rate)) {
        MP_INFO(p, "TV decoder: headers say %d pictures a second (0: the video's own)\n", p->rate);
    } else {
        MP_WARN(p, "TV decoder: could not set up another rate for the headers\n");
    }
}

static void retime(struct priv *p)
{
    p->use_retimed = false;
    if (!p->rate || !p->retime || !has_sps(p->out, p->bsf->par_out->codec_id == AV_CODEC_ID_HEVC))
        return;
    av_packet_unref(p->retimed);
    AVPacket *ref = av_packet_clone(p->out);
    p->use_retimed = ref && av_bsf_send_packet(p->retime, ref) >= 0 &&
                     av_bsf_receive_packet(p->retime, p->retimed) >= 0;
    av_packet_free(&ref);
    if (!p->use_retimed)
        MP_WARN(p, "could not change the rate in a header\n");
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
    if (ok)
        retime(p);
    return ok;
}

static int hdr10plus_payload(uint8_t *out, int max, const uint8_t *nal, int len)
{
    static const uint8_t id[6] = {0xb5, 0x00, 0x3c, 0x00, 0x01, 0x04};
    uint8_t raw[1024];
    int n = 0;
    for (int i = 2; i < len && n < sizeof(raw); i++) {
        if (i >= 4 && nal[i] == 3 && !nal[i - 1] && !nal[i - 2])
            continue;
        raw[n++] = nal[i];
    }
    int pos = 0;
    while (pos + 2 < n) {
        int type = 0, size = 0;
        while (pos < n && raw[pos] == 0xff)
            type += raw[pos++];
        type += pos < n ? raw[pos++] : 0;
        while (pos < n && raw[pos] == 0xff)
            size += raw[pos++];
        size += pos < n ? raw[pos++] : 0;
        if (size > n - pos)
            break;
        if (type == 4 && size >= sizeof(id) && size <= max &&
            !memcmp(raw + pos, id, sizeof(id)))
        {
            memcpy(out, raw + pos, size);
            return size;
        }
        pos += size;
    }
    return 0;
}

static int find_hdr10plus(uint8_t *out, int max, const uint8_t *data, int len)
{
    for (int i = 0; i + 4 < len; i++) {
        if (data[i] || data[i + 1] || data[i + 2] != 1)
            continue;
        const uint8_t *nal = data + i + 3;
        int type = (nal[0] >> 1) & 0x3f;
        if (type < 32)
            break;
        if (type != 39)
            continue;
        int end = i + 3;
        while (end + 2 < len && (data[end] || data[end + 1] || data[end + 2] > 1))
            end++;
        if (end + 2 >= len)
            end = len;
        int found = hdr10plus_payload(out, max, nal, data + end - nal);
        if (found)
            return found;
    }
    return 0;
}

// The bytes of a packet just converted. Once, because a full TV is asked again with the same.
static void take(struct priv *p, struct demux_packet *pkt)
{
    AVPacket *out = p->use_retimed ? p->retimed : p->out;
    p->send = p->bsf ? out->data : pkt->buffer;
    p->send_len = p->bsf ? out->size : pkt->len;
    if (!p->hdr10p)
        return;
    p->send = esplus_hdr10p_apply(p->hdr10p, p->send, p->send_len, &p->send_len);
    struct esplus_hdr_static limits;
    if (esplus_hdr10p_static(p->hdr10p, &limits)) {
        esplus_hdr_limits(p->esplus, limits.lum_max, limits.lum_min,
                          limits.max_cll, limits.max_fall);
    }
}

static enum esplus_submit submit(struct priv *p, struct demux_packet *pkt)
{
    const uint8_t *data = p->send;
    int len = p->send_len;
    double pts = pkt->pts != MP_NOPTS_VALUE ? pkt->pts : pkt->dts;
    uint8_t hdr10p[512];
    int hdr10p_len = strcmp(p->codec->codec, "hevc") == 0
        ? find_hdr10plus(hdr10p, sizeof(hdr10p), data, len) : 0;
    return esplus_submit(p->esplus, ESPLUS_VIDEO, data, len, pts, pkt->duration,
                         hdr10p, hdr10p_len);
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
    t.planes[3] = (void *)p->esplus;
    struct mp_image *mpi = mp_image_new_custom_ref(&t, NULL, release);
    MP_HANDLE_OOM(mpi);
    mpi->pts = pts;
    mp_pin_in_write(f->ppins[1], MAKE_FRAME(MP_FRAME_VIDEO, mpi));
}

static void process(struct mp_filter *f)
{
    struct priv *p = f->priv;

    esplus_poll(p->esplus);

    if (!mp_pin_in_needs_data(f->ppins[1]))
        return;

    if (p->num_pending > REORDER_DEPTH || (p->eof && p->num_pending)) {
        emit(f);
        return;
    }

    if (p->eof) {
        p->eof = false;
        esplus_submit_eos(p->esplus, ESPLUS_VIDEO);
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
        take(p, pkt);
    }

    switch (submit(p, p->held)) {
    case ESPLUS_AGAIN:
        return;
    case ESPLUS_ERROR:
        mp_filter_internal_mark_failed(f);
        return;
    case ESPLUS_OK:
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
    choose_rate(p);
    esplus_flush(p->esplus, ESPLUS_VIDEO);
}

static void destroy(struct mp_filter *f)
{
    struct priv *p = f->priv;

    TA_FREEP(&p->held);
    esplus_hdr10p_free(p->hdr10p);
    p->hdr10p = NULL;
    av_bsf_free(&p->bsf);
    av_bsf_free(&p->retime);
    av_packet_free(&p->retimed);
    av_packet_free(&p->in);
    av_packet_free(&p->out);
    if (p->esplus) {
        esplus_set_wakeup(p->esplus, ESPLUS_VIDEO, NULL, NULL);
        esplus_close(p->esplus, ESPLUS_VIDEO);
        esplus_expect(ESPLUS_VIDEO, false);
        esplus_put(p->esplus);
    }
}

static const struct mp_filter_info vd_esplus_filter = {
    .name = "vd_esplus",
    .priv_size = sizeof(struct priv),
    .process = process,
    .reset = reset,
    .destroy = destroy,
};

// H.264 profile_idc from the codec header (avcC or an Annex B SPS), -1 if unknown.
static int h264_profile(const struct mp_codec_params *c)
{
    const uint8_t *d = c->extradata;
    int n = c->extradata_size;
    if (!n && c->lav_codecpar) {
        d = c->lav_codecpar->extradata;
        n = c->lav_codecpar->extradata_size;
    }
    if (d && n >= 4 && d[0] == 1)
        return d[1];   // avcC: AVCProfileIndication
    for (int i = 0; d && i + 4 < n; i++) {
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1 && (d[i + 3] & 0x1f) == 7)
            return d[i + 4];
    }
    if (c->lav_codecpar && c->lav_codecpar->profile > 0)
        return c->lav_codecpar->profile & 0xff;
    return -1;
}

struct bits { const uint8_t *d; int n, at; };

static unsigned bits_get(struct bits *b, int num)
{
    unsigned v = 0;
    for (; num > 0; num--, b->at++)
        v = v << 1 | (b->at < b->n * 8 ? b->d[b->at >> 3] >> (7 - (b->at & 7)) & 1 : 0);
    return v;
}

static unsigned bits_ue(struct bits *b)
{
    int zeros = 0;
    while (zeros < 24 && b->at < b->n * 8 && !bits_get(b, 1))
        zeros++;
    return (1u << zeros) - 1 + bits_get(b, zeros);
}

// What an HEVC video asks of the decoder, from its hvcC header. False if it has none.
static bool hevc_needs(const struct mp_codec_params *c, int *chroma, int *depth, int *stored)
{
    const uint8_t *d = c->extradata;
    int n = c->extradata_size;
    if (!n && c->lav_codecpar) {
        d = c->lav_codecpar->extradata;
        n = c->lav_codecpar->extradata_size;
    }
    if (!d || n < 23 || d[0] != 1)
        return false;
    *chroma = d[16] & 3;
    *depth = 8 + MPMAX(d[17] & 7, d[18] & 7);
    *stored = 0;
    int at = 23;
    for (int arrays = d[22]; arrays > 0 && at + 3 <= n; arrays--) {
        int type = d[at] & 0x3f, units = d[at + 1] << 8 | d[at + 2];
        at += 3;
        for (; units > 0 && at + 2 <= n; units--) {
            int len = d[at] << 8 | d[at + 1];
            at += 2;
            if (len > n - at)
                return true;
            if (type == 33 && len > 15 && !*stored) {
                uint8_t sps[256];
                int num = 0;
                for (int i = 2; i < len && num < (int)sizeof(sps); i++) {
                    if (i >= 4 && d[at + i] == 3 && !d[at + i - 1] && !d[at + i - 2])
                        continue; // emulation prevention
                    sps[num++] = d[at + i];
                }
                struct bits b = {sps, num};
                bits_get(&b, 4);
                int layers = bits_get(&b, 3);
                bits_get(&b, 1);
                b.at += 96;             // profile and level
                if (!layers) {          // else more of those follow; not seen in films
                    bits_ue(&b);
                    if (bits_ue(&b) == 3)
                        bits_get(&b, 1);
                    bits_ue(&b), bits_ue(&b);
                    if (bits_get(&b, 1))
                        bits_ue(&b), bits_ue(&b), bits_ue(&b), bits_ue(&b);
                    bits_ue(&b), bits_ue(&b), bits_ue(&b);
                    bits_get(&b, 1);
                    *stored = bits_ue(&b) + 1;
                }
            }
            at += len;
        }
    }
    return true;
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

    // Before the driver for the pictures is chosen, just below.
    struct AVCodecParameters *par = codec->lav_codecpar;
    esplus_choose_route(par && par->width ? par->width : codec->disp_w,
                        par && par->height ? par->height : codec->disp_h, codec->fps);

    // The TV's decoder says nothing about a video it cannot do: 4:4:4 stays black, and
    // one that needs more than the 6 pictures its level allows in 4K falls into blocks.
    // Up to 1080p the processor can try; in 4K it is far too slow.
    esplus_refuse(false);
    int chroma, depth, stored;
    if (!strcmp(codec->codec, "hevc") && hevc_needs(codec, &chroma, &depth, &stored)) {
        int width = par && par->width ? par->width : codec->disp_w;
        int height = par && par->height ? par->height : codec->disp_h;
        bool large = width * (int64_t)height > 8912896 / 2;
        bool format = chroma != 1 || depth > 10;
        mp_info(parent->log, "HEVC %dx%d: chroma format %d, %d bits, %d pictures stored\n",
                width, height, chroma, depth, stored);
        if (format || (large && stored > 6)) {
            mp_err(parent->log, "HEVC: more than the TV's decoder can do, %s\n",
                   large ? "not played" : "decoded by mpv");
            esplus_choose_route(0, 0, 0);
            esplus_refuse(large);
            return NULL;
        }
    }

    struct mp_stream_info *info = mp_filter_find_stream_info(parent);
    if (!info || !info->hwdec_devs) {
        if (!esplus_headless())
            return NULL;
    } else {
        struct hwdec_imgfmt_request req = {.imgfmt = IMGFMT_ESPLUS};
        hwdec_devices_request_for_img_fmt(info->hwdec_devs, &req);
        struct esplus_sink *sink = (struct esplus_sink *)hwdec_devices_get_by_imgfmt_and_type(
            info->hwdec_devs, IMGFMT_ESPLUS, AV_HWDEVICE_TYPE_NONE);
        if (!sink)
            return NULL;
    }

    // H.264 High 10 / 4:2:2 / 4:4:4 (anime "Hi10P"): Samsung's decoder does not
    // take them (S95C: prepare failed, error 0xfe6c1008), so FFmpeg decodes them
    // and mpv draws them. MPV_ESPLUS_HI10P=off leaves them to the TV.
    const char *hi10 = getenv("MPV_ESPLUS_HI10P");
    if (!strcmp(codec->codec, "h264") && (!hi10 || strcmp(hi10, "off"))) {
        int prof = h264_profile(codec);
        if (prof == 110 || prof == 122 || prof == 244 || prof == 44) {
            mp_info(parent->log, "esplus: H.264 %s (profile %d): decoded by mpv, not the TV\n",
                    prof == 110 ? "High 10 (Hi10P)" : prof == 122 ? "High 4:2:2" : "High 4:4:4",
                    prof);
            esplus_choose_route(0, 0, 0);
            return NULL;
        }
    }

    struct mp_filter *f = mp_filter_create(parent, &vd_esplus_filter);
    if (!f)
        return NULL;
    mp_filter_add_pin(f, MP_PIN_IN, "in");
    mp_filter_add_pin(f, MP_PIN_OUT, "out");
    f->log = mp_log_new(f, parent->log, NULL);

    struct priv *p = f->priv;
    p->log = f->log;
    p->codec = codec;
    p->public.f = f;
    p->need_keyframe = true;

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

    p->w = w;
    p->h = h;
    if (esplus_tv_shows_it())
        MP_INFO(p, "%dx%d, %.3f fps: the TV shows this one itself\n", w, h, codec->fps);
    choose_rate(p);

    esplus_own(f->global);
    p->esplus = esplus_get(f->log);
    if (!p->esplus) {
        talloc_free(f);
        return NULL;
    }
    esplus_expect(ESPLUS_VIDEO, true);
    esplus_set_wakeup(p->esplus, ESPLUS_VIDEO, wakeup, f);

    struct esplus_video_info vi = {
        .mime = codecs[index].mime,
        .w = w,
        .h = h,
        .fps_num = codec->fps > 0 ? lrint(codec->fps * 1000) : 0,
        .fps_den = codec->fps > 0 ? 1000 : 0,
    };
    const struct pl_hdr_metadata *hdr = &codec->color.hdr;
    const float prim[8] = {
        hdr->prim.red.x, hdr->prim.red.y, hdr->prim.green.x, hdr->prim.green.y,
        hdr->prim.blue.x, hdr->prim.blue.y, hdr->prim.white.x, hdr->prim.white.y,
    };
    memcpy(vi.prim, prim, sizeof(prim));
    vi.min_luma = hdr->min_luma;
    vi.max_luma = hdr->max_luma;
    vi.max_cll = hdr->max_cll;
    vi.max_fall = hdr->max_fall;
    vi.full_range = codec->repr.levels == PL_COLOR_LEVELS_FULL;
    if (!p->bsf && codec->extradata_size > 0) {
        vi.codec_data = codec->extradata;
        vi.codec_data_len = codec->extradata_size;
    }
    if (!esplus_video_open(p->esplus, &vi)) {
        talloc_free(f);
        return NULL;
    }

    p->params = (struct mp_image_params){
        .imgfmt = IMGFMT_ESPLUS,
        .w = codec->disp_w > 0 ? codec->disp_w : w,
        .h = codec->disp_h > 0 ? codec->disp_h : h,
        .p_w = codec->par_w > 0 ? codec->par_w : 1,
        .p_h = codec->par_h > 0 ? codec->par_h : 1,
        .color = codec->color,
        .repr = codec->repr,
        .chroma_location = codec->chroma_location,
        .rotate = codec->rotate,
    };
    // Samsung TVs show HDR10+, not Dolby Vision. Only where the TV shows the video itself
    // and the picture without Dolby Vision is HDR10. MPV_ESPLUS_HDR10PLUS=0 turns it off.
    const char *h10 = getenv("MPV_ESPLUS_HDR10PLUS");
    if (codec->dovi && !strcmp(codec->codec, "hevc") && !esplus_pictures() &&
        (!h10 || strcmp(h10, "0")))
    {
        enum pl_color_transfer trc = codec->color.transfer;
        if (codec->dv_profile != 7 && codec->dv_profile != 8) {
            MP_INFO(p, "Dolby Vision profile %d: no HDR10+ from it (no HDR10 picture inside)\n",
                    codec->dv_profile);
        } else if (trc != PL_COLOR_TRC_UNKNOWN && trc != PL_COLOR_TRC_PQ) {
            MP_INFO(p, "Dolby Vision over a picture that is not HDR10: no HDR10+ from it\n");
        } else {
            p->hdr10p = esplus_hdr10p_new(p->log, codec->dv_profile);
        }
    }
    MP_VERBOSE(p, "%s %dx%d on the hardware video plane\n", codec->codec, w, h);
    return &p->public;
}

const struct mp_decoder_fns vd_esplus = {
    .create = create,
};
