#include <math.h>
#include <string.h>

#include <libavcodec/avcodec.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/channel_layout.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>

#include "common/av_common.h"
#include "audio/aframe.h"
#include "audio/chmap.h"
#include "audio/format.h"
#include "common/common.h"
#include "common/msg.h"
#include "demux/packet.h"
#include "demux/stheader.h"
#include "filters/f_decoder_wrapper.h"
#include "filters/filter_internal.h"
#include "video/out/webos_starfish.h"

#define SILENCE_RATE 48000
#define DEFAULT_FRAME_SECS 0.032
#define FRAME_SAMPLES 1536
#define MAX_ENCODED 64

struct encoded {
    double pts;
    AVPacket *pkt;
};

struct transcoder {
    AVCodecContext *dec, *enc;
    SwrContext *swr;
    AVAudioFifo *fifo;
    AVFrame *decoded, *input;
    AVPacket *in, *out;
    AVRational timebase;
    int rate;
    int64_t frames_in;
    double clock;
    struct encoded queue[MAX_ENCODED];
    int num_queued;
};

struct priv {
    struct mp_decoder public;
    struct mp_log *log;
    struct starfish *starfish;
    struct mp_aframe_pool *pool;
    struct mp_aframe *fmt;
    struct demux_packet *held;
    struct transcoder *tc;
};

static void wakeup(void *ctx)
{
    mp_filter_wakeup(ctx);
}

static bool map_codec(const struct mp_codec_params *c, struct starfish_audio_info *a)
{
    const char *name = c->codec;
    int profile = c->lav_codecpar ? c->lav_codecpar->profile : AV_PROFILE_UNKNOWN;
    if (!name)
        return false;
    if (!strcmp(name, "aac") || !strcmp(name, "aac_latm")) {
        a->codec = STARFISH_AAC;
        a->aac_profile = profile;
        a->aac_raw = c->extradata_size > 0;
        return c->channels.num > 0 && profile != AV_PROFILE_UNKNOWN &&
               (c->samplerate > 0 || c->extradata_size > 0);
    }
    if (!strcmp(name, "ac3")) {
        a->codec = STARFISH_AC3;
        return true;
    }
    if (!strcmp(name, "eac3")) {
        a->codec = STARFISH_EAC3;
        a->atmos = profile == AV_PROFILE_EAC3_DDP_ATMOS;
        return true;
    }
    if (!strcmp(name, "ac4")) {
        a->codec = STARFISH_AC4;
        return true;
    }
    if (!strcmp(name, "opus")) {
        a->codec = STARFISH_OPUS;
        return true;
    }
    if (!strcmp(name, "mp3")) {
        a->codec = STARFISH_MP3;
        return true;
    }
    if (!strcmp(name, "dts") && getenv("FLUXA_WEBOS_DTS") &&
        !strcmp(getenv("FLUXA_WEBOS_DTS"), "1"))
    {
        if (profile == AV_PROFILE_DTS_ES)
            a->codec = STARFISH_DTS_ES;
        else if (profile == AV_PROFILE_DTS_HD_MA_X || profile == AV_PROFILE_DTS_HD_MA_X_IMAX)
            a->codec = STARFISH_DTS_X;
        else
            a->codec = STARFISH_DTS;
        return true;
    }
    return false;
}


static int output_rate(int source)
{
    switch (source) {
    case 11025:
    case 22050:
    case 44100:
    case 88200:
    case 176400:
    case 352800:
        return 44100;
    case 32000:
        return 32000;
    default:
        return 48000;
    }
}

static int output_channels(int channels)
{
    return channels == 1 ? 1 : channels == 2 ? 2 : 6;
}

static bool env_is(const char *name, const char *value)
{
    const char *v = getenv(name);
    return v && !strcmp(v, value);
}

static void tc_free(struct transcoder **tc)
{
    struct transcoder *t = *tc;
    if (!t)
        return;
    for (int n = 0; n < t->num_queued; n++)
        av_packet_free(&t->queue[n].pkt);
    avcodec_free_context(&t->dec);
    avcodec_free_context(&t->enc);
    swr_free(&t->swr);
    av_audio_fifo_free(t->fifo);
    av_frame_free(&t->decoded);
    av_frame_free(&t->input);
    av_packet_free(&t->in);
    av_packet_free(&t->out);
    talloc_free(t);
    *tc = NULL;
}

static struct transcoder *tc_create(struct mp_log *log, struct mp_codec_params *c,
                                    bool eac3, int *channels, int *rate)
{
    int id = mp_codec_to_av_codec_id(c->codec);
    const AVCodec *decoder = id ? avcodec_find_decoder(id) : NULL;
    const AVCodec *encoder = avcodec_find_encoder_by_name(eac3 ? "eac3" : "ac3");
    if (!decoder || !encoder)
        return NULL;

    struct transcoder *t = talloc_zero(NULL, struct transcoder);
    t->timebase = mp_get_codec_timebase(c);
    t->dec = avcodec_alloc_context3(decoder);
    AVCodecParameters *par = mp_codec_params_to_av(c);
    if (!t->dec || !par || avcodec_parameters_to_context(t->dec, par) < 0) {
        avcodec_parameters_free(&par);
        goto fail;
    }
    avcodec_parameters_free(&par);
    t->dec->pkt_timebase = t->timebase;
    if (avcodec_open2(t->dec, decoder, NULL) < 0)
        goto fail;

    int src_channels = t->dec->ch_layout.nb_channels;
    *channels = output_channels(src_channels > 0 ? src_channels : c->channels.num);
    *rate = output_rate(t->dec->sample_rate > 0 ? t->dec->sample_rate : c->samplerate);
    t->rate = *rate;

    t->enc = avcodec_alloc_context3(encoder);
    if (!t->enc)
        goto fail;
    av_channel_layout_default(&t->enc->ch_layout, *channels);
    t->enc->sample_rate = *rate;
    t->enc->sample_fmt = AV_SAMPLE_FMT_FLTP;
    t->enc->bit_rate = eac3 ? 768000 : 640000;
    t->enc->time_base = (AVRational){1, *rate};
    if (avcodec_open2(t->enc, encoder, NULL) < 0)
        goto fail;

    t->fifo = av_audio_fifo_alloc(AV_SAMPLE_FMT_FLTP, *channels, FRAME_SAMPLES * 4);
    t->decoded = av_frame_alloc();
    t->input = av_frame_alloc();
    t->in = av_packet_alloc();
    t->out = av_packet_alloc();
    if (!t->fifo || !t->decoded || !t->input || !t->in || !t->out)
        goto fail;
    t->input->nb_samples = FRAME_SAMPLES;
    t->input->format = AV_SAMPLE_FMT_FLTP;
    t->input->sample_rate = *rate;
    av_channel_layout_copy(&t->input->ch_layout, &t->enc->ch_layout);
    if (av_frame_get_buffer(t->input, 0) < 0)
        goto fail;
    mp_verbose(log, "transcoding %s to %s, %d ch at %d Hz\n", c->codec,
               eac3 ? "E-AC3" : "AC3", *channels, *rate);
    return t;
fail:
    tc_free(&t);
    return NULL;
}

static void tc_reset(struct transcoder *t)
{
    avcodec_flush_buffers(t->dec);
    avcodec_flush_buffers(t->enc);
    swr_free(&t->swr);
    av_audio_fifo_reset(t->fifo);
    for (int n = 0; n < t->num_queued; n++)
        av_packet_free(&t->queue[n].pkt);
    t->num_queued = 0;
    t->frames_in = 0;
    t->clock = 0;
}

static bool tc_convert(struct transcoder *t, AVFrame *f)
{
    if (!t->swr) {
        AVChannelLayout src = f->ch_layout;
        AVChannelLayout fallback = {0};
        if (src.order == AV_CHANNEL_ORDER_UNSPEC) {
            av_channel_layout_default(&fallback, src.nb_channels ? src.nb_channels : 2);
            src = fallback;
        }
        int r = swr_alloc_set_opts2(&t->swr, &t->enc->ch_layout, AV_SAMPLE_FMT_FLTP,
                                    t->rate, &src, f->format, f->sample_rate, 0, NULL);
        av_channel_layout_uninit(&fallback);
        if (r < 0 || swr_init(t->swr) < 0) {
            swr_free(&t->swr);
            return false;
        }
    }
    int max = swr_get_out_samples(t->swr, f->nb_samples);
    if (max <= 0)
        return true;
    uint8_t **out = NULL;
    int linesize;
    int channels = t->enc->ch_layout.nb_channels;
    if (av_samples_alloc_array_and_samples(&out, &linesize, channels, max,
                                           AV_SAMPLE_FMT_FLTP, 0) < 0)
        return false;
    int n = swr_convert(t->swr, out, max, (const uint8_t **)f->extended_data, f->nb_samples);
    bool ok = n >= 0 && (n == 0 || av_audio_fifo_write(t->fifo, (void **)out, n) == n);
    av_freep(&out[0]);
    av_freep(&out);
    return ok;
}

static void tc_encode(struct transcoder *t)
{
    while (av_audio_fifo_size(t->fifo) >= FRAME_SAMPLES) {
        if (av_frame_make_writable(t->input) < 0 ||
            av_audio_fifo_read(t->fifo, (void **)t->input->data, FRAME_SAMPLES) != FRAME_SAMPLES)
            return;
        t->input->pts = t->frames_in++ * FRAME_SAMPLES;
        double pts = t->clock;
        t->clock += (double)FRAME_SAMPLES / t->rate;
        if (avcodec_send_frame(t->enc, t->input) < 0)
            return;
        while (avcodec_receive_packet(t->enc, t->out) >= 0) {
            if (t->num_queued < MAX_ENCODED) {
                struct encoded *e = &t->queue[t->num_queued++];
                e->pts = pts;
                e->pkt = av_packet_clone(t->out);
            }
            av_packet_unref(t->out);
        }
    }
}

static void tc_push(struct transcoder *t, struct demux_packet *pkt)
{
    mp_set_av_packet(t->in, pkt, &t->timebase);
    int r = avcodec_send_packet(t->dec, t->in);
    mp_set_av_packet(t->in, NULL, NULL);
    if (r < 0)
        return;
    while (avcodec_receive_frame(t->dec, t->decoded) >= 0) {
        if (t->decoded->pts != AV_NOPTS_VALUE) {
            int64_t held = av_audio_fifo_size(t->fifo);
            if (t->swr)
                held += swr_get_delay(t->swr, t->rate);
            t->clock = t->decoded->pts * av_q2d(t->timebase) - (double)held / t->rate;
        }
        tc_convert(t, t->decoded);
        av_frame_unref(t->decoded);
        tc_encode(t);
    }
}

static struct encoded tc_pop(struct transcoder *t)
{
    struct encoded e = t->queue[0];
    memmove(&t->queue[0], &t->queue[1], --t->num_queued * sizeof(t->queue[0]));
    return e;
}

static struct mp_aframe *silence(struct priv *p, double pts, double secs)
{
    struct mp_aframe *f = mp_aframe_new_ref(p->fmt);
    int samples = MPMAX(1, lrint(secs * SILENCE_RATE));
    if (mp_aframe_pool_allocate(p->pool, f, samples) < 0) {
        talloc_free(f);
        return NULL;
    }
    mp_aframe_set_pts(f, pts);
    uint8_t **data = mp_aframe_get_data_rw(f);
    if (data)
        memset(data[0], 0, samples * mp_aframe_get_sstride(f));
    return f;
}

static bool emit(struct mp_filter *f, double secs, double pts)
{
    struct priv *p = f->priv;

    struct mp_aframe *out = silence(p, pts, secs);
    if (out)
        mp_pin_in_write(f->ppins[1], MAKE_FRAME(MP_FRAME_AUDIO, out));
    mp_filter_internal_mark_progress(f);
    return out;
}

static void process(struct mp_filter *f)
{
    struct priv *p = f->priv;

    starfish_poll(p->starfish);

    if (!mp_pin_in_needs_data(f->ppins[1]))
        return;

    if (p->tc && p->tc->num_queued) {
        struct encoded *e = &p->tc->queue[0];
        switch (starfish_submit(p->starfish, STARFISH_AUDIO, e->pkt->data, e->pkt->size, e->pts)) {
        case STARFISH_AGAIN:
            return;
        case STARFISH_ERROR:
            mp_filter_internal_mark_failed(f);
            return;
        case STARFISH_OK:
            break;
        }
        struct encoded done = tc_pop(p->tc);
        av_packet_free(&done.pkt);
        emit(f, (double)FRAME_SAMPLES / p->tc->rate, done.pts);
        return;
    }

    if (!p->held) {
        struct mp_frame frame = mp_pin_out_read(f->ppins[0]);
        if (frame.type == MP_FRAME_NONE)
            return;
        if (frame.type == MP_FRAME_EOF) {
            mp_pin_in_write(f->ppins[1], frame);
            return;
        }
        if (frame.type != MP_FRAME_PACKET) {
            MP_ERR(p, "unexpected frame type\n");
            mp_frame_unref(&frame);
            return;
        }
        p->held = frame.data;
    }

    struct demux_packet *pkt = p->held;
    if (p->tc) {
        tc_push(p->tc, pkt);
        TA_FREEP(&p->held);
        mp_filter_internal_mark_progress(f);
        return;
    }

    double pts = pkt->pts != MP_NOPTS_VALUE ? pkt->pts : pkt->dts;
    switch (starfish_submit(p->starfish, STARFISH_AUDIO, pkt->buffer, pkt->len, pts)) {
    case STARFISH_AGAIN:
        return;
    case STARFISH_ERROR:
        mp_filter_internal_mark_failed(f);
        return;
    case STARFISH_OK:
        break;
    }
    double secs = pkt->duration > 0 ? pkt->duration : DEFAULT_FRAME_SECS;
    TA_FREEP(&p->held);
    emit(f, secs, pts);
}

static void reset(struct mp_filter *f)
{
    struct priv *p = f->priv;

    TA_FREEP(&p->held);
    if (p->tc)
        tc_reset(p->tc);
    starfish_flush(p->starfish, STARFISH_AUDIO);
}

static void destroy(struct mp_filter *f)
{
    struct priv *p = f->priv;

    TA_FREEP(&p->held);
    tc_free(&p->tc);
    if (p->starfish) {
        starfish_set_wakeup(p->starfish, STARFISH_AUDIO, NULL, NULL);
        starfish_close(p->starfish, STARFISH_AUDIO);
        starfish_put(p->starfish);
    }
}

static const struct mp_filter_info ad_starfish_filter = {
    .name = "ad_starfish",
    .priv_size = sizeof(struct priv),
    .process = process,
    .reset = reset,
    .destroy = destroy,
};

static struct mp_decoder *create(struct mp_filter *parent,
                                 struct mp_codec_params *codec,
                                 const char *decoder)
{
    struct starfish_audio_info info = {
        .channels = codec->channels.num,
        .rate = codec->samplerate,
        .extradata = codec->extradata,
        .extradata_len = codec->extradata_size,
    };
    struct transcoder *tc = NULL;
    if (!map_codec(codec, &info)) {
        bool eac3 = env_is("FLUXA_WEBOS_EAC3", "1");
        int channels = 0, rate = 0;
        tc = tc_create(parent->log, codec, eac3, &channels, &rate);
        if (!tc && eac3)
            tc = tc_create(parent->log, codec, false, &channels, &rate);
        if (!tc) {
            mp_err(parent->log, "audio codec %s cannot be played by the TV pipeline\n",
                   codec->codec ? codec->codec : "?");
            return NULL;
        }
        info = (struct starfish_audio_info){
            .codec = tc->enc->codec_id == AV_CODEC_ID_EAC3 ? STARFISH_EAC3 : STARFISH_AC3,
            .channels = codec->channels.num ? codec->channels.num : channels,
            .rate = codec->samplerate ? codec->samplerate : rate,
        };
    }

    struct mp_filter *f = mp_filter_create(parent, &ad_starfish_filter);
    if (!f) {
        tc_free(&tc);
        return NULL;
    }
    mp_filter_add_pin(f, MP_PIN_IN, "in");
    mp_filter_add_pin(f, MP_PIN_OUT, "out");
    f->log = mp_log_new(f, parent->log, NULL);

    struct priv *p = f->priv;
    p->log = f->log;
    p->public.f = f;
    p->tc = tc;
    p->pool = mp_aframe_pool_create(p);
    p->fmt = mp_aframe_create();
    mp_aframe_set_format(p->fmt, AF_FORMAT_S16);
    mp_aframe_set_rate(p->fmt, SILENCE_RATE);
    struct mp_chmap stereo = MP_CHMAP_INIT_STEREO;
    mp_aframe_set_chmap(p->fmt, &stereo);

    p->starfish = starfish_get(f->log);
    if (!p->starfish) {
        talloc_free(f);
        return NULL;
    }
    starfish_set_wakeup(p->starfish, STARFISH_AUDIO, wakeup, f);
    if (!starfish_audio_open(p->starfish, &info)) {
        talloc_free(f);
        return NULL;
    }
    codec->codec_desc = tc ? "transcoded for the TV pipeline" : "TV pipeline passthrough";
    return &p->public;
}

const struct mp_decoder_fns ad_starfish = {
    .create = create,
};
