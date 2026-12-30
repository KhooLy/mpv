#pragma once

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#include "video/hwdec.h"

enum esplus_stream {
    ESPLUS_AUDIO = 0,
    ESPLUS_VIDEO = 1,
};

enum esplus_audio_codec {
    ESPLUS_PCM_S16,
    ESPLUS_PCM_S32,
    ESPLUS_AC3,
    ESPLUS_EAC3,
};

enum esplus_submit {
    ESPLUS_OK,
    ESPLUS_AGAIN,
    ESPLUS_ERROR,
};

struct esplus_video_info {
    int mime;
    int w, h;
    int fps_num, fps_den;
    const uint8_t *codec_data;
    int codec_data_len;
    float prim[8];
    float min_luma, max_luma;
    int max_cll, max_fall;
    bool full_range;
};

struct esplus_sink {
    struct mp_hwdec_ctx hwctx;
    struct esplus *session;
};

struct mp_log;
struct esplus;

struct esplus *esplus_get(struct mp_log *log);
void esplus_put(struct esplus *e);
bool esplus_headless(void);

void esplus_set_window(struct esplus *e, void *window, int w, int h);
void esplus_set_roi(struct esplus *e, int x, int y, int w, int h);

void esplus_expect(enum esplus_stream type, bool expected);

// The TV's player is one for the whole app, but the app may run other mpv instances
// (previews, reading subtitles ahead). The one whose sound or video last went to the TV
// owns it; what the others do, such as a jump, must not reach it.
struct mpv_global;
void esplus_own(struct mpv_global *global);
bool esplus_owned_by(struct mpv_global *global);
// The instance ends.
void esplus_disown(struct mpv_global *global);

bool esplus_video_open(struct esplus *e, const struct esplus_video_info *info);
// PCM: 16 bits (S16LE) or 32 (S32LE: 24-bit lossless audio, unpacked).
bool esplus_audio_open(struct esplus *e, enum esplus_audio_codec codec,
                       int rate, int channels);
// The last prepare failed because of the sound.
bool esplus_audio_refused(void);
// Multichannel PCM ladder (MPV_ESPLUS_AUDIO=surround): the most channels and
// bits the TV has not refused yet in this process. A prepare that fails with
// more than stereo S16 steps it down and logs "the TV refused this audio"
// (Nuvio reopens at the same point).
void esplus_audio_limits(int *max_channels, int *bits);
void esplus_close(struct esplus *e, enum esplus_stream type);

// The film's brightness limits, where its header had none (nits, 0: unknown).
void esplus_hdr_limits(struct esplus *e, double max_luma, double min_luma,
                       unsigned max_cll, unsigned max_fall);
void esplus_set_wakeup(struct esplus *e, enum esplus_stream type,
                       void (*cb)(void *ctx), void *ctx);

enum esplus_submit esplus_submit(struct esplus *e, enum esplus_stream type,
                                 const void *data, int len, double pts,
                                 double duration, const void *hdr10p,
                                 int hdr10p_len);
bool esplus_audio_starved(struct esplus *e);
void esplus_submit_eos(struct esplus *e, enum esplus_stream type);

void esplus_flush(struct esplus *e, enum esplus_stream type);
void esplus_seek(double target, bool retry);
bool esplus_check_playback(double *timeout, double *retry_target,
                           bool *started_video);
void esplus_play(struct esplus *e, bool play);
void esplus_pause(struct esplus *e, bool paused);
void esplus_poll(struct esplus *e);
bool esplus_started(struct esplus *e);
// The TV itself decodes and shows the video of this session.
bool esplus_video_active(struct esplus *e);

// "Subtitles in the picture" (MPV_ESPLUS_VIDEO_SYNC=1): the TV decodes, but
// hands its pictures to the app (tbm surfaces) instead of its video plane, and
// the renderer draws them together with the subtitles.
bool esplus_pictures(void);
// Before a video opens: whether the TV shows it itself although pictures are asked for.
void esplus_choose_route(int w, int h, double fps);
bool esplus_tv_shows_it(void);
// The video is more than the TV's decoder and the processor can do.
void esplus_refuse(bool on);
bool esplus_refused(void);
bool esplus_pictures_wanted(void); // the setting, whatever the video is
// Same, and a video is being played that way right now (not Hi10P).
bool esplus_pictures_playing(void);
struct es_picture;
// The picture of this pts, or NULL if it did not come within timeout seconds, or if the
// player is not the one of `generation` (any more).
struct es_picture *esplus_picture_take(struct esplus *e, double pts, double timeout,
                                       unsigned generation);
void *esplus_picture_surface(struct es_picture *pic);
bool esplus_first_is_wrong(void);   // the first picture shown is one of those with a wrong time   // tbm_surface_h
// generation: esplus_picture_generation() when it was taken.
// `fence`, if any, tells when the GPU has read it: the TV gets it back only then, since
// it decodes the next picture into it. It is dropped here in any case.
void esplus_picture_return(struct esplus *e, struct es_picture *pic, unsigned generation,
                           void *fence);
// How to ask for a fence (1: done, 0: not yet, -1: it cannot be asked) and drop it, from
// any thread.
void esplus_picture_fences(int (*state)(void *fence), void (*drop)(void *fence));
// One could not be asked. The drawing thread then waits for the GPU and says so.
bool esplus_fences_broken(void);
void esplus_fences_finished(void);
unsigned esplus_picture_generation(void);
// Test: 1 reads the number each picture of the test clip shows; more is also the rate
// the headers get.
extern int esplus_test;
// The TV decodes HEVC; read without the session lock.
extern _Atomic bool esplus_hevc;
// Pictures a decoder on the CPU has ready before playback starts after a jump.
#define ESPLUS_JUMP_LEAD 10
#define ESPLUS_HEAVY_LEAD 22        // where each picture takes most of the CPU, see calm_refill()
#define ESPLUS_HEAVY_REST 300   // ms after the start without decoding
#define ESPLUS_HEAVY_BYTES (75 << 10)

// The TV plays only the sound; mpv decodes the video (Hi10P).
bool esplus_sound_only(void);
// The player's clock will start at this time of the video, whenever its sound begins.
bool esplus_clock_starts_at(double pts);
int64_t esplus_picture_due(double pts);  // mp_time_ns, 0: not known
double esplus_time(struct esplus *e);
double esplus_session_time(void);        // of the running player
// esplus_time() for the render thread: MP_NOPTS_VALUE instead of waiting
// while the session is busy (opening, seeking).
double esplus_time_nowait(struct esplus *e);
// The TV's own model of how much later its video plane reaches the screen
// than the graphics plane, in ms (read-only display-driver queries), or -1.
int esplus_display_delay_ms(struct esplus *e);
double esplus_rolling_time(struct esplus *e);
