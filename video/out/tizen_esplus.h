#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "video/hwdec.h"

enum esplus_stream {
    ESPLUS_AUDIO = 0,
    ESPLUS_VIDEO = 1,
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

bool esplus_video_open(struct esplus *e, const struct esplus_video_info *info);
// bits: 16 (PCM S16LE) or 32 (PCM S32LE: 24-bit lossless audio, unpacked).
bool esplus_audio_open(struct esplus *e, int rate, int channels, int bits);
// Multichannel PCM ladder (MPV_ESPLUS_AUDIO=surround): the most channels and
// bits the TV has not refused yet in this process. A prepare that fails with
// more than stereo S16 steps it down and logs "the TV refused this audio"
// (Nuvio reopens at the same point).
void esplus_audio_limits(int *max_channels, int *bits);
void esplus_close(struct esplus *e, enum esplus_stream type);

void esplus_set_wakeup(struct esplus *e, enum esplus_stream type,
                       void (*cb)(void *ctx), void *ctx);

enum esplus_submit esplus_submit(struct esplus *e, enum esplus_stream type,
                                 const void *data, int len, double pts,
                                 double duration);
void esplus_submit_eos(struct esplus *e, enum esplus_stream type);

void esplus_flush(struct esplus *e, enum esplus_stream type);
void esplus_seek(double target, bool retry);
bool esplus_check_playback(double *timeout, double *retry_target);
void esplus_play(struct esplus *e, bool play);
void esplus_pause(struct esplus *e, bool paused);
void esplus_poll(struct esplus *e);
bool esplus_started(struct esplus *e);
double esplus_time(struct esplus *e);
// esplus_time() for the render thread: MP_NOPTS_VALUE instead of waiting
// while the session is busy (opening, seeking).
double esplus_time_nowait(struct esplus *e);
// The TV's own model of how much later its video plane reaches the screen
// than the graphics plane, in ms (read-only display-driver queries), or -1.
int esplus_display_delay_ms(struct esplus *e);

// How much earlier than a frame's due time the app should show mpv's picture
// (us): set while subtitles are drawn over the TV's video plane, 0 otherwise.
// vo_libmpv moves MPV_RENDER_PARAM_NEXT_FRAME_INFO's target_time by it.
extern _Atomic int esplus_present_ahead_us;

// Refresh-slot timing for subtitles over the TV's video plane: content frames
// the subtitles are drawn back by (0 = off) and the TV clock's lead.
extern _Atomic int esplus_slot_frames;
extern _Atomic int esplus_slot_tvoff_us;
bool esplus_vblank(int64_t *last_ns, int64_t *period_ns);
int esplus_slot_refreshes(void);
// When the app should be told a frame is due so that it hands the picture over
// in the refresh slot of the matching video frame; 0 when not in use.
int64_t esplus_slot_target(int64_t due_ns, int64_t dur_ns);
