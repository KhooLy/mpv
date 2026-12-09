#include <math.h>
#include <string.h>

#include <libavcodec/avcodec.h>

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

struct priv {
    struct mp_decoder public;
    struct mp_log *log;
    struct starfish *starfish;
    struct mp_aframe_pool *pool;
    struct mp_aframe *fmt;
    struct demux_packet *held;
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
    if (!strcmp(name, "aac")) {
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

static void process(struct mp_filter *f)
{
    struct priv *p = f->priv;

    starfish_poll(p->starfish);

    if (!mp_pin_in_needs_data(f->ppins[1]))
        return;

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
    struct mp_aframe *out = silence(p, pts, secs);
    if (out)
        mp_pin_in_write(f->ppins[1], MAKE_FRAME(MP_FRAME_AUDIO, out));
    mp_filter_internal_mark_progress(f);
}

static void reset(struct mp_filter *f)
{
    struct priv *p = f->priv;

    TA_FREEP(&p->held);
    starfish_flush(p->starfish, STARFISH_AUDIO);
}

static void destroy(struct mp_filter *f)
{
    struct priv *p = f->priv;

    TA_FREEP(&p->held);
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
    if (!map_codec(codec, &info)) {
        mp_err(parent->log, "audio codec %s cannot be played by the TV pipeline\n",
               codec->codec ? codec->codec : "?");
        return NULL;
    }

    struct mp_filter *f = mp_filter_create(parent, &ad_starfish_filter);
    if (!f)
        return NULL;
    mp_filter_add_pin(f, MP_PIN_IN, "in");
    mp_filter_add_pin(f, MP_PIN_OUT, "out");
    f->log = mp_log_new(f, parent->log, NULL);

    struct priv *p = f->priv;
    p->log = f->log;
    p->public.f = f;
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
    codec->codec_desc = "TV pipeline passthrough";
    return &p->public;
}

const struct mp_decoder_fns ad_starfish = {
    .create = create,
};
