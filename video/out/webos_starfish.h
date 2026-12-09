#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "video/hwdec.h"

enum starfish_stream {
    STARFISH_AUDIO = 0,
    STARFISH_VIDEO = 1,
};

enum starfish_submit {
    STARFISH_OK,
    STARFISH_AGAIN,
    STARFISH_ERROR,
};

enum starfish_video_codec {
    STARFISH_H264,
    STARFISH_H265,
    STARFISH_VP8,
    STARFISH_VP9,
    STARFISH_AV1,
};

enum starfish_audio_codec {
    STARFISH_AAC,
    STARFISH_AC3,
    STARFISH_EAC3,
    STARFISH_AC4,
    STARFISH_DTS,
    STARFISH_DTS_ES,
    STARFISH_DTS_X,
    STARFISH_OPUS,
    STARFISH_MP3,
};

struct starfish_hdr {
    const char *type;
    bool has_primaries, has_luminance;
    double primaries[3][2];
    double white_point[2];
    double min_luma, max_luma;
    int max_cll, max_fall;
    int transfer, color_primaries, matrix;
    bool full_range;
};

struct starfish_video_info {
    enum starfish_video_codec codec;
    int w, h;
    int fps_num, fps_den;
    int dv_profile;
    bool dv_dual_layer;
    const struct starfish_hdr *hdr;
};

struct starfish_audio_info {
    enum starfish_audio_codec codec;
    int channels;
    int rate;
    int aac_profile;
    bool aac_raw;
    bool atmos;
    const uint8_t *extradata;
    int extradata_len;
};

struct mp_log;
struct starfish;

struct starfish_sink {
    struct mp_hwdec_ctx hwctx;
    struct starfish *session;
};

struct starfish *starfish_get(struct mp_log *log);
void starfish_put(struct starfish *s);

void starfish_set_window_id(struct starfish *s, const char *id);
void starfish_set_placement(struct starfish *s, const int src[4], const int dst[4]);

void starfish_expect(enum starfish_stream type, bool expected);

bool starfish_video_open(struct starfish *s, const struct starfish_video_info *info);
bool starfish_audio_open(struct starfish *s, const struct starfish_audio_info *info);
void starfish_close(struct starfish *s, enum starfish_stream type);

void starfish_set_wakeup(struct starfish *s, enum starfish_stream type,
                         void (*cb)(void *ctx), void *ctx);

enum starfish_submit starfish_submit(struct starfish *s, enum starfish_stream type,
                                     const void *data, int len, double pts);
void starfish_submit_eos(struct starfish *s);

void starfish_flush(struct starfish *s, enum starfish_stream type);
void starfish_user_pause(bool paused);
void starfish_user_speed(double speed);
void starfish_set_video_delay(struct starfish *s, double secs);
void starfish_poll(struct starfish *s);
bool starfish_started(struct starfish *s);
bool starfish_ended(struct starfish *s);
double starfish_time(struct starfish *s);
