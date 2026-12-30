#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "audio/aframe.h"
#include "audio/format.h"
#include "common/common.h"
#include "common/msg.h"
#include "osdep/timer.h"
#include "video/out/tizen_esplus.h"
#include "ao.h"
#include "internal.h"

#define BUFFER_SECS 0.5
#define MAX_QUEUED 4
#define IEC61937_HEADER 4
#define PASSTHROUGH_CHANNELS 6

struct priv {
    struct esplus *esplus;
    struct mp_aframe *queue[MAX_QUEUED];
    int num_queued;
    double start_pts;
    double end_pts;
    double media_end;   // where the last packet ended in the file
    bool own_time;      // time stamps count the sound, not the file
    bool playing;
    enum esplus_audio_codec codec;
    uint8_t *bitstream;
    // Since when the clock has stood at still_at, with the same sound sent.
    double still_at, still_end;
    int64_t still_since;
};

static int unwrap_burst(struct ao *ao, const uint16_t *burst, int bytes)
{
    struct priv *p = ao->priv;

    if (bytes < IEC61937_HEADER * 2 || burst[0] != 0xf872 || burst[1] != 0x4e1f)
        return 0;
    int len = p->codec == ESPLUS_AC3 ? burst[3] / 8 : burst[3];
    if (len <= 0 || len > bytes - IEC61937_HEADER * 2)
        return 0;
    MP_TARRAY_GROW(p, p->bitstream, len + 1);
    for (int n = 0; n < (len + 1) / 2; n++) {
        uint16_t word = burst[IEC61937_HEADER + n];
        p->bitstream[n * 2] = word >> 8;
        p->bitstream[n * 2 + 1] = word & 0xff;
    }
    return len;
}

static void wakeup(void *ctx)
{
    ao_wakeup(ctx);
}

static double frame_secs(struct ao *ao, struct mp_aframe *f)
{
    return mp_aframe_get_size(f) / (double)ao->samplerate;
}

// The TV plays sound by its time stamps. With another speed the file's stamps are
// further apart than the sound is long, and the TV just played it at normal
// speed. Without a TV video to match, count the sound itself instead.
static double stamp(struct ao *ao, struct mp_aframe *f)
{
    struct priv *p = ao->priv;
    double pts = mp_aframe_get_pts(f);

    if (pts == MP_NOPTS_VALUE || p->end_pts == MP_NOPTS_VALUE ||
        esplus_video_active(p->esplus) ||
        (!p->own_time && mp_aframe_get_speed(f) == 1.0))
        return pts;
    double gap = pts - p->media_end;
    return p->end_pts + (gap > 0.02 ? gap : 0);
}

static void drain_queue(struct ao *ao)
{
    struct priv *p = ao->priv;

    while (p->num_queued) {
        struct mp_aframe *f = p->queue[0];
        double media = mp_aframe_get_pts(f), pts = stamp(ao, f);
        double len = frame_secs(ao, f);
        uint8_t **data = mp_aframe_get_data_ro(f);
        int bytes = mp_aframe_get_size(f) * ao->sstride;
        const void *packet = data[0];
        if (p->codec == ESPLUS_AC3 || p->codec == ESPLUS_EAC3) {
            bytes = unwrap_burst(ao, packet, bytes);
            packet = p->bitstream;
        }
        enum esplus_submit r = bytes ?
            esplus_submit(p->esplus, ESPLUS_AUDIO, packet, bytes, pts, len, NULL, 0) :
            ESPLUS_ERROR;
        if (r == ESPLUS_AGAIN)
            return;
        if (r == ESPLUS_OK && pts != MP_NOPTS_VALUE) {
            if (p->start_pts == MP_NOPTS_VALUE)
                p->start_pts = pts;
            p->end_pts = pts + len;
            p->media_end = media + len * mp_aframe_get_speed(f);
            p->own_time |= mp_aframe_get_speed(f) != 1.0;
        }
        talloc_free(f);
        memmove(&p->queue[0], &p->queue[1], --p->num_queued * sizeof(p->queue[0]));
    }
}

static void clear_queue(struct priv *p)
{
    for (int n = 0; n < p->num_queued; n++)
        talloc_free(p->queue[n]);
    p->num_queued = 0;
}

static int init(struct ao *ao)
{
    struct priv *p = ao->priv;
    int channels = PASSTHROUGH_CHANNELS;

    // MPV_ESPLUS_AUDIO=surround (Nuvio's "Surround (lossless)"): mpv decodes
    // (TrueHD and DTS-HD MA losslessly) and the TV gets up to 7.1 PCM, 24-bit
    // in 32, at the track's own rate; anything else: stereo S16 at 48 kHz.
    const char *mode = getenv("MPV_ESPLUS_AUDIO");
    bool surround = mode && !strcmp(mode, "surround");
    int max_ch = 2, bits = 16;
    if (surround)
        esplus_audio_limits(&max_ch, &bits);
    bool spdif = af_fmt_is_spdif(ao->format);
    int rate = ao->samplerate;
    if (!surround || (rate != 44100 && rate != 48000 && rate != 96000))
        rate = 48000;

    struct mp_chmap_sel sel = {0};
    if (spdif) {
        if (ao->format == AF_FORMAT_S_AC3) {
            p->codec = ESPLUS_AC3;
        } else if (ao->format == AF_FORMAT_S_EAC3) {
            p->codec = ESPLUS_EAC3;
        } else {
            return -1;
        }
        mp_chmap_sel_add_map(&sel, &(struct mp_chmap)MP_CHMAP_INIT_STEREO);
    } else {
        static const char *const maps[] = {"7.1", "5.1(side)", "5.1"};
        for (int n = 0; n < MP_ARRAY_SIZE(maps); n++) {
            struct mp_chmap m;
            if (mp_chmap_from_str(&m, bstr0(maps[n])) && m.num <= max_ch)
                mp_chmap_sel_add_map(&sel, &m);
        }
        mp_chmap_sel_add_map(&sel, &(struct mp_chmap)MP_CHMAP_INIT_STEREO);
    }
    if (!ao_chmap_sel_adjust2(ao, &sel, &ao->channels, false))
        return -1;
    if (!spdif) {
        ao->format = bits == 32 ? AF_FORMAT_S32 : AF_FORMAT_S16;
        ao->samplerate = rate;
        p->codec = bits == 32 ? ESPLUS_PCM_S32 : ESPLUS_PCM_S16;
        channels = ao->channels.num;
    }
    ao->device_buffer = BUFFER_SECS * ao->samplerate;
    p->start_pts = p->end_pts = MP_NOPTS_VALUE;

    esplus_own(ao->global);
    p->esplus = esplus_get(ao->log);
    if (!p->esplus)
        return -1;
    esplus_set_wakeup(p->esplus, ESPLUS_AUDIO, wakeup, ao);
    bool ok = esplus_audio_open(p->esplus, p->codec, spdif ? 48000 : ao->samplerate, channels);
    if (!ok && !spdif && (channels > 2 || bits != 16 || rate != 48000)) {
        // Refused at once (not at prepare): plain stereo as before.
        MP_WARN(ao, "the TV refused %d channels %d-bit %d Hz: stereo 16-bit 48 kHz\n",
                channels, bits, rate);
        ao->channels = (struct mp_chmap)MP_CHMAP_INIT_STEREO;
        ao->format = AF_FORMAT_S16;
        ao->samplerate = 48000;
        ao->device_buffer = BUFFER_SECS * ao->samplerate;
        p->codec = ESPLUS_PCM_S16;
        ok = esplus_audio_open(p->esplus, p->codec, 48000, 2);
    }
    if (!ok) {
        esplus_set_wakeup(p->esplus, ESPLUS_AUDIO, NULL, NULL);
        esplus_put(p->esplus);
        p->esplus = NULL;
        return -1;
    }
    return 0;
}

static void uninit(struct ao *ao)
{
    struct priv *p = ao->priv;

    clear_queue(p);
    if (!p->esplus)
        return;
    esplus_set_wakeup(p->esplus, ESPLUS_AUDIO, NULL, NULL);
    esplus_close(p->esplus, ESPLUS_AUDIO);
    esplus_put(p->esplus);
}

static void reset(struct ao *ao)
{
    struct priv *p = ao->priv;

    clear_queue(p);
    p->start_pts = p->end_pts = MP_NOPTS_VALUE;
    p->own_time = false;
    p->playing = false;
    esplus_flush(p->esplus, ESPLUS_AUDIO);
}

static void start(struct ao *ao)
{
    struct priv *p = ao->priv;

    p->playing = true;
    // ao_reset() clears mpv's hardware pause bookkeeping, but esplus stays paused.
    // The push AO only calls start once playback is unpaused.
    esplus_pause(p->esplus, false);
    esplus_play(p->esplus, true);
}

static bool set_pause(struct ao *ao, bool paused)
{
    struct priv *p = ao->priv;

    esplus_pause(p->esplus, paused);
    return true;
}

static bool audio_write(struct ao *ao, void **data, int samples)
{
    struct priv *p = ao->priv;

    struct mp_aframe *f = data[0];
    if (!f || p->num_queued == MAX_QUEUED)
        return false;
    p->queue[p->num_queued++] = mp_aframe_new_ref(f);
    drain_queue(ao);
    return true;
}

static void get_state(struct ao *ao, struct mp_pcm_state *state)
{
    struct priv *p = ao->priv;

    drain_queue(ao);
    esplus_poll(p->esplus);
    ao->cap_written = esplus_video_active(p->esplus);

    double queued = 0;
    for (int n = 0; n < p->num_queued; n++)
        queued += frame_secs(ao, p->queue[n]);
    if (p->end_pts != MP_NOPTS_VALUE) {
        double now = esplus_time(p->esplus);
        // The TV's word that it ran out of sound can come after the next was sent: right
        // after a jump it did, and with nothing left to play as the answer here, the
        // pictures were moved by the half second that was there. It holds only once the
        // clock stands.
        bool starved = !p->num_queued && esplus_audio_starved(p->esplus);
        int64_t t = mp_time_ns();
        if (!starved || now != p->still_at || p->end_pts != p->still_end) {
            p->still_at = now;
            p->still_end = p->end_pts;
            p->still_since = t;
        }
        if (now == MP_NOPTS_VALUE)
            now = p->start_pts;
        if (t - p->still_since < MP_TIME_MS_TO_NS(300))
            queued += MPMAX(0, p->end_pts - now);
    }

    state->delay = queued;
    state->queued_samples = lrint(queued * ao->samplerate);
    state->free_samples = p->num_queued ? 0 :
        MPMAX(0, ao->device_buffer - state->queued_samples);
    state->playing = p->playing &&
        (queued > 0.005 || !esplus_started(p->esplus));
}

static bool get_caps(struct ao *ao, struct ao_caps *caps)
{
    *caps = (struct ao_caps){.ac3 = true, .eac3 = true, .max_channels = 8};
    return true;
}

const struct ao_driver audio_out_esplus = {
    .description = "Tizen esplusplayer",
    .name = "esplus",
    .write_frames = true,
    .init = init,
    .get_caps = get_caps,
    .uninit = uninit,
    .reset = reset,
    .start = start,
    .set_pause = set_pause,
    .write = audio_write,
    .get_state = get_state,
    .priv_size = sizeof(struct priv),
};
