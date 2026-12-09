#include <math.h>

#include "audio/aframe.h"
#include "audio/format.h"
#include "common/common.h"
#include "common/msg.h"
#include "video/out/webos_starfish.h"
#include "ao.h"
#include "internal.h"

#define BUFFER_SECS 0.5
#define MAX_QUEUED 8

struct priv {
    struct starfish *starfish;
    struct mp_aframe *queue[MAX_QUEUED];
    int num_queued;
    double start_pts;
    double end_pts;
    bool playing;
};

static void wakeup(void *ctx)
{
    ao_wakeup(ctx);
}

static double frame_secs(struct ao *ao, struct mp_aframe *f)
{
    return mp_aframe_get_size(f) / (double)ao->samplerate;
}

static void clear_queue(struct priv *p)
{
    for (int n = 0; n < p->num_queued; n++)
        talloc_free(p->queue[n]);
    p->num_queued = 0;
}

static void consume(struct ao *ao)
{
    struct priv *p = ao->priv;

    while (p->num_queued) {
        struct mp_aframe *f = p->queue[0];
        double pts = mp_aframe_get_pts(f);
        double len = frame_secs(ao, f);
        if (pts != MP_NOPTS_VALUE) {
            if (p->start_pts == MP_NOPTS_VALUE)
                p->start_pts = pts;
            p->end_pts = pts + len;
        }
        talloc_free(f);
        memmove(&p->queue[0], &p->queue[1], --p->num_queued * sizeof(p->queue[0]));
    }
}

static int init(struct ao *ao)
{
    struct priv *p = ao->priv;

    ao->format = AF_FORMAT_S16;
    ao->samplerate = 48000;
    struct mp_chmap_sel sel = {0};
    mp_chmap_sel_add_map(&sel, &(struct mp_chmap)MP_CHMAP_INIT_STEREO);
    if (!ao_chmap_sel_adjust2(ao, &sel, &ao->channels, false))
        return -1;
    ao->device_buffer = BUFFER_SECS * ao->samplerate;
    p->start_pts = p->end_pts = MP_NOPTS_VALUE;

    p->starfish = starfish_get(ao->log);
    if (!p->starfish)
        return -1;
    starfish_set_wakeup(p->starfish, STARFISH_AUDIO, wakeup, ao);
    return 0;
}

static void uninit(struct ao *ao)
{
    struct priv *p = ao->priv;

    clear_queue(p);
    if (!p->starfish)
        return;
    starfish_set_wakeup(p->starfish, STARFISH_AUDIO, NULL, NULL);
    starfish_put(p->starfish);
}

static void reset(struct ao *ao)
{
    struct priv *p = ao->priv;

    clear_queue(p);
    p->start_pts = p->end_pts = MP_NOPTS_VALUE;
    p->playing = false;
}

static void start(struct ao *ao)
{
    struct priv *p = ao->priv;

    p->playing = true;
}

static bool set_pause(struct ao *ao, bool paused)
{
    struct priv *p = ao->priv;

    starfish_pause(p->starfish, paused);
    return true;
}

static bool audio_write(struct ao *ao, void **data, int samples)
{
    struct priv *p = ao->priv;

    struct mp_aframe *f = data[0];
    if (!f || p->num_queued == MAX_QUEUED)
        return false;
    p->queue[p->num_queued++] = mp_aframe_new_ref(f);
    consume(ao);
    return true;
}

static void get_state(struct ao *ao, struct mp_pcm_state *state)
{
    struct priv *p = ao->priv;

    consume(ao);
    starfish_poll(p->starfish);

    double queued = 0;
    if (p->end_pts != MP_NOPTS_VALUE) {
        double now = starfish_time(p->starfish);
        if (now == MP_NOPTS_VALUE)
            now = p->start_pts;
        queued = MPMAX(0, p->end_pts - now);
    }

    state->delay = queued;
    state->queued_samples = lrint(queued * ao->samplerate);
    state->free_samples = MPMAX(0, ao->device_buffer - state->queued_samples);
    state->playing = p->playing &&
        (queued > 0.005 || !starfish_started(p->starfish));
}

const struct ao_driver audio_out_starfish = {
    .description = "webOS Starfish clock",
    .name = "starfish",
    .write_frames = true,
    .init = init,
    .uninit = uninit,
    .reset = reset,
    .start = start,
    .set_pause = set_pause,
    .write = audio_write,
    .get_state = get_state,
    .priv_size = sizeof(struct priv),
};
