#pragma once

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

bool esplus_video_open(struct esplus *e, const struct esplus_video_info *info);
bool esplus_audio_open(struct esplus *e, enum esplus_audio_codec codec,
                       int rate, int channels);
void esplus_close(struct esplus *e, enum esplus_stream type);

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
double esplus_time(struct esplus *e);
double esplus_rolling_time(struct esplus *e);
