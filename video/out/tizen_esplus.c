#include <dlfcn.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <math.h>
#include <signal.h>
#include <stdlib.h>
#include <unistd.h>
#include <stdatomic.h>
#include <string.h>

#include "common/common.h"
#include "common/msg.h"
#include "osdep/threads.h"
#include "osdep/timer.h"
#include "tizen_esplus.h"
#include "tizen_dlog_tap.h"


enum {
    MODE_DST_ROI = 5,
    DISPLAY_OVERLAY = 1,
    SUBMIT_FULL = 3,
    SUBMIT_SUCCESS = 4,
    BUFFER_UNDERRUN = 0,
    PCM_S16LE = 8,
    PCM_S16LE_LEGACY = 9,
    // esplusplayer_audio_mime_type (checked in the S95C's libesplusplayer:
    // 24-bit audio unpacked in 32 bits).
    PCM_S32LE = 16,
    SEEK_TIMEOUT_S = 2,
};

// Multichannel PCM ladder: each step is tried until the TV prepares with it.
static const struct { int ch, bits; } audio_ladder[] = {
    {8, 32}, {6, 32}, {6, 16}, {2, 16},
};
static atomic_int audio_level;   // for the life of the process

typedef struct {
    uint32_t type;
    const char *buffer;
    uint32_t buffer_size;
    uint64_t pts;
    uint64_t duration;
    void *matroska_color;
    uint32_t hdr10p_size;
    void *hdr10p;
} es_packet;

typedef struct {
    const char *codec_data;
    uint32_t codec_data_length;
    uint32_t mime_type;
    uint32_t width;
    uint32_t height;
    uint32_t max_width;
    uint32_t max_height;
    uint32_t framerate_num;
    uint32_t framerate_den;
} es_video_info;

typedef struct {
    const char *codec_data;
    uint32_t codec_data_length;
    uint32_t mime_type;
    uint32_t bitrate;
    uint32_t channels;
    uint32_t sample_rate;
} es_audio_info;

static struct {
    void *(*create)(void);
    int (*destroy)(void *);
    int (*open)(void *);
    int (*close)(void *);
    int (*prepare_async)(void *);
    int (*start)(void *);
    int (*stop)(void *);
    int (*pause)(void *);
    int (*resume)(void *);
    int (*get_state)(void *);
    int (*seek)(void *, uint64_t);
    int (*get_playing_time)(void *, uint64_t *);
    int (*set_ecore_display)(void *, int, void *, int, int, int, int);
    int (*set_display_mode)(void *, int);
    int (*set_display_roi)(void *, int, int, int, int);
    int (*set_display_visible)(void *, bool);
    int (*set_video_stream_info)(void *, es_video_info *);
    int (*set_audio_stream_info)(void *, es_audio_info *);
    int (*submit_packet)(void *, es_packet *);
    int (*submit_eos_packet)(void *, int);
    int (*activate)(void *, int);
    int (*deactivate)(void *, int);
    int (*set_error_cb)(void *, void *, void *);
    int (*set_buffer_status_cb)(void *, void *, void *);
    int (*set_eos_cb)(void *, void *, void *);
    int (*set_resource_conflicted_cb)(void *, void *, void *);
    int (*set_ready_to_prepare_cb)(void *, void *, void *);
    int (*set_prepare_async_done_cb)(void *, void *, void *);
    int (*set_ready_to_seek_cb)(void *, void *, void *);
    int (*set_seek_done_cb)(void *, void *, void *);
    // Decoded pictures for the app instead of the TV's video plane.
    int (*set_video_frame_buffer_type)(void *, int);
    int (*set_media_packet_video_decoded_cb)(void *, void *, void *);
    int (*decoded_buffer_destroy)(void *, void *);
    int (*set_alternative_video_resource)(void *, unsigned);
} fn;

struct esplus {
    int64_t prepared_at;
    struct mp_log *log;
    int refs;
    void *h;
    void *window;
    int win_w, win_h;
    int roi[4];
    int applied_roi[4];
    bool configured[2];
    struct esplus_video_info vinfo;
    uint8_t *vcodec;
    bool preparing, prepared, started, play, paused;
    bool seek_pending, seek_restarting;
    double seek_target;
    int64_t seek_deadline;
    bool audio_kept;
    int audio_rate, audio_channels, audio_bits;
    bool audio_needs_reopen;
    int submitted[2];
    atomic_bool stopping;   // teardown: what the old player reports is void
    bool video_flushed;     // the video starts over at a keyframe
    double restart_at;      // mpv should jump here, or MP_NOPTS_VALUE
    double skip_to;         // the target of the jump the player was made for, or 0
    _Atomic(int64_t) seek_at;
    int64_t report_at;
    int streak[2];
    int last_res[2];
    int last_buf[2];
    int seeks;
    atomic_bool ready[2];
    atomic_int prepare_result;
    atomic_bool failed;
    mp_mutex submit_lock;
    mp_cond submit_idle;
    int submitting;
    unsigned generation;
    mp_mutex cb_lock;
    mp_mutex roi_lock;
    void (*wakeup[2])(void *ctx);
    void *wakeup_ctx[2];
    int display_delay_ms;   // 0 = not read yet, -1 = unavailable
};

static mp_static_mutex lock = MP_STATIC_MUTEX_INITIALIZER;
static struct esplus *session;
static bool expected[2];
static int loaded;
static bool legacy;
static struct mp_log *glog;
static _Atomic(void *) live;
static struct sigaction previous[NSIG];

static bool bad(int r)
{
    return legacy ? !r : r != 0;
}

static const char *state_name(int st)
{
    static const char *const names[] = {"NONE", "IDLE", "READY", "PLAYING", "PAUSED", "MAX"};
    return st >= 0 && st < 6 ? names[st] : "?";
}

static int state_of(void *h)
{
    return h && fn.get_state ? fn.get_state(h) : -1;
}

static void release_live(void)
{
    void *h = atomic_exchange(&live, NULL);
    if (!h)
        return;
    fn.stop(h);
    fn.close(h);
    if (fn.destroy)
        fn.destroy(h);
}

static void on_fatal(int sig, siginfo_t *info, void *ctx)
{
    alarm(3);
    release_live();
    struct sigaction old = previous[sig];
    if (old.sa_flags & SA_SIGINFO && old.sa_sigaction) {
        old.sa_sigaction(sig, info, ctx);
    } else if (old.sa_handler != SIG_DFL && old.sa_handler != SIG_IGN && old.sa_handler) {
        old.sa_handler(sig);
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

static void install_guards(void)
{
    static const int fatal[] = {SIGSEGV, SIGBUS, SIGABRT, SIGILL, SIGFPE, SIGTERM};
    struct sigaction sa = {.sa_sigaction = on_fatal, .sa_flags = SA_SIGINFO | SA_RESETHAND};
    sigemptyset(&sa.sa_mask);
    for (size_t n = 0; n < MP_ARRAY_SIZE(fatal); n++)
        sigaction(fatal[n], &sa, &previous[fatal[n]]);
    atexit(release_live);
}

static bool load(struct mp_log *log)
{
    if (loaded)
        return loaded > 0;
    loaded = -1;
    glog = log;
    void *lib = dlopen("libesplusplayer.so", RTLD_NOW | RTLD_GLOBAL);
    if (!lib) {
        mp_err(log, "esplus: %s\n", dlerror());
        return false;
    }
#define SYM(name) \
    if (!(*(void **)&fn.name = dlsym(lib, "esplusplayer_" #name))) { \
        mp_err(log, "esplus: missing esplusplayer_" #name "\n"); \
        return false; \
    }
#define OPT(name) *(void **)&fn.name = dlsym(lib, "esplusplayer_" #name);
    OPT(set_video_frame_buffer_type) OPT(set_media_packet_video_decoded_cb)
    OPT(decoded_buffer_destroy) OPT(set_alternative_video_resource)
    SYM(create) SYM(open) SYM(close) SYM(prepare_async)
    SYM(start) SYM(stop) SYM(pause) SYM(resume) SYM(seek) SYM(get_playing_time)
    SYM(set_ecore_display) SYM(set_display_mode) SYM(set_display_roi)
    SYM(set_display_visible)
    SYM(submit_packet) SYM(submit_eos_packet)
    SYM(set_error_cb) SYM(set_buffer_status_cb) SYM(set_eos_cb)
    SYM(set_resource_conflicted_cb) SYM(set_ready_to_prepare_cb)
    SYM(set_prepare_async_done_cb) SYM(set_ready_to_seek_cb) SYM(set_seek_done_cb)
    OPT(destroy) OPT(activate) OPT(deactivate) OPT(get_state)
    OPT(set_video_stream_info) OPT(set_audio_stream_info)
#undef SYM
#undef OPT
    if (!fn.set_video_stream_info || !fn.set_audio_stream_info) {
        *(void **)&fn.set_video_stream_info = dlsym(lib, "esplusplayer_add_video_stream_info");
        *(void **)&fn.set_audio_stream_info = dlsym(lib, "esplusplayer_add_audio_stream_info");
        if (!fn.set_video_stream_info || !fn.set_audio_stream_info) {
            mp_err(log, "esplus: no stream info functions\n");
            return false;
        }
        legacy = true;
        mp_info(log, "esplus: older player library, using add_*_stream_info\n");
    }
    static const struct {
        const char *name;
        size_t size;
    } layouts[] = {
        {"get_size_of_esplusplayer_es_packet", sizeof(es_packet)},
        {"get_size_of_esplusplayer_video_stream_info", sizeof(es_video_info)},
        {"get_size_of_esplusplayer_audio_stream_info", sizeof(es_audio_info)},
    };
    for (size_t n = 0; n < MP_ARRAY_SIZE(layouts); n++) {
        int (*size)(void) = (int (*)(void))dlsym(lib, layouts[n].name);
        if (size && (size_t)size() != layouts[n].size) {
            mp_err(log, "esplus: %s is %d here, %zu expected\n",
                   layouts[n].name, size(), layouts[n].size);
            return false;
        }
    }
    tizen_dlog_tap_install(log);
    install_guards();
    mp_info(log, "esplus: %s API, get_state %s, destroy %s, activate %s\n",
            legacy ? "older (add_*)" : "set_*", fn.get_state ? "yes" : "no",
            fn.destroy ? "yes" : "no", fn.activate ? "yes" : "no");
    loaded = 1;
    return true;
}

static void wake(struct esplus *e, int type)
{
    mp_mutex_lock(&e->cb_lock);
    for (int n = 0; n < 2; n++) {
        if ((type < 0 || type == n) && e->wakeup[n])
            e->wakeup[n](e->wakeup_ctx[n]);
    }
    mp_mutex_unlock(&e->cb_lock);
}

static void on_error(int code, void *ud)
{
    struct esplus *e = ud;
    mp_err(e->log, "callback: error 0x%x\n", code);
    if (atomic_load(&e->stopping))
        return;
    atomic_store(&e->failed, true);
    wake(e, -1);
}

static void on_buffer(int type, int status, void *ud)
{
    struct esplus *e = ud;
    if (type >= 0 && type <= 1 && e->last_buf[type] != status + 1) {
        e->last_buf[type] = status + 1;
        mp_info(e->log, "callback: buffer %s %s\n", type ? "video" : "audio",
                status == BUFFER_UNDERRUN ? "underrun" : "overrun");
    }
    if (status == BUFFER_UNDERRUN)
        wake(ud, type);
}

static void on_eos(void *ud)
{
    struct esplus *e = ud;
    mp_info(e->log, "callback: eos\n");
}

static void on_conflict(void *ud)
{
    struct esplus *e = ud;
    mp_err(e->log, "callback: resource conflicted, lost the decoder to another player\n");
    atomic_store(&e->failed, true);
    wake(e, -1);
}

static void on_ready(int type, void *ud)
{
    struct esplus *e = ud;
    mp_info(e->log, "callback: ready for %s data\n", type ? "video" : "audio");
    if (type < 0 || type > 1)
        return;
    atomic_store(&e->ready[type], true);
    wake(e, type);
}

static void on_prepared(bool ok, void *ud)
{
    struct esplus *e = ud;
    if (atomic_load(&e->stopping)) {
        // Stopping a player that still prepares ends its prepare as failed.
        mp_info(e->log, "callback: prepare given up (ok=%d)\n", ok);
        return;
    }
    mp_info(e->log, "callback: prepare done ok=%d\n", ok);
    if (ok && e->configured[ESPLUS_AUDIO])
        mp_info(e->log, "audio to the TV: %d channels, %d-bit PCM, %d Hz\n",
                e->audio_channels, e->audio_bits, e->audio_rate);
    atomic_store(&e->prepare_result, ok ? 1 : -1);
    if (!ok) {
        if (e->configured[ESPLUS_AUDIO] && (e->audio_channels > 2 || e->audio_bits != 16)) {
            // More than stereo S16: step the audio down before blaming the video.
            int lv = atomic_load(&audio_level);
            int n = MP_ARRAY_SIZE(audio_ladder);
            while (lv < n - 1 && audio_ladder[lv].ch >= e->audio_channels &&
                   audio_ladder[lv].bits >= e->audio_bits)
                lv++;
            atomic_store(&audio_level, lv);
            mp_err(e->log, "prepare failed: the TV refused this audio (%d channels, %d-bit, %d Hz); "
                   "next: up to %d channels, %d-bit\n", e->audio_channels, e->audio_bits,
                   e->audio_rate, audio_ladder[lv].ch, audio_ladder[lv].bits);
        } else {
            mp_err(e->log, "prepare failed\n");
        }
        atomic_store(&e->failed, true);
    }
    wake(e, -1);
}

static void on_ready_to_seek(int type, uint64_t time, void *ud)
{
    struct esplus *e = ud;
    int64_t started = atomic_load(&e->seek_at);
    mp_info(e->log, "callback: ready to seek %s at %llu after %.0f ms\n",
            type ? "video" : "audio", (unsigned long long)time,
            started ? (mp_time_ns() - started) / 1e6 : -1.0);
    on_ready(type, ud);
}

static void on_seek_done(void *ud)
{
    struct esplus *e = ud;
    int64_t started = atomic_load(&e->seek_at);
    mp_info(e->log, "callback: seek done after %.0f ms\n",
            started ? (mp_time_ns() - started) / 1e6 : -1.0);
    wake(ud, -1);
}

struct esplus *esplus_get(struct mp_log *log)
{
    mp_mutex_lock(&lock);
    struct esplus *e = NULL;
    if (load(log)) {
        if (!session) {
            session = talloc_zero(NULL, struct esplus);
            session->restart_at = MP_NOPTS_VALUE;
            session->log = mp_log_new(session, log, "esplus");
            session->seek_target = MP_NOPTS_VALUE;
            mp_mutex_init(&session->submit_lock);
            mp_cond_init(&session->submit_idle);
            mp_mutex_init(&session->cb_lock);
            mp_mutex_init(&session->roi_lock);
            tizen_dlog_tap_install(session->log);
        }
        e = session;
        e->refs++;
    }
    mp_mutex_unlock(&lock);
    return e;
}

static void drop_pictures(void *h);
static void give_back(void *h, bool all);

static void teardown(struct esplus *e)
{
    if (e->h)
        MP_INFO(e, "teardown (state %s, prepared %d, started %d)\n",
                state_name(state_of(e->h)), e->prepared, e->started);
    // Stop first so a submit blocked by the renderer can finish before destruction.
    void *h = atomic_exchange(&live, NULL);
    if (h) {
        bool pictures = esplus_pictures();
        atomic_store(&e->stopping, true);
        if (pictures)
            drop_pictures(h);
        fn.stop(h);
        mp_mutex_lock(&e->submit_lock);
        while (e->submitting)
            mp_cond_wait(&e->submit_idle, &e->submit_lock);
        mp_mutex_unlock(&e->submit_lock);
        if (pictures)
            give_back(h, true);   // came while it stopped
        fn.close(h);
        if (fn.destroy)
            fn.destroy(h);
        atomic_store(&e->stopping, false);
    }
    e->generation++;
    e->h = NULL;
    e->preparing = e->prepared = e->started = e->seek_pending = false;
    e->seek_restarting = e->audio_needs_reopen = false;
    e->seek_target = MP_NOPTS_VALUE;
    e->seek_deadline = 0;
    atomic_store(&e->seek_at, 0);
    e->configured[0] = e->configured[1] = false;
    e->audio_kept = false;
    atomic_store(&e->ready[0], false);
    atomic_store(&e->ready[1], false);
    atomic_store(&e->prepare_result, 0);
    atomic_store(&e->failed, false);
    memset(e->applied_roi, 0, sizeof(e->applied_roi));
}

void esplus_put(struct esplus *e)
{
    if (!e)
        return;
    mp_mutex_lock(&lock);
    if (--e->refs == 0) {
        teardown(e);
        tizen_dlog_tap_attach(NULL);
        mp_cond_destroy(&e->submit_idle);
        mp_mutex_destroy(&e->submit_lock);
        mp_mutex_destroy(&e->cb_lock);
        mp_mutex_destroy(&e->roi_lock);
        talloc_free(e);
        session = NULL;
    }
    mp_mutex_unlock(&lock);
}

static void legacy_error(int code)
{
    if (session)
        on_error(code, session);
}

static void legacy_buffer(int type, int status)
{
    if (session)
        on_buffer(type, status, session);
}

static void legacy_eos(void)
{
    if (session)
        on_eos(session);
}

static void legacy_conflict(void)
{
    if (session)
        on_conflict(session);
}

static void legacy_ready(int type)
{
    if (session)
        on_ready(type, session);
}

static void legacy_ready_to_seek(int type, uint64_t time)
{
    if (session)
        on_ready_to_seek(type, time, session);
}

static void legacy_prepared(int ok)
{
    if (session)
        on_prepared(ok & 0xff, session);
}

static void legacy_seek_done(void)
{
    if (session)
        on_seek_done(session);
}

bool esplus_headless(void)
{
    const char *v = getenv("MPV_ESPLUS_HEADLESS");
    return v && v[0] && strcmp(v, "0") != 0;
}

static void apply_roi(struct esplus *e)
{
    int roi[4];
    mp_mutex_lock(&e->roi_lock);
    memcpy(roi, e->roi, sizeof(roi));
    mp_mutex_unlock(&e->roi_lock);
    if (!e->h || !e->window || roi[2] <= 0 || roi[3] <= 0 ||
        !memcmp(roi, e->applied_roi, sizeof(roi)))
        return;
    if (bad(fn.set_display_roi(e->h, roi[0], roi[1], roi[2], roi[3])))
        MP_WARN(e, "set_display_roi %dx%d+%d+%d failed\n", roi[2], roi[3], roi[0], roi[1]);
    else
        MP_VERBOSE(e, "video at %dx%d+%d+%d\n", roi[2], roi[3], roi[0], roi[1]);
    memcpy(e->applied_roi, roi, sizeof(roi));
}

// Test (MPV_ESPLUS_VIDEO_SYNC=1): give the window a synced video subsurface
// before the player takes it. trackrenderer then uses that surface and the
// display server may hold the graphics plane to the video plane (GV Sync),
// so subtitles drawn in the window meet the TV's picture-processing delay.
static void video_surface_sync(struct esplus *e)
{
    static void *done_for;
    const char *env = getenv("MPV_ESPLUS_VIDEO_SURFACE"); // black on the S95C
    if (!env || strcmp(env, "1") != 0 || done_for == e->window)
        return;
    done_for = e->window;
    void *lib = dlopen("libecore_wl2.so.1", RTLD_NOW | RTLD_GLOBAL);
    if (!lib) {
        MP_WARN(e, "video sync: libecore_wl2 not loadable\n");
        return;
    }
    int (*create)(void *) = dlsym(lib, "ecore_wl2_window_video_surface_create");
    void (*sync_set)(void *, int) = dlsym(lib, "ecore_wl2_window_video_surface_sync_set");
    void *(*get)(void *) = dlsym(lib, "ecore_wl2_window_video_surface_get");
    if (!create || !sync_set || !get) {
        MP_WARN(e, "video sync: ecore_wl2 video surface functions missing\n");
        return;
    }
    int created = create(e->window);
    sync_set(e->window, 1);
    MP_INFO(e, "video sync: video surface create %d, surface %p, sync on\n",
            created, get(e->window));
}

static void setup_display(struct esplus *e)
{
    if (!e->window)
        return;
    video_surface_sync(e);
    if (bad(fn.set_ecore_display(e->h, DISPLAY_OVERLAY, e->window, 0, 0, e->win_w, e->win_h)))
        MP_ERR(e, "set_ecore_display failed\n");
    if (bad(fn.set_display_mode(e->h, MODE_DST_ROI)))
        MP_WARN(e, "set_display_mode(DST_ROI) failed\n");
    fn.set_display_visible(e->h, true);
    apply_roi(e);
}

static bool ensure_open(struct esplus *e);

void esplus_set_window(struct esplus *e, void *window, int w, int h)
{
    mp_mutex_lock(&lock);
    bool open = e->h != NULL;
    e->window = window;
    e->win_w = w;
    e->win_h = h;
    if (ensure_open(e) && open)
        setup_display(e);
    mp_mutex_unlock(&lock);
}

void esplus_set_roi(struct esplus *e, int x, int y, int w, int h)
{
    mp_mutex_lock(&e->roi_lock);
    e->roi[0] = x;
    e->roi[1] = y;
    e->roi[2] = w;
    e->roi[3] = h;
    mp_mutex_unlock(&e->roi_lock);
}

void esplus_expect(enum esplus_stream type, bool on)
{
    mp_mutex_lock(&lock);
    expected[type] = on;
    mp_mutex_unlock(&lock);
}

// esplusplayer_decoded_video_packet, read from the TV's library. The pointer
// itself is the key for giving a picture back.
struct es_picture {
    uint64_t pts, duration;     // ms
    void *surface;              // tbm_surface_h
    const void *priv;
};

// tbm_surface_info_s
struct tbm_info {
    uint32_t width, height, format, bpp, size, num_planes;
    struct { void *ptr; uint32_t size, offset, stride; void *reserved[3]; } planes[4];
    void *reserved[4];
};

// The TV's decoded pictures on their way to the renderer. They come on the
// player's streaming thread when its clock reaches them, by reference (buffer
// type 2, no copy), and must be given back soon: the decoder has few buffers.
//
// Never call into the player from its own streaming thread or with frames.lock
// held: stopping it waits for that thread, and the app hung (S95C). Pictures to
// give back are collected and handed over by who holds the session
// lock: advance(), teardown() and return_thread().
#define MAX_PICTURES 4
#define MAX_BACK 64
static struct {
    mp_static_mutex lock;
    mp_cond wake;
    mp_cond back_wake;
    bool ready;
    void *h;                    // player they belong to, NULL: none
    unsigned generation;        // changes with the player
    struct es_picture *queue[MAX_PICTURES];
    int num;
    struct { struct es_picture *pic; void *fence; int64_t since; } back[MAX_BACK];
    int num_back, still_read;
    bool (*fence_done)(void *fence);
    void (*fence_drop)(void *fence);
    int count, taken, missed, passed, bad_return, latest;
    int64_t since, last, longest_gap;
    double waited;
    uint64_t last_pts, before_pts; // of the pictures that came last, ms
    int out;                    // pictures the TV has not got back
    struct { uint64_t pts; int late, out; } came[6]; // the last ones, the newest first
    // When pictures come, less their time: see esplus_picture_due().
    int64_t clock;
    int clock_num, clock_off;
} frames = {.lock = MP_STATIC_MUTEX_INITIALIZER};

// Give a picture back soon; frames.lock is held.
static void return_picture(struct es_picture *pic, void *fence)
{
    if (pic && frames.num_back < MAX_BACK) {
        if (fence && frames.fence_done(fence)) {
            frames.fence_drop(fence);
            fence = NULL;
        }
        frames.still_read += !!fence;
        frames.back[frames.num_back].pic = pic;
        frames.back[frames.num_back].fence = fence;
        frames.back[frames.num_back++].since = mp_time_ns();
        if (frames.ready)
            mp_cond_signal(&frames.back_wake);
    } else if (fence) {
        frames.fence_drop(fence);
    }
}

// Hand the collected ones to the player, unless the GPU still reads them (`all`: even
// then, the player goes). The session lock is held.
static void give_back(void *h, bool all)
{
    mp_mutex_lock(&frames.lock);
    for (int n = 0; n < frames.num_back;) {
        struct es_picture *pic = frames.back[n].pic;
        void *fence = frames.back[n].fence;
        if (fence && !all && !frames.fence_done(fence) &&
            mp_time_ns() - frames.back[n].since < MP_TIME_S_TO_NS(1)) {
            n++;
            continue;
        }
        if (fence)
            frames.fence_drop(fence);
        MP_TARRAY_REMOVE_AT(frames.back, frames.num_back, n);
        mp_mutex_unlock(&frames.lock);
        int rc = fn.decoded_buffer_destroy(h, pic);
        mp_mutex_lock(&frames.lock);
        frames.out--;
        frames.bad_return += bad(rc);
        n = 0;
    }
    mp_mutex_unlock(&frames.lock);
}

// Gives them back at once: the decoder leaves pictures out when it runs out of
// buffers, and advance() can be late. On a thread of its own, since the player
// took over 100 ms for it once, which made the drawing thread late.
static MP_THREAD_VOID return_thread(void *arg)
{
    mp_thread_set_name("esplus-back");
    for (;;) {
        mp_mutex_lock(&frames.lock);
        while (!frames.h || !frames.num_back)
            mp_cond_wait(&frames.back_wake, &frames.lock);
        mp_mutex_unlock(&frames.lock);
        mp_mutex_lock(&lock);
        if (session && session->h)
            give_back(session->h, false);
        mp_mutex_unlock(&lock);
        // What the GPU still reads: ask again soon.
        mp_mutex_lock(&frames.lock);
        if (frames.num_back)
            mp_cond_timedwait(&frames.back_wake, &frames.lock, MP_TIME_MS_TO_NS(2));
        mp_mutex_unlock(&frames.lock);
    }
    MP_THREAD_RETURN();
}

static struct es_picture *pop_picture(void)
{
    if (!frames.num)
        return NULL;
    struct es_picture *pic = frames.queue[0];
    frames.num--;
    memmove(&frames.queue[0], &frames.queue[1], frames.num * sizeof(frames.queue[0]));
    return pic;
}

// Before the player is stopped: pictures that still come go straight back, and
// those the renderer still has are not given back any more.
static void drop_pictures(void *h)
{
    mp_mutex_lock(&frames.lock);
    bool any = !!frames.h;
    if (any) {
        while (frames.num)
            return_picture(pop_picture(), NULL);
        frames.h = NULL;
        frames.generation++;
        frames.clock_num = frames.clock_off = 0;
        mp_cond_broadcast(&frames.wake);
    }
    mp_mutex_unlock(&frames.lock);
    if (any)
        give_back(h, true);
}

unsigned esplus_picture_generation(void)
{
    mp_mutex_lock(&frames.lock);
    unsigned r = frames.generation;
    mp_mutex_unlock(&frames.lock);
    return r;
}

void *esplus_picture_surface(struct es_picture *pic)
{
    return pic->surface;
}

void esplus_picture_fences(bool (*done)(void *fence), void (*drop)(void *fence))
{
    mp_mutex_lock(&frames.lock);
    frames.fence_done = done;
    frames.fence_drop = drop;
    mp_mutex_unlock(&frames.lock);
}

void esplus_picture_return(struct esplus *e, struct es_picture *pic, unsigned generation,
                           void *fence)
{
    mp_mutex_lock(&frames.lock);
    if (generation == frames.generation)
        return_picture(pic, fence);
    else if (fence)
        frames.fence_drop(fence);
    mp_mutex_unlock(&frames.lock);
}

static void keep_late_pictures(struct esplus *e);

struct es_picture *esplus_picture_take(struct esplus *e, double pts, double timeout)
{
    keep_late_pictures(e);
    struct es_picture *pic = NULL;
    int64_t start = mp_time_ns(), until = start + (int64_t)(timeout * 1e9);
    int64_t want = llrint(pts * 1000);
    int64_t next = 0; // the TV went on to a later picture without this one
    mp_mutex_lock(&frames.lock);
    while (frames.h) {
        // Whole milliseconds: a picture of the frame before is 16 or more away.
        while (frames.num && (int64_t)frames.queue[0]->pts < want - 4) {
            frames.passed++;
            return_picture(pop_picture(), NULL);
        }
        if (frames.num) {
            if ((int64_t)frames.queue[0]->pts <= want + 4)
                pic = pop_picture();
            else
                next = frames.queue[0]->pts;
            break;
        }
        if (mp_cond_timedwait_until(&frames.wake, &frames.lock, until))
            break;
    }
    if (pic)
        frames.taken++;
    else
        frames.missed++;
    int64_t now = mp_time_ns(), last = frames.last;
    uint64_t last_pts = frames.last_pts, before_pts = frames.before_pts;
    frames.waited += (now - start) / 1e6;
    // How late each of the last ones came, and how many the TV was without then.
    char came[200] = "";
    for (int n = 0; !pic && n < 6; n++) {
        size_t len = strlen(came);
        snprintf(came + len, sizeof(came) - len, " %.3f %+d ms %d out,", frames.came[n].pts / 1e3,
                 frames.came[n].late, frames.came[n].out);
    }
    mp_mutex_unlock(&frames.lock);
    if (!pic)
        MP_INFO(e, "no TV picture for %.3f: %s %.3f | waited %.0f ms | the TV's last two: "
                "%.3f and %.3f, %.0f ms ago | came:%s\n", want / 1e3, next ? "it went on to" : "none after",
                (next ? next : (int64_t)last_pts) / 1e3, (now - start) / 1e6, before_pts / 1e3,
                last_pts / 1e3, last ? (now - last) / 1e6 : -1, came);
    return pic;
}

// Follows the TV's clock by the arrival of its pictures; frames.lock is held. The
// first ones can come late, so the earliest counts; later a single one that is
// more than 10 ms off does not, but four in a row are a new clock.
static void note_clock(int64_t now, uint64_t pts_ms)
{
    int64_t at = now - (int64_t)pts_ms * 1000000, off = at - frames.clock;
    if (!frames.clock_num || (frames.clock_num < 6 && off < 0)) {
        frames.clock = at;
        frames.clock_off = 0;
    } else if (llabs(off) > MP_TIME_MS_TO_NS(10)) {
        if (++frames.clock_off < 4)
            return;
        frames.clock = at;
        frames.clock_num = frames.clock_off = 0;
    } else {
        frames.clock += off / 32;
        frames.clock_off = 0;
    }
    frames.clock_num++;
}

// How much later than its video the TV gets the sound, ms. It hands a picture over
// when its clock reaches it, and drawing a heavy one takes longer than the 22 ms
// that were left. With this the pictures come earlier, and esplus_time() and
// esplus_picture_due() make up for it: picture and sound stay together.
#define PICTURES_AHEAD_MS 40

static int pictures_ahead_ms(struct esplus *e)
{
    return e->configured[ESPLUS_VIDEO] && esplus_pictures() ? PICTURES_AHEAD_MS : 0;
}

// When the picture for pts is due (mp_time_ns), 0 if not known: a little after the
// TV hands it over. Its clock is even, while mpv's own A/V sync still moves by up
// to 30 ms for seconds after a jump, and every move was an uneven step.
int64_t esplus_picture_due(double pts)
{
    int64_t due = 0;
    mp_mutex_lock(&frames.lock);
    if (frames.h && frames.clock_num >= 2)
        due = frames.clock + llrint(pts * 1e9) + MP_TIME_MS_TO_NS(22 + PICTURES_AHEAD_MS);
    mp_mutex_unlock(&frames.lock);
    return due;
}

static void on_picture(const struct es_picture *pic, void *ctx)
{
    struct esplus *e = ctx;
    if (!pic)
        return;
    static int (*get_info)(void *, struct tbm_info *);
    static int (*num_bos)(void *);
    static bool looked;
    if (!looked) {
        looked = true;
        void *lib = dlopen("libtbm.so.1", RTLD_NOW);
        if (lib) {
            *(void **)&get_info = dlsym(lib, "tbm_surface_get_info");
            *(void **)&num_bos = dlsym(lib, "tbm_surface_internal_get_num_bos");
        }
    }
    int64_t now = mp_time_ns();
    // No session lock and no call into the player here: this is its streaming thread.
    mp_mutex_lock(&frames.lock);
    if (!frames.h) {
        frames.out++;
        return_picture((struct es_picture *)pic, NULL);
        mp_mutex_unlock(&frames.lock);
        return;
    }
    int n = frames.count++;
    if (n < 2) {
        struct tbm_info i = {0};
        int rc = pic->surface && get_info ? get_info(pic->surface, &i) : -1;
        char f[5] = {i.format & 0xFF, (i.format >> 8) & 0xFF, (i.format >> 16) & 0xFF,
                     (i.format >> 24) & 0xFF, 0};
        MP_INFO(e, "TV picture %d: pts %.3f, length %d ms | surface %p info %d: %ux%u %s bpp %u size %u, %u planes in %d "
                "buffers: stride %u/%u/%u offset %u/%u/%u size %u/%u/%u\n",
                n, pic->pts / 1e3, (int)pic->duration, pic->surface, rc,
                i.width, i.height, i.format ? f : "?", i.bpp, i.size, i.num_planes,
                pic->surface && num_bos ? num_bos(pic->surface) : -1,
                i.planes[0].stride, i.planes[1].stride, i.planes[2].stride,
                i.planes[0].offset, i.planes[1].offset, i.planes[2].offset,
                i.planes[0].size, i.planes[1].size, i.planes[2].size);
    }
    note_clock(now, pic->pts);
    memmove(&frames.came[1], &frames.came[0], sizeof(frames.came) - sizeof(frames.came[0]));
    frames.came[0].pts = pic->pts;
    frames.came[0].late = (now - (int64_t)pic->pts * 1000000 - frames.clock) / 1000000;
    frames.came[0].out = ++frames.out;
    frames.latest = MPMAX(frames.latest, frames.came[0].late);
    if (!frames.since)
        frames.since = now;
    if (frames.last)
        frames.longest_gap = MPMAX(frames.longest_gap, now - frames.last);
    frames.last = now;
    frames.before_pts = frames.last_pts;
    frames.last_pts = pic->pts;

    if (frames.num == MAX_PICTURES) {
        frames.passed++;
        return_picture(pop_picture(), NULL);
    }
    if (frames.num < MAX_PICTURES)
        frames.queue[frames.num++] = (struct es_picture *)pic;
    mp_cond_broadcast(&frames.wake);
    if (now - frames.since > MP_TIME_S_TO_NS(10)) {
        MP_INFO(e, "TV pictures 10s: %d came (longest gap %.0f ms, up to %d ms late), %d drawn, %d not "
                "there in time, %d passed over, %d refused back, %d still read by the GPU | waited %.1f ms per "
                "frame\n", frames.count, frames.longest_gap / 1e6, frames.latest, frames.taken,
                frames.missed, frames.passed, frames.bad_return, frames.still_read,
                frames.waited / MPMAX(frames.taken + frames.missed, 1));
        frames.since = 0;
        frames.longest_gap = frames.latest = 0;
        frames.count = 4;       // past the first ones, which are described
        frames.taken = frames.missed = frames.passed = frames.still_read = 0;
        frames.waited = 0;
    }
    mp_mutex_unlock(&frames.lock);
}

bool esplus_pictures(void)
{
    const char *env = getenv("MPV_ESPLUS_VIDEO_SYNC");
    return env && !strcmp(env, "1") && fn.set_video_frame_buffer_type &&
           fn.set_media_packet_video_decoded_cb && fn.decoded_buffer_destroy;
}

bool esplus_pictures_playing(void)
{
    mp_mutex_lock(&lock);
    bool r = session && session->h && session->configured[ESPLUS_VIDEO] && esplus_pictures();
    mp_mutex_unlock(&lock);
    return r;
}

// The player throws away each picture that its sink gets after the picture's time, be
// it by a fraction of a millisecond (max-lateness 0, set in CreateVideoSink_ of
// libtrackrenderer.so), and then shows one a second until it has caught up. That suits a
// sink that shows them. We ask for them PICTURES_AHEAD_MS early and show them
// ourselves, so a late one is still in time. The player has no call for this, and
// makes the sink itself: learn of it from GStreamer when it joins the pipeline.
static struct {
    union { void *p; } sink;    // GWeakRef
    bool ready;
    int now;                    // 0: not set yet, 1: keeps late ones, 2: the player's own rule
    void *(*weak_get)(void *ref);
    void (*weak_set)(void *ref, void *object);
    void (*unref)(void *object);
    void *(*value_object)(const void *value);
    const char *(*type_name)(void *instance);
    void (*set_lateness)(void *sink, int64_t ns);
    int64_t (*get_lateness)(void *sink);
} late;

int esplus_test_drop_late; // test: 1 leaves the player's own rule
int esplus_test_all_workers; // test: 1 starts all the subtitle threads at once
int esplus_test_start_ms; // test: another START_DELAY_MS
int esplus_test_full_speed; // test: 1 fills the queue at full speed after a jump
int esplus_test_inexact;  // test: 1 leaves the exact part of a Hi10P jump undone
int esplus_test_send_all; // test: 1 leaves nothing out on the way to a jump's target

// What goes into the TV's video decoder and what comes out, whoever shows it. A picture
// that went in and is not among those that come out before the next one is skipped.
#define TRACE_PTS 128
#define TRACE_LEAD 130
static struct {
    mp_static_mutex lock;
    void *(*static_pad)(void *element, const char *name);
    unsigned long (*add_probe)(void *pad, int mask, void *cb, void *ud, void *destroy);
    int in[TRACE_PTS];
    unsigned num_in, num_out, skipped;
    int last;
    int64_t last_at;
    int gap[4];     // ms between the last pictures that came out
    int64_t start, since;
    int64_t at[TRACE_LEAD];
    int pts[TRACE_LEAD];
    struct mp_log *log; // the running player's
} trace = {.lock = MP_STATIC_MUTEX_INITIALIZER};

static atomic_int heard;
int esplus_test_hear; // test: 1 keeps the decoder's own notes and shows them at a skip
#define NOTES 48
static struct {
    mp_static_mutex lock;
    int64_t at[NOTES];
    char text[NOTES][120];
    unsigned num;
} notes = {.lock = MP_STATIC_MUTEX_INITIALIZER};

static void show_notes(void)
{
    if (!esplus_test_hear)
        return;
    int64_t now = mp_time_ns();
    mp_mutex_lock(&notes.lock);
    for (unsigned n = notes.num > NOTES ? notes.num - NOTES : 0; n < notes.num; n++)
        mp_info(trace.log, "note %.1f ms before: %s\n", (now - notes.at[n % NOTES]) / 1e6,
                notes.text[n % NOTES]);
    mp_mutex_unlock(&notes.lock);
}

// The TV's decoder does not wait: a finished picture that nobody fetches in time is gone.
// Its threads in this process only pass packets and pictures on, but after a jump they
// had to queue behind everything else that starts up then. Tizen's CPU boosting makes
// them real-time threads.
int esplus_test_no_boost; // test: 1 leaves them as they are
static void boost_decoder(void)
{
    struct threads { int pid, *tid, count; };
    static int (*set)(struct threads, int, int, int);
    static bool looked;
    if (!looked) {
        looked = true;
        void *lib = dlopen("libcapi-system-resource.so.1", RTLD_NOW);
        if (lib)
            *(void **)&set = dlsym(lib, "resource_set_cpu_boosting");
    }
    if (!set || esplus_test_no_boost)
        return;
    int tid[16], count = 0;
    char names[160] = "";
    DIR *dir = opendir("/proc/self/task");
    for (struct dirent *d; dir && count < 16 && (d = readdir(dir));) {
        char path[64], name[20] = "";
        snprintf(path, sizeof(path), "/proc/self/task/%.12s/comm", d->d_name);
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        int len = fd < 0 ? -1 : read(fd, name, sizeof(name) - 1);
        if (fd >= 0)
            close(fd);
        if (len < 4 || strncmp(name, "omx", 3))
            continue;
        name[strcspn(name, "\n")] = 0;
        size_t used = strlen(names);
        snprintf(names + used, sizeof(names) - used, " %s", name);
        tid[count++] = atoi(d->d_name);
    }
    if (dir)
        closedir(dir);
    int rc = count ? set((struct threads){getpid(), tid, count}, 1, 0, -1) : 0;
    if (trace.log)
        mp_info(trace.log, "TV decoder: priority for%s -> %d\n", names, rc);
}

static int on_decoder_buffer(void *pad, void *info, void *ud)
{
    // GstPadProbeInfo: type, id, data. GstBuffer: a GstMiniObject (36 bytes here), the
    // pool, then the time in ns.
    const char *buffer = ((void **)info)[2];
    uint64_t pts = buffer ? *(const uint64_t *)(buffer + 40) : UINT64_MAX;
    if (pts == UINT64_MAX)
        return 1; // GST_PAD_PROBE_OK
    int ms = pts / 1000000;
    int64_t now = mp_time_ns();
    char lost[80] = "";
    int num = 0;
    bool table = false;
    mp_mutex_lock(&trace.lock);
    if (!ud) {
        trace.in[trace.num_in++ % TRACE_PTS] = ms;
    } else {
        if (!trace.num_out)
            trace.start = trace.since = now;
        for (unsigned n = 0; trace.num_out && n < MPMIN(trace.num_in, TRACE_PTS); n++) {
            if (trace.in[n] > trace.last + 4 && trace.in[n] < ms - 4) {
                size_t len = strlen(lost);
                snprintf(lost + len, sizeof(lost) - len, " %.3f", trace.in[n] / 1e3);
                num++;
            }
        }
        trace.skipped += num;
        trace.num_out++;
        trace.last = ms;
        memmove(trace.gap + 1, trace.gap, sizeof(trace.gap) - sizeof(trace.gap[0]));
        trace.gap[0] = trace.last_at ? (now - trace.last_at) / 1000000 : 0;
        trace.last_at = now;
        // test: how long before its time the decoder gives a picture out
        if (trace.num_out <= TRACE_LEAD) {
            trace.at[trace.num_out - 1] = now;
            trace.pts[trace.num_out - 1] = ms;
        }
        table = trace.num_out == TRACE_LEAD;
    }
    double played = (now - trace.start) / 1e9;
    unsigned in = trace.num_in, out = trace.num_out, skipped = trace.skipped;
    int gap[4];
    memcpy(gap, trace.gap, sizeof(gap));
    bool tell = ud && now - trace.since > MP_TIME_S_TO_NS(10);
    if (tell)
        trace.since = now;
    mp_mutex_unlock(&trace.lock);
    if (num && trace.log)
        mp_info(trace.log, "TV decoder: skipped%s, %.1f s after its start | ms between the last "
                "pictures: %d, before it %d %d %d | %u in, %u out\n", lost, played,
                gap[0], gap[1], gap[2], gap[3], in, out);
    if (ud && out == 1)
        boost_decoder();
    if (num && trace.log)
        show_notes();
    if (table && trace.log && frames.clock_num >= 2) {
        char row[900] = "";
        size_t len = 0;
        for (int n = 0; n < TRACE_LEAD && len < sizeof(row) - 24; n++) {
            bool gone = n && trace.pts[n] - trace.pts[n - 1] > 60;
            len += snprintf(row + len, sizeof(row) - len, "%s%d", gone ? " [skip] " : " ",
                (int)((frames.clock + trace.pts[n] * 1000000LL - trace.at[n]) / 1000000));
        }
        mp_info(trace.log, "TV decoder: ms ahead of each picture's time:%s\n", row);
    }
    if (tell && trace.log) {
        mp_info(trace.log, "TV decoder: %.0f s, %u in, %u out, %u skipped, %d notes heard\n",
                played, in, out, skipped, atomic_load(&heard));
    }
    return 1;
}

// Test only: what the TV's decoder itself says about buffers it leaves out. GStreamer's
// own log, only the decoder plugin's part of it, only the lines about that.
static const char *(*debug_text)(void *message);
static void (*note_level)(const char *, int);
static void (*note_active)(int);

static void on_gst_debug(void *category, int level, const char *file, const char *function,
                         int line, void *object, void *message, void *ud)
{
    atomic_fetch_add(&heard, 1);
    const char *text = debug_text(message);
    if (!text)
        return;
    mp_mutex_lock(&notes.lock);
    unsigned n = notes.num++ % NOTES;
    notes.at[n] = mp_time_ns();
    snprintf(notes.text[n], sizeof(notes.text[n]), "%s:%d %s", function ? function : "?", line, text);
    mp_mutex_unlock(&notes.lock);
}

static void hear_decoder(void *gst)
{
    static bool done;
    void (*add)(void *, void *, void *) =
        (void (*)(void *, void *, void *))dlsym(gst, "gst_debug_add_log_function");
    void (*level)(const char *, int) =
        (void (*)(const char *, int))dlsym(gst, "gst_debug_set_threshold_for_name");
    void (*active)(int) = (void (*)(int))dlsym(gst, "gst_debug_set_active");
    unsigned (*drop)(void *) = (unsigned (*)(void *))dlsym(gst, "gst_debug_remove_log_function");
    void *stock = dlsym(gst, "gst_debug_log_default");
    *(void **)&debug_text = dlsym(gst, "gst_debug_message_get");
    if (done || !add || !level || !active || !debug_text)
        return;
    done = true;
    if (drop && stock)
        drop(stock);
    add((void *)on_gst_debug, NULL, NULL);
    note_level = level;
    note_active = active;
}

static void trace_element(void *element, const char *type)
{
    if (trace.log)
        mp_info(trace.log, "TV player: uses %s\n", type);
    if (!strstr(type, "VideoDec") || !trace.static_pad || !trace.add_probe)
        return;
    if (note_level && note_active) {
        note_level("*omx*", esplus_test_hear ? 6 : 0);
        note_active(esplus_test_hear);
    }
    mp_mutex_lock(&trace.lock);
    trace.num_in = trace.num_out = trace.skipped = 0;
    trace.last_at = 0;
    mp_mutex_unlock(&trace.lock);
    static const char *const names[] = {"sink", "src"};
    for (int n = 0; n < 2; n++) {
        void *pad = trace.static_pad(element, names[n]);
        if (!pad)
            continue;
        trace.add_probe(pad, 1 << 4, (void *)on_decoder_buffer, n ? &trace : NULL, NULL);
        late.unref(pad);
    }
}

// "element-added" of any GstBin in the process: the bin, then the element.
static int on_element_added(void *hint, unsigned num, const void *values, void *ud)
{
    // A GValue is a type (a long) and 16 bytes, aligned to 8.
    const char *value = (const char *)values + 24;
    void *element = num > 1 ? late.value_object(value) : NULL;
    const char *name = element ? late.type_name(element) : NULL;
    // The audio has other sinks; the player uses this one only for pictures it gives away.
    if (name)
        trace_element(element, name);
    if (name && !strcmp(name, "GstFakeSink")) {
        late.weak_set(&late.sink, element);
        late.now = 0;
    }
    return 1; // stay
}

static void find_sink(struct esplus *e)
{
    if (late.ready)
        return;
    void *gobject = dlopen("libgobject-2.0.so.0", RTLD_NOW);
    void *gst = dlopen("libgstreamer-1.0.so.0", RTLD_NOW);
    void *base = dlopen("libgstbase-1.0.so.0", RTLD_NOW);
    if (!gobject || !gst || !base)
        return;
    unsigned long (*bin_type)(void) = (unsigned long (*)(void))dlsym(gst, "gst_bin_get_type");
    unsigned (*lookup)(const char *, unsigned long) =
        (unsigned (*)(const char *, unsigned long))dlsym(gobject, "g_signal_lookup");
    void *(*class_ref)(unsigned long) = (void *(*)(unsigned long))dlsym(gobject, "g_type_class_ref");
    unsigned long (*add_hook)(unsigned, unsigned, void *, void *, void *) =
        (unsigned long (*)(unsigned, unsigned, void *, void *, void *))
            dlsym(gobject, "g_signal_add_emission_hook");
    void (*weak_init)(void *, void *) = (void (*)(void *, void *))dlsym(gobject, "g_weak_ref_init");
    *(void **)&late.weak_get = dlsym(gobject, "g_weak_ref_get");
    *(void **)&late.weak_set = dlsym(gobject, "g_weak_ref_set");
    *(void **)&late.unref = dlsym(gobject, "g_object_unref");
    *(void **)&late.value_object = dlsym(gobject, "g_value_get_object");
    *(void **)&late.type_name = dlsym(gobject, "g_type_name_from_instance");
    *(void **)&late.set_lateness = dlsym(base, "gst_base_sink_set_max_lateness");
    *(void **)&late.get_lateness = dlsym(base, "gst_base_sink_get_max_lateness");
    if (!bin_type || !lookup || !class_ref || !add_hook || !weak_init || !late.weak_get ||
        !late.weak_set || !late.unref || !late.value_object || !late.type_name ||
        !late.set_lateness || !late.get_lateness || sizeof(void *) != 4)
        return;
    hear_decoder(gst);
    *(void **)&trace.static_pad = dlsym(gst, "gst_element_get_static_pad");
    *(void **)&trace.add_probe = dlsym(gst, "gst_pad_add_probe");
    weak_init(&late.sink, NULL);
    class_ref(bin_type()); // the signal exists once the class does
    unsigned id = lookup("element-added", bin_type());
    late.ready = id && add_hook(id, 0, (void *)on_element_added, NULL, NULL);
    MP_INFO(e, "late pictures: %s\n", late.ready ? "looking for the player's sink"
                                                 : "GStreamer does not tell of new elements");
}

// On the renderer's thread, for each picture.
static void keep_late_pictures(struct esplus *e)
{
    int want = esplus_test_drop_late ? 2 : 1;
    if (!late.ready || late.now == want)
        return;
    void *sink = late.weak_get(&late.sink);
    if (!sink)
        return;
    int64_t was = late.get_lateness(sink);
    late.set_lateness(sink, want == 1 ? -1 : 0);
    MP_INFO(e, "late pictures: %s (max-lateness %lld -> %lld)\n",
            want == 1 ? "kept" : "thrown away by the TV", (long long)was,
            (long long)late.get_lateness(sink));
    late.unref(sink);
    late.now = want;
}

static void ask_for_pictures(struct esplus *e)
{
    mp_mutex_lock(&frames.lock);
    if (!frames.ready) {
        mp_cond_init(&frames.wake);
        mp_cond_init(&frames.back_wake);
        frames.ready = true;
        mp_thread thread;
        if (!mp_thread_create(&thread, return_thread, NULL))
            mp_thread_detach(thread);
    }
    frames.h = e->h;
    frames.num = frames.count = frames.bad_return = frames.still_read = 0;
    frames.out = 0;
    frames.taken = frames.missed = frames.passed = frames.still_read = 0;
    frames.waited = 0;
    frames.since = frames.last = frames.longest_gap = frames.latest = 0;
    mp_mutex_unlock(&frames.lock);
    int cb = fn.set_media_packet_video_decoded_cb(e->h, on_picture, e);
    // The player reserves an output of the TV even though it shows nothing there.
    // 3: the main decoder with the second output. The main one is then free for
    // an app that shows the pictures on it; taking it would stop this player.
    // MPV_ESPLUS_VIDEO_RESOURCE overrides it: 0, the main output, leaves the
    // second one to an app that shows its own pictures there.
    const char *env = getenv("MPV_ESPLUS_VIDEO_RESOURCE");
    unsigned resource = env && env[0] >= '0' && env[0] <= '3' && !env[1] ? env[0] - '0' : 3;
    int out = fn.set_alternative_video_resource ?
              fn.set_alternative_video_resource(e->h, resource) : -1;
    int rc = fn.set_video_frame_buffer_type(e->h, 2);
    MP_INFO(e, "TV pictures for the app: buffers by reference -> %d, callback -> %d, "
            "output %u -> %d\n", rc, cb, resource, out);
}

static bool ensure_open(struct esplus *e)
{
    if (e->h)
        return true;
    if (!e->window && !esplus_headless()) {
        MP_ERR(e, "no window to show video on\n");
        return false;
    }
    e->h = fn.create();
    MP_INFO(e, "create -> %p\n", e->h);
    if (!e->h) {
        MP_ERR(e, "create failed\n");
        return false;
    }
    atomic_store(&live, e->h);
    // Not before: the player is what starts GStreamer.
    trace.log = e->log;
    find_sink(e);
    if (legacy) {
        fn.set_error_cb(e->h, legacy_error, NULL);
        fn.set_buffer_status_cb(e->h, legacy_buffer, NULL);
        fn.set_eos_cb(e->h, legacy_eos, NULL);
        fn.set_resource_conflicted_cb(e->h, legacy_conflict, NULL);
        fn.set_ready_to_prepare_cb(e->h, legacy_ready, NULL);
        fn.set_prepare_async_done_cb(e->h, legacy_prepared, NULL);
        fn.set_ready_to_seek_cb(e->h, legacy_ready_to_seek, NULL);
        fn.set_seek_done_cb(e->h, legacy_seek_done, NULL);
    } else {
        fn.set_error_cb(e->h, on_error, e);
        fn.set_buffer_status_cb(e->h, on_buffer, e);
        fn.set_eos_cb(e->h, on_eos, e);
        fn.set_resource_conflicted_cb(e->h, on_conflict, e);
        fn.set_ready_to_prepare_cb(e->h, on_ready, e);
        fn.set_prepare_async_done_cb(e->h, on_prepared, e);
        fn.set_ready_to_seek_cb(e->h, on_ready_to_seek, e);
        fn.set_seek_done_cb(e->h, on_seek_done, e);
    }
    int rc = fn.open(e->h);
    MP_INFO(e, "open -> %d (state %s)\n", rc, state_name(state_of(e->h)));
    if (bad(rc)) {
        MP_ERR(e, "open failed (%d)\n", rc);
        atomic_store(&live, NULL);
        if (fn.destroy)
            fn.destroy(e->h);
        e->h = NULL;
        return false;
    }
    if (esplus_pictures())
        ask_for_pictures(e);
    else
        setup_display(e);
    return true;
}

static void maybe_prepare(struct esplus *e)
{
    if (!e->h || e->preparing || e->prepared || atomic_load(&e->failed))
        return;
    for (int n = 0; n < 2; n++) {
        if (expected[n] && !e->configured[n])
            return;
    }
    if (!e->configured[0] && !e->configured[1])
        return;
    MP_INFO(e, "prepare with%s audio, with%s video\n",
               e->configured[0] ? "" : "out", e->configured[1] ? "" : "out");
    int rc = fn.prepare_async(e->h);
    MP_INFO(e, "prepare_async -> %d (state %s)\n", rc, state_name(state_of(e->h)));
    if (bad(rc)) {
        MP_ERR(e, "prepare_async failed (%d)\n", rc);
        atomic_store(&e->failed, true);
        return;
    }
    e->preparing = true;
}

static bool set_video(struct esplus *e, const struct esplus_video_info *info)
{
    es_video_info vi = {
        .codec_data = (const char *)info->codec_data,
        .codec_data_length = info->codec_data_len,
        .mime_type = info->mime,
        .width = info->w,
        .height = info->h,
        .max_width = MPMAX(info->w, 1920),
        .max_height = MPMAX(info->h, 1080),
        .framerate_num = info->fps_num > 0 ? info->fps_num : 30,
        .framerate_den = info->fps_den > 0 ? info->fps_den : 1,
    };
    int rc = fn.set_video_stream_info(e->h, &vi);
    if (bad(rc)) {
        MP_ERR(e, "set_video_stream_info failed (%d; mime %d %dx%d)\n",
               rc, info->mime, info->w, info->h);
        return false;
    }
    e->configured[ESPLUS_VIDEO] = true;
    return true;
}

bool esplus_video_open(struct esplus *e, const struct esplus_video_info *info)
{
    mp_mutex_lock(&lock);
    bool ok = false;
    if (e->prepared) {
        MP_ERR(e, "video stream changes during playback are not supported\n");
        goto done;
    }
    if (!ensure_open(e))
        goto done;
    talloc_free(e->vcodec);
    e->vcodec = info->codec_data_len > 0
        ? talloc_memdup(e, (void *)info->codec_data, info->codec_data_len) : NULL;
    e->vinfo = *info;
    e->display_delay_ms = 0;   // read again for this frame rate
    e->vinfo.codec_data = e->vcodec;
    ok = set_video(e, &e->vinfo);
done:
    mp_mutex_unlock(&lock);
    return ok;
}

static bool set_audio(struct esplus *e, int rate, int channels, int bits)
{
    int rc;
    es_audio_info ai = {
        .mime_type = bits == 32 ? PCM_S32LE : legacy ? PCM_S16LE_LEGACY : PCM_S16LE,
        .bitrate = rate * channels * bits,
        .channels = channels,
        .sample_rate = rate,
    };
    rc = fn.set_audio_stream_info(e->h, &ai);
    if (bad(rc))
        MP_WARN(e, "set_audio_stream_info returned %d\n", rc);
    return !bad(rc);
}

static bool reopen(struct esplus *e)
{
    bool video = e->configured[ESPLUS_VIDEO];
    teardown(e);
    if (!ensure_open(e))
        return false;
    e->skip_to = 0;
    if (video && !set_video(e, &e->vinfo)) {
        atomic_store(&e->failed, true);
        return false;
    }
    e->seek_pending = true;
    return true;
}

void esplus_audio_limits(int *max_channels, int *bits)
{
    int lv = atomic_load(&audio_level);
    *max_channels = audio_ladder[lv].ch;
    *bits = audio_ladder[lv].bits;
}

bool esplus_audio_open(struct esplus *e, int rate, int channels, int bits)
{
    mp_mutex_lock(&lock);
    bool ok = false;
    if (!ensure_open(e))
        goto done;
    if (e->audio_kept && e->audio_rate == rate && e->audio_channels == channels &&
        e->audio_bits == bits) {
        MP_INFO(e, "audio track changed while the player prepares, same stream goes on\n");
        e->audio_kept = false;
        e->configured[ESPLUS_AUDIO] = true;
        ok = true;
        goto done;
    }
    e->audio_kept = false;
    bool late = e->preparing || e->prepared;
    bool rebuild = e->audio_needs_reopen ||
                   (late && (legacy || !e->prepared || !fn.activate));
    if (!rebuild) {
        ok = set_audio(e, rate, channels, bits);
        if (ok && e->prepared) {
            int rc = fn.activate(e->h, ESPLUS_AUDIO);
            MP_INFO(e, "activate audio -> %d\n", rc);
            ok = !bad(rc);
        }
    }
    if (!ok && (late || rebuild)) {
        MP_WARN(e, "rebuilding the player for the new audio stream\n");
        ok = reopen(e) && set_audio(e, rate, channels, bits);
    }
    if (!ok) {
        MP_ERR(e, "could not open the audio stream (%d Hz, %d ch)\n", rate, channels);
        expected[ESPLUS_AUDIO] = false;
        if (e->configured[ESPLUS_VIDEO])
            maybe_prepare(e);
        else if (!atomic_load(&e->failed))
            teardown(e);
        goto done;
    }
    e->audio_rate = rate;
    e->audio_channels = channels;
    e->audio_bits = bits;
    if (channels > 2 || bits != 16)
        MP_INFO(e, "audio: offering the TV %d channels, %d-bit PCM, %d Hz\n", channels, bits, rate);
    e->configured[ESPLUS_AUDIO] = true;
    ok = true;
    maybe_prepare(e);
done:
    mp_mutex_unlock(&lock);
    return ok;
}

void esplus_close(struct esplus *e, enum esplus_stream type)
{
    mp_mutex_lock(&lock);
    if (e->configured[type]) {
        e->configured[type] = false;
        if (e->configured[!type] && e->prepared) {
            int rc = fn.deactivate ? fn.deactivate(e->h, type) : -1;
            MP_INFO(e, "deactivate %s -> %d\n", type ? "video" : "audio", rc);
            if (type == ESPLUS_AUDIO)
                e->audio_needs_reopen = !fn.deactivate || bad(rc);
        } else if (!e->configured[!type]) {
            teardown(e);
        } else if (type == ESPLUS_AUDIO) {
            // Still preparing: the player must not be touched until it has
            // both streams' data, and the next track has the same format.
            e->audio_kept = true;
        }
    }
    mp_mutex_unlock(&lock);
}

void esplus_set_wakeup(struct esplus *e, enum esplus_stream type,
                       void (*cb)(void *ctx), void *ctx)
{
    mp_mutex_lock(&e->cb_lock);
    e->wakeup[type] = cb;
    e->wakeup_ctx[type] = ctx;
    mp_mutex_unlock(&e->cb_lock);
}

static void report(struct esplus *e)
{
    int64_t now = mp_time_ns();
    if (now - e->report_at < MP_TIME_S_TO_NS(2))
        return;
    e->report_at = now;
    uint64_t ms = 0;
    int rc = e->started ? fn.get_playing_time(e->h, &ms) : -1;
    MP_INFO(e, "status: state %s, prepared %d started %d paused %d, ready a%d v%d, "
            "submitted a%d v%d, again streak a%d v%d, position %llu (rc %d), seeks %d\n",
            state_name(state_of(e->h)), e->prepared, e->started, e->paused,
            atomic_load(&e->ready[0]), atomic_load(&e->ready[1]),
            e->submitted[0], e->submitted[1], e->streak[0], e->streak[1],
            (unsigned long long)ms, rc, e->seeks);
}

// This decoder gives out one picture per frame time and no more, whatever it is told. If
// the clock starts with the first picture, it is never ahead, and it gets there by leaving
// pictures out: one or two after each jump, up to 17 s later. This long after the player
// is ready, the next pictures are waiting.
#define START_DELAY_MS 300

static void advance(struct esplus *e)
{
    if (!e->h || atomic_load(&e->failed))
        return;
    if (esplus_pictures())
        give_back(e->h, false);
    apply_roi(e);
    report(e);
    if (e->preparing && !e->prepared && atomic_load(&e->prepare_result) > 0) {
        MP_INFO(e, "prepared (state %s)\n", state_name(state_of(e->h)));
        e->preparing = false;
        e->prepared = true;
        e->prepared_at = mp_time_ns();
    }
    bool play = e->play || !e->configured[ESPLUS_AUDIO];
    if (e->prepared && play && !e->started &&
        esplus_pictures() && e->configured[ESPLUS_VIDEO] &&
        mp_time_ns() - e->prepared_at < MP_TIME_MS_TO_NS(esplus_test_start_ms ? esplus_test_start_ms : START_DELAY_MS))
        return; // asked again within a few ms
    if (e->prepared && play && !e->started) {
        int rc = fn.start(e->h);
        if (bad(rc)) {
            MP_ERR(e, "start failed (%d)\n", rc);
            atomic_store(&e->failed, true);
            return;
        }
        e->started = true;
        tizen_dlog_tap_install(e->log);
        MP_INFO(e, "start -> %d (state %s), %.0f ms after it was ready\n", rc,
                state_name(state_of(e->h)), (mp_time_ns() - e->prepared_at) / 1e6);
        if (e->paused)
            MP_INFO(e, "pause -> %d\n", fn.pause(e->h));
    }
}

void esplus_poll(struct esplus *e)
{
    mp_mutex_lock(&lock);
    advance(e);
    mp_mutex_unlock(&lock);
}

// Whether no other picture needs this one (Annex B). HEVC: only without
// temporal layers, where a picture of a higher layer could.
static bool unreferenced(int mime, const unsigned char *data, int len)
{
    for (int n = 0; n + 5 < len; n++) {
        if (data[n] || data[n + 1] || data[n + 2] != 1)
            continue;
        const unsigned char *nal = data + n + 3;
        if (mime == 2) {
            int type = nal[0] & 0x1F;
            if (type >= 1 && type <= 5)
                return !(nal[0] & 0x60);
        } else {
            int type = (nal[0] >> 1) & 0x3F;
            if (type < 32)
                return type < 16 && !(type & 1) && (nal[1] & 7) == 1;
        }
        n += 3;
    }
    return false;
}

enum esplus_submit esplus_submit(struct esplus *e, enum esplus_stream type,
                                 const void *data, int len, double pts,
                                 double duration)
{
    enum esplus_submit res = ESPLUS_ERROR;
    mp_mutex_lock(&lock);
    if (atomic_load(&e->failed) || !e->h || !e->configured[type])
        goto done;
    maybe_prepare(e);
    advance(e);
    // The TV's pictures: every jump gets a new player, so there is no need to
    // wait for the old one. Feeding it on meant that a second jump during the
    // set-up left the next player without a keyframe, and it never got ready.
    // Not for sound alone (Hi10P): it can start seconds before the target, and a new
    // player told to start at the target waited for ever for more of it.
    bool new_player = esplus_pictures() && e->configured[ESPLUS_VIDEO];
    if (e->seek_pending && (e->prepared || (new_player && e->preparing))) {
        if (e->seek_target == MP_NOPTS_VALUE)
            e->seek_target = pts == MP_NOPTS_VALUE ? 0 : pts;
        uint64_t ms = llrint(MPMAX(0, e->seek_target) * 1e3);
        MP_INFO(e, "seek to %.3f (state %s, a%d v%d submitted)\n", ms / 1e3,
                state_name(state_of(e->h)),
                e->submitted[0], e->submitted[1]);
        atomic_store(&e->ready[0], false);
        atomic_store(&e->ready[1], false);
        e->submitted[0] = e->submitted[1] = 0;
        e->streak[0] = e->streak[1] = 0;
        int64_t now = mp_time_ns();
        atomic_store(&e->seek_at, now);
        e->seeks++;
        if (new_player && !e->video_flushed) {
            // Only the sound was reset (another track): the new player would get
            // video from mid-stream. A real jump to the same place starts both.
            MP_INFO(e, "only the sound starts over: jumping to %.3f\n", ms / 1e3);
            e->seek_pending = false;
            e->restart_at = ms / 1e3;
            res = ESPLUS_AGAIN;
            goto done;
        }
        if (new_player) {
            // After esplusplayer_seek the TV takes packets but hands over no
            // picture any more (found in nuvioNL, same here). A new player
            // set up from the first packets after the jump does.
            bool audio = e->configured[ESPLUS_AUDIO];
            res = ESPLUS_AGAIN;
            if (!reopen(e) || (audio && !set_audio(e, e->audio_rate, e->audio_channels,
                                                   e->audio_bits))) {
                MP_ERR(e, "no new player for the jump\n");
                atomic_store(&e->failed, true);
                goto done;
            }
            e->configured[ESPLUS_AUDIO] = audio;
            e->seek_pending = e->video_flushed = false;
            // The video starts at the keyframe before; without this the clock
            // does too, and the picture stands until it reaches the target.
            int rc = fn.seek(e->h, ms);
            MP_INFO(e, "start position %.3f -> %d\n", ms / 1e3, rc);
            e->skip_to = ms / 1e3;
            maybe_prepare(e);
            MP_INFO(e, "jump to %.3f: a new player took %.0f ms\n", ms / 1e3,
                    (mp_time_ns() - now) / 1e6);
            goto done;
        }
        e->seek_deadline = now + MP_TIME_S_TO_NS(SEEK_TIMEOUT_S);
        int rc = fn.seek(e->h, ms);
        MP_INFO(e, "seek -> %d (state %s)\n", rc, state_name(state_of(e->h)));
        if (bad(rc)) {
            MP_ERR(e, "seek failed (%d)\n", rc);
            atomic_store(&e->failed, true);
            goto done;
        }
        e->seek_pending = false;
    }
    res = ESPLUS_AGAIN;
    if (!atomic_load(&e->ready[type]))
        goto done;
    // The TV decodes about 24 pictures a second here, whatever frame rate it is
    // told, so the way from the keyframe to the target took as long as playing
    // it. Leaving out what nothing refers to made 5.8 s into 1.8 (HEVC).
    if (type == ESPLUS_VIDEO && e->skip_to > 0 && pts != MP_NOPTS_VALUE &&
        !esplus_test_send_all && pts < e->skip_to - 0.1 && unreferenced(e->vinfo.mime, data, len))
    {
        res = ESPLUS_OK;
        goto done;
    }
    void *h = e->h;
    unsigned generation = e->generation;
    int count = e->submitted[type]++;
    if (type == ESPLUS_AUDIO && pts != MP_NOPTS_VALUE) {
        int ahead = pictures_ahead_ms(e);
        if (!count && ahead)
            MP_INFO(e, "the TV hands over pictures %d ms ahead of the sound\n", ahead);
        pts += ahead / 1e3;
    }
    mp_mutex_lock(&e->submit_lock);
    e->submitting++;
    mp_mutex_unlock(&e->submit_lock);
    mp_mutex_unlock(&lock);

    double unit = legacy ? 1e9 : 1e3;
    es_packet pkt = {
        .type = type,
        .buffer = data,
        .buffer_size = len,
        .pts = pts > 0 ? llrint(pts * unit) : 0,
        .duration = duration > 0 ? llrint(duration * unit) : 0,
    };
    int64_t t0 = mp_time_ns();
    int r = fn.submit_packet(h, &pkt);
    int64_t took = mp_time_ns() - t0;
    mp_mutex_lock(&e->submit_lock);
    if (!--e->submitting)
        mp_cond_signal(&e->submit_idle);
    mp_mutex_unlock(&e->submit_lock);
    mp_mutex_lock(&lock);
    if (generation != e->generation)
        goto done;
    if (count < 3 || took > MP_TIME_MS_TO_NS(100) || r != e->last_res[type])
        MP_INFO(e, "submit %s %d bytes pts %.3f -> %d in %.1f ms (#%d)\n",
                type ? "video" : "audio", len, pts, r, took / 1e6, count);
    e->last_res[type] = r;
    if (r == SUBMIT_SUCCESS) {
        e->streak[type] = 0;
        res = ESPLUS_OK;
    } else {
        e->streak[type]++;
        if (r != SUBMIT_FULL && r != 0) {
            MP_ERR(e, "submit_packet(%s) -> %d\n", type ? "video" : "audio", r);
            res = ESPLUS_ERROR;
        }
    }
done:
    mp_mutex_unlock(&lock);
    return res;
}

void esplus_submit_eos(struct esplus *e, enum esplus_stream type)
{
    mp_mutex_lock(&lock);
    if (e->h && e->configured[type] && atomic_load(&e->ready[type]))
        MP_INFO(e, "eos %s -> %d\n", type ? "video" : "audio", fn.submit_eos_packet(e->h, type));
    mp_mutex_unlock(&lock);
}

void esplus_flush(struct esplus *e, enum esplus_stream type)
{
    mp_mutex_lock(&lock);
    MP_INFO(e, "flush %s (h %d, prepared %d, preparing %d, started %d, state %s)%s\n",
            type ? "video" : "audio", !!e->h, e->prepared, e->preparing, e->started,
            state_name(state_of(e->h)), e->h && e->prepared ? "" : ", no seek will follow");
    if (e->h && (e->prepared || (esplus_pictures() && e->preparing))) {
        if (type == ESPLUS_VIDEO)
            e->video_flushed = true;
        e->seek_pending = true;
        e->seek_target = MP_NOPTS_VALUE;
        e->seek_deadline = 0;
        e->seek_restarting = false;
    }
    mp_mutex_unlock(&lock);
}

void esplus_seek(double target, bool retry)
{
    mp_mutex_lock(&lock);
    struct esplus *e = session;
    if (!e || !e->h || (!e->configured[0] && !e->configured[1]))
        goto done;

    if (!retry) {
        MP_INFO(e, "seek request %.3f (prepared %d, preparing %d, started %d)\n",
                target, e->prepared, e->preparing, e->started);
        e->seek_restarting = false;
        e->seek_deadline = 0;
        if (!e->prepared && !e->preparing) {
            MP_INFO(e, "playback starts at the first packet, ignoring the early seek\n");
            goto done;
        }
        e->seek_target = target;
        e->seek_pending = true;
        goto done;
    }

    bool audio = e->configured[ESPLUS_AUDIO];
    if (!reopen(e) || (audio && !set_audio(e, e->audio_rate, e->audio_channels, e->audio_bits))) {
        MP_ERR(e, "could not rebuild the player after the seek stalled\n");
        atomic_store(&e->failed, true);
        goto done;
    }
    e->configured[ESPLUS_AUDIO] = audio;

    // Modern players accept a resume position in Idle without seeking the renderer.
    if (!legacy && !esplus_pictures() && bad(fn.seek(e->h, llrint(MPMAX(0, target) * 1e3)))) {
        MP_ERR(e, "could not set the resume position on the rebuilt player\n");
        atomic_store(&e->failed, true);
        goto done;
    }

    e->seek_pending = e->video_flushed = false;
    // With pictures the player only gets ready once playback resumes (the sound
    // comes then), so a pause must not count as a failure.
    if (!esplus_pictures()) {
        e->seek_restarting = true;
        e->seek_deadline = mp_time_ns() + MP_TIME_S_TO_NS(SEEK_TIMEOUT_S);
    }
    maybe_prepare(e);
done:
    mp_mutex_unlock(&lock);
}

bool esplus_check_playback(double *timeout, double *retry_target)
{
    mp_mutex_lock(&lock);
    struct esplus *e = session;
    if (e && e->restart_at != MP_NOPTS_VALUE) {
        *retry_target = e->restart_at;
        e->restart_at = MP_NOPTS_VALUE;
    } else if (e && e->seek_deadline && !atomic_load(&e->failed)) {
        bool ready = !e->seek_restarting || e->prepared;
        for (int n = 0; n < 2; n++)
            ready &= !e->configured[n] || atomic_load(&e->ready[n]);

        if (ready) {
            e->seek_deadline = 0;
        } else {
            *timeout = MP_TIME_NS_TO_S(e->seek_deadline - mp_time_ns());
            if (*timeout <= 0) {
                e->seek_deadline = 0;
                if (e->seek_restarting) {
                    MP_ERR(e, "seek recovery timed out\n");
                    atomic_store(&e->failed, true);
                } else {
                    MP_WARN(e, "seek readiness timed out, rebuilding the player\n");
                    *retry_target = e->seek_target;
                }
            }
        }
    }
    bool ok = !e || !atomic_load(&e->failed);
    mp_mutex_unlock(&lock);
    return ok;
}

void esplus_play(struct esplus *e, bool play)
{
    mp_mutex_lock(&lock);
    e->play = play;
    advance(e);
    mp_mutex_unlock(&lock);
}

void esplus_pause(struct esplus *e, bool paused)
{
    mp_mutex_lock(&lock);
    if (e->paused != paused && e->started) {
        int rc = paused ? fn.pause(e->h) : fn.resume(e->h);
        MP_INFO(e, "%s -> %d\n", paused ? "pause" : "resume", rc);
        if (bad(rc))
            MP_WARN(e, "%s failed\n", paused ? "pause" : "resume");
    }
    e->paused = paused;
    mp_mutex_unlock(&lock);
}

bool esplus_video_active(struct esplus *e)
{
    mp_mutex_lock(&lock);
    bool active = e->configured[ESPLUS_VIDEO];
    mp_mutex_unlock(&lock);
    return active;
}

bool esplus_sound_only(void)
{
    mp_mutex_lock(&lock);
    bool r = session && session->configured[ESPLUS_AUDIO] &&
             !session->configured[ESPLUS_VIDEO] && !esplus_test_inexact;
    mp_mutex_unlock(&lock);
    return r;
}

bool esplus_started(struct esplus *e)
{
    mp_mutex_lock(&lock);
    bool r = e->started;
    mp_mutex_unlock(&lock);
    return r;
}

double esplus_time(struct esplus *e)
{
    double t = MP_NOPTS_VALUE;
    mp_mutex_lock(&lock);
    uint64_t ms;
    if (e->h && e->started && !bad(fn.get_playing_time(e->h, &ms)))
        t = (ms - (double)pictures_ahead_ms(e)) / 1e3;
    mp_mutex_unlock(&lock);
    return t;
}

double esplus_time_nowait(struct esplus *e)
{
    double t = MP_NOPTS_VALUE;
    if (mp_mutex_trylock(&lock))
        return t;
    uint64_t ms;
    if (e->h && e->started && !bad(fn.get_playing_time(e->h, &ms)))
        t = (ms - (double)pictures_ahead_ms(e)) / 1e3;
    mp_mutex_unlock(&lock);
    return t;
}

// Samsung display driver (sdp_drm), read-only GET_STATUS queries, found by
// static analysis of the S95C firmware:
//  - type 5 (DELAY_INFO): the driver's fixed model of the video plane's
//    delay for a frame rate (169 ms for 23.976p progressive, select 1);
//  - type 22 (GVSYNC_INFO): extra frames the motion processing (FRC) holds
//    video back in the current mode (0-2 output frames).
// Graphics (Fluxa's window with the subtitles) skip both.
struct sdp_get_status { uint32_t type, pad; uint64_t in_ptr, out_ptr; };
struct sdp_delay_in {
    uint32_t plane_id, rsv0[3];
    uint16_t fps_x100;
    uint8_t progressive, rsv1[5];
    uint8_t select, rsv2[7];
};
#define SDP_GET_STATUS 0xC0186459u
#define DRM_SET_CLIENT_CAP 0x4010640du
#define DRM_GET_PLANE_RES 0xC01064B5u

static int sdp_ioctl(int fd, uint32_t type, void *in, void *out)
{
    struct sdp_get_status req = {.type = type, .in_ptr = (uintptr_t)in,
                                 .out_ptr = (uintptr_t)out};
    int r;
    do {
        r = ioctl(fd, SDP_GET_STATUS, &req);
    } while (r == -1 && (errno == EINTR || errno == EAGAIN));
    return r ? -errno : 0;
}

int esplus_display_delay_ms(struct esplus *e)
{
    if (!e)
        return -1;
    if (e->display_delay_ms)
        return e->display_delay_ms;
    e->display_delay_ms = -1;
    unsigned num = e->vinfo.fps_num, den = e->vinfo.fps_den;
    unsigned fps_x100 = den ? (unsigned)((num * 100ull + den / 2) / den) : 0;
    // The driver only knows these rates (others count as 60): snap 23.98 to 23.97.
    static const unsigned rates[] = {2397, 2400, 2500, 2997, 3000, 5000, 5994, 6000};
    for (int i = 0; i < MP_ARRAY_SIZE(rates); i++) {
        if (abs((int)fps_x100 - (int)rates[i]) <= 2)
            fps_x100 = rates[i];
    }
    if (fps_x100 < 1000 || fps_x100 > 12000) {
        MP_WARN(e, "display delay: no frame rate (%u/%u)\n", num, den);
        return -1;
    }
    int fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        MP_WARN(e, "display delay: /dev/dri/card0: %s\n", mp_strerror(errno));
        return -1;
    }
    uint64_t cap[2] = {2 /* universal planes */, 1};
    ioctl(fd, DRM_SET_CLIENT_CAP, cap);
    uint32_t planes[64];
    struct { uint64_t ptr; uint32_t count, pad; } res = {(uintptr_t)planes, 64, 0};
    int nplanes = 0;
    if (ioctl(fd, DRM_GET_PLANE_RES, &res) == 0)
        nplanes = MPMIN(res.count, 64);
    uint64_t model = 0;
    int plane = -1, err = -ENODEV;
    for (int i = 0; i < nplanes && plane < 0; i++) {
        struct sdp_delay_in in = {.plane_id = planes[i], .fps_x100 = fps_x100,
                                  .progressive = 1, .select = 1};
        err = sdp_ioctl(fd, 5, &in, &model);
        if (!err)
            plane = planes[i];
    }
    uint32_t gap[2] = {0};
    int gap_err = sdp_ioctl(fd, 22, NULL, gap);
    close(fd);
    if (plane < 0 || model == 0 || model > 1000) {
        MP_WARN(e, "display delay: model query failed (%d planes, error %d)\n",
                nplanes, err);
        return -1;
    }
    unsigned gap_frames = gap_err ? 0 : MPMIN(gap[0], 4);
    e->display_delay_ms = (int)model + (int)lrint(gap_frames * 1000.0 / 60);
    MP_INFO(e, "display delay: TV model %d ms for %.3f fps (plane %d), motion "
            "processing %u frames%s, video %d ms behind graphics\n", (int)model,
            fps_x100 / 100.0, plane, gap_frames, gap_err ? " (query failed)" : "",
            e->display_delay_ms);
    return e->display_delay_ms;
}
