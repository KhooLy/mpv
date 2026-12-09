#include <dlfcn.h>
#include <math.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <player-factory/common.hpp>

#include "common/common.h"
#include "common/msg.h"
#include "mpv_talloc.h"
#include "osdep/compiler.h"
#include "osdep/threads.h"
#include "osdep/timer.h"
#include "webos_starfish.h"

#define LIBRARY "libplayerAPIs.so.1"
#define ACB_LIBRARY "libAcbAPI.so.1"
#define ACB_PLAYER_MSE 10
#define ACB_SINK_MAIN 0
#define ACB_FOREGROUND 1
#define ACB_UNLOADED 0
#define ACB_LOADED 1
#define ACB_PLAYING 2
#define ACB_PAUSED 3
#define OBJECT_SIZE 65536
#define STRING_SIZE 64
#define PLAYER_OFFSET 0x4c
#define MAX_FEED_AHEAD_NS 1600000000LL
#define MIN_SRC_BUFFER (1024 * 1024)
#define MAX_SRC_BUFFER_AUDIO (2 * 1024 * 1024)
#define MAX_SRC_BUFFER_VIDEO (8 * 1024 * 1024)
#define LOAD_WAIT_MS 1000
#define UNLOAD_WAIT_MS 1000
#define MAX_EVENTS 64

enum event_kind {
    EV_NONE,
    EV_FRAME_READY,
    EV_VIDEO_INFO,
    EV_AUDIO_INFO,
    EV_LOAD_COMPLETED,
    EV_UNLOAD_COMPLETED,
    EV_PLAYING,
    EV_PAUSED,
    EV_END_OF_STREAM,
    EV_ERROR,
};

struct event {
    enum event_kind kind;
    int64_t number;
    char *text;
};

struct sink {
    mp_mutex lock;
    int webos_major;
    bool live;
    bool unloaded;
    struct event events[MAX_EVENTS];
    int head, count;
    void (*wakeup[2])(void *ctx);
    void *wakeup_ctx[2];
};

struct cxx_string {
    const char *data;
    size_t len;
    uint8_t storage[16];
};

typedef void (*ctor_fn)(void *, const char *);
typedef void (*dtor_fn)(void *);
typedef bool (*load_fn)(void *, const char *,
                        void (*)(int, int64_t, const char *, void *), void *);
typedef void (*feed_fn)(void *, void *, const char *);
typedef bool (*verb_fn)(void *);
typedef bool (*text_fn)(void *, const char *);
typedef const char *(*media_id_fn)(void *);
typedef void (*get_pipeline_fn)(size_t *, const void *);
typedef void (*segment_fn)(void *);
typedef bool (*resolution_fn)(const struct cxx_string *, int *, int *, int *);
typedef int (*exported_window_fn)(const char *, int *, int *);
typedef bool (*change_audio_fn)(void *, const struct cxx_string *, const struct cxx_string *);
typedef bool (*get_content_info_fn)(void *, MEDIA_CUSTOM_CONTENT_INFO_T *);
typedef void (*set_content_info_fn)(void *, MEDIA_CUSTOM_SRC_TYPE_T,
                                    MEDIA_CUSTOM_CONTENT_INFO_T *);

typedef void (*acb_callback_fn)(long, long, long, long, long, const char *);

static struct {
    void *lib;
    long (*create)(void);
    bool (*initialize)(long, int, const char *, acb_callback_fn);
    bool (*set_sink)(long, int);
    bool (*set_media_id)(long, const char *);
    int (*set_state)(long, int, int, long *);
    int (*set_video)(long, const char *, long *);
    int (*set_audio)(long, const char *, long *);
    int (*set_window)(long, long, long, long, long, long, long, long, long, bool, long *);
    int (*finalize)(long);
    void (*destroy)(long);
} acb;

static struct {
    void *lib;
    ctor_fn ctor;
    dtor_fn dtor;
    load_fn load;
    feed_fn feed;
    bool feed_cow;
    dtor_fn cow_string_dtor;
    verb_fn play, pause, unload, notify_foreground, flush, push_eos;
    text_fn set_hdr_info, set_time_to_decode, set_play_rate;
    media_id_fn media_id;
    segment_fn send_segment;
    get_pipeline_fn get_pipeline;
    resolution_fn max_resolution;
    exported_window_fn set_exported_window;
    change_audio_fn change_audio;
    get_content_info_fn get_content_info;
    set_content_info_fn set_content_info;
} fn;

struct starfish {
    struct mp_log *log;
    int refs;
    void *obj;
    struct sink *sink;
    struct starfish_video_info vinfo;
    struct starfish_audio_info ainfo;
    struct starfish_hdr hdr;
    uint8_t *aextra;
    bool have_video, have_audio;
    bool loading, loaded, failed;
    bool seek_pending, flushed, started, ended, paused;
    bool audio_loaded;
    int64_t position_ns;
    int64_t video_delay_ns;
    double rate;
    long acb, acb_task;
    void (*wakeup[2])(void *ctx);
    void *wakeup_ctx[2];
    char *window_id;
    int src[4], dst[4];
    bool placed;
};

static mp_static_mutex lock = MP_STATIC_MUTEX_INITIALIZER;
static struct starfish *session;
static bool expected[2];
static int webos_major = 5;
static bool user_paused;
static double user_rate = 1;

static const char *video_codec_name[] = {"H264", "H265", "VP8", "VP9", "AV1"};

static bool load_library(struct mp_log *log)
{
    if (fn.lib)
        return true;
    void *lib = dlopen(LIBRARY, RTLD_LAZY | RTLD_NODELETE);
    if (!lib) {
        mp_err(log, "webos: %s\n", dlerror());
        return false;
    }
#define REQUIRED(field, name) \
    do { \
        *(void **)&fn.field = dlsym(lib, name); \
        if (!fn.field) { \
            mp_err(log, "webos: %s is missing\n", name); \
            return false; \
        } \
    } while (0)
#define OPTIONAL(field, name) (*(void **)&fn.field = dlsym(lib, name))
    REQUIRED(ctor, "_ZN17StarfishMediaAPIsC1EPKc");
    REQUIRED(dtor, "_ZN17StarfishMediaAPIsD1Ev");
    REQUIRED(load, "_ZN17StarfishMediaAPIs4LoadEPKcPFvixS1_PvES2_");
    REQUIRED(play, "_ZN17StarfishMediaAPIs4PlayEv");
    REQUIRED(pause, "_ZN17StarfishMediaAPIs5PauseEv");
    REQUIRED(unload, "_ZN17StarfishMediaAPIs6UnloadEv");
    REQUIRED(notify_foreground, "_ZN17StarfishMediaAPIs16notifyForegroundEv");
    REQUIRED(media_id, "_ZN17StarfishMediaAPIs10getMediaIDEv");
    REQUIRED(flush, "_ZN17StarfishMediaAPIs5flushEv");
    REQUIRED(push_eos, "_ZN17StarfishMediaAPIs7pushEOSEv");
    OPTIONAL(feed, "_ZN17StarfishMediaAPIs4FeedB5cxx11EPKc");
    if (!fn.feed) {
        OPTIONAL(feed, "_ZN17StarfishMediaAPIs4FeedEPKc");
        fn.feed_cow = true;
        *(void **)&fn.cow_string_dtor = dlsym(RTLD_DEFAULT, "_ZNSsD1Ev");
    }
    if (!fn.feed) {
        mp_err(log, "webos: Feed is missing\n");
        return false;
    }
    OPTIONAL(set_hdr_info, "_ZN17StarfishMediaAPIs10setHdrInfoEPKc");
    OPTIONAL(set_time_to_decode, "_ZN17StarfishMediaAPIs15setTimeToDecodeEPKc");
    OPTIONAL(set_play_rate, "_ZN17StarfishMediaAPIs11SetPlayRateEPKc");
    OPTIONAL(send_segment, "_ZN13mediapipeline14CustomPipeline16sendSegmentEventEv");
    OPTIONAL(get_pipeline, "_ZNK13mediapipeline14AbstractPlayer11getPipelineEv");
    OPTIONAL(change_audio, "_ZN17StarfishMediaAPIs16changeAudioCodecERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEES7_");
    OPTIONAL(get_content_info, "_ZN13mediapipeline14CustomPipeline15loadSpi_getInfoEP25MEDIA_CUSTOM_CONTENT_INFO");
    OPTIONAL(set_content_info, "_ZN13mediapipeline14CustomPipeline14setContentInfoE23MEDIA_CUSTOM_SRC_TYPE_TP25MEDIA_CUSTOM_CONTENT_INFO");
    OPTIONAL(max_resolution, webos_major >= 11
        ? "_ZN3smp4util21getMaxVideoResolutionERKNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEEPiS9_S9_"
        : "_ZN3smp4util21getMaxVideoResolutionENSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEEPiS7_S7_");
#undef REQUIRED
#undef OPTIONAL
    fn.lib = lib;
    return true;
}

static enum event_kind kind_of(int raw, int major)
{
    int type = major < 5 && raw > 0x1c ? raw + 2 : raw;
    switch (type) {
    case 0x00: return EV_FRAME_READY;
    case 0x04: return EV_VIDEO_INFO;
    case 0x07: return EV_AUDIO_INFO;
    case 0x12:
    case 0x13: return EV_ERROR;
    case 0x16: return EV_LOAD_COMPLETED;
    case 0x17: return EV_UNLOAD_COMPLETED;
    case 0x1a: return EV_PLAYING;
    case 0x1b: return EV_PAUSED;
    case 0x1c: return EV_END_OF_STREAM;
    default: return EV_NONE;
    }
}

static void callback(int raw, int64_t number, const char *text, void *data)
{
    struct sink *k = data;
    mp_mutex_lock(&k->lock);
    enum event_kind kind = kind_of(raw, k->webos_major);
    if (kind == EV_UNLOAD_COMPLETED)
        k->unloaded = true;
    if (k->live && kind != EV_NONE && k->count < MAX_EVENTS) {
        struct event *e = &k->events[(k->head + k->count++) % MAX_EVENTS];
        e->kind = kind;
        e->number = number;
        e->text = text && kind != EV_FRAME_READY ? strdup(text) : NULL;
        for (int n = 0; n < 2; n++) {
            if (k->wakeup[n])
                k->wakeup[n](k->wakeup_ctx[n]);
        }
    }
    mp_mutex_unlock(&k->lock);
}

static void wake(struct sink *k, enum starfish_stream type)
{
    mp_mutex_lock(&k->lock);
    if (k->wakeup[type])
        k->wakeup[type](k->wakeup_ctx[type]);
    mp_mutex_unlock(&k->lock);
}

static bool pop_event(struct sink *k, struct event *out)
{
    mp_mutex_lock(&k->lock);
    bool have = k->count > 0;
    if (have) {
        *out = k->events[k->head];
        k->head = (k->head + 1) % MAX_EVENTS;
        k->count--;
    }
    mp_mutex_unlock(&k->lock);
    return have;
}

static char *cat(char *s, const char *format, ...) MP_PRINTF_ATTRIBUTE(2, 3);

static char *cat(char *s, const char *format, ...)
{
    va_list ap;
    va_start(ap, format);
    s = talloc_vasprintf_append_buffer(s, format, ap);
    va_end(ap);
    return s;
}

static char *quoted(void *ta, const char *text)
{
    char *out = talloc_strdup(ta, "\"");
    for (; *text; text++) {
        if (*text == '"' || *text == '\\')
            out = talloc_strndup_append_buffer(out, "\\", 1);
        out = talloc_strndup_append_buffer(out, text, 1);
    }
    return talloc_strdup_append_buffer(out, "\"");
}

static const char *app_id(void)
{
    const char *id = getenv("APPID");
    return id && *id ? id : "com.fluxa.native";
}

static int aac_rate(const uint8_t *d, int len)
{
    static const int rates[16] = {
        96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050,
        16000, 12000, 11025, 8000, 7350, 0, 0, 0,
    };
    if (len < 2)
        return 0;
    int aot = (d[0] >> 3) & 0x1f;
    int rate = rates[((d[0] & 7) << 1) | (d[1] >> 7)];
    if ((aot == 2 || aot == 5 || aot == 29) && len >= 5) {
        int ext = (d[2] >> 3) & 0x1f;
        if (ext == 5 || ext == 29)
            rate = rates[((d[2] & 7) << 1) | (d[3] >> 7)];
    }
    return rate;
}

static char *base64(void *ta, const uint8_t *d, int len)
{
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char *out = talloc_size(ta, (len + 2) / 3 * 4 + 1);
    char *o = out;
    for (int i = 0; i < len; i += 3) {
        uint32_t v = d[i] << 16;
        if (i + 1 < len)
            v |= d[i + 1] << 8;
        if (i + 2 < len)
            v |= d[i + 2];
        *o++ = t[v >> 18 & 63];
        *o++ = t[v >> 12 & 63];
        *o++ = i + 1 < len ? t[v >> 6 & 63] : '=';
        *o++ = i + 2 < len ? t[v & 63] : '=';
    }
    *o = 0;
    return out;
}

static const char *audio_contents(void *ta, const struct starfish_audio_info *a,
                                  char **extra, bool immersive)
{
    int rate = a->rate;
    if (a->codec == STARFISH_AAC) {
        int parsed = aac_rate(a->extradata, a->extradata_len);
        if (parsed > 0)
            rate = parsed;
    }
    double freq = rate / 1000.0;
    *extra = talloc_strdup(ta, "");
    switch (a->codec) {
    case STARFISH_AAC:
        *extra = cat(*extra, ",\"aacInfo\":{\"channels\":%d,\"profile\":%d,"
                     "\"format\":\"%s\",\"frequency\":%g}",
                     a->channels, a->aac_profile + 1, a->aac_raw ? "raw" : "adts", freq);
        return "AAC";
    case STARFISH_AC3:
        return "AC3";
    case STARFISH_EAC3:
        *extra = cat(*extra, ",\"ac3PlusInfo\":{\"channels\":%d,\"frequency\":%g}",
                     a->channels + (a->atmos ? 2 : 0), freq);
        if (a->atmos && immersive)
            *extra = cat(*extra, ",\"immersive\":\"ATMOS\"");
        return "AC3 PLUS";
    case STARFISH_AC4:
        *extra = cat(*extra, ",\"ac4Info\":{\"channels\":%d,\"frequency\":%g}",
                     a->channels, freq);
        return "AC4";
    case STARFISH_DTS:
    case STARFISH_DTS_ES:
    case STARFISH_DTS_X:
        *extra = cat(*extra, ",\"dtsInfo\":{\"channels\":%d,\"frequency\":%g}",
                     a->channels, freq);
        return a->codec == STARFISH_DTS_ES ? "DTSE" :
               a->codec == STARFISH_DTS_X ? "DTSX" : "DTS";
    case STARFISH_OPUS:
        *extra = cat(*extra, ",\"opusInfo\":{\"channels\":%d,\"frequency\":%g,"
                     "\"streamHeader\":\"%s\"}", a->channels, freq,
                     base64(ta, a->extradata, a->extradata_len));
        return "OPUS";
    case STARFISH_MP3:
        return "MP3";
    }
    return "";
}

static char *load_payload(struct starfish *s, int64_t start_ns)
{
    void *ta = talloc_new(NULL);
    const struct starfish_video_info *v = &s->vinfo;
    char *id = quoted(ta, app_id());
    char *contents = talloc_strdup(ta, "");
    contents = cat(contents, "{\"codec\":{\"video\":\"%s\"", video_codec_name[v->codec]);
    char *extra = talloc_strdup(ta, "");
    if (s->have_audio) {
        const char *name = audio_contents(ta, &s->ainfo, &extra, true);
        contents = cat(contents, ",\"audio\":\"%s\"", name);
    }
    contents = cat(contents, "},\"format\":\"RAW\",\"provider\":%s", id);
    if (v->dv_profile > 0) {
        contents = cat(contents, ",\"DolbyHdrInfo\":{\"encryptionType\":\"clear\","
                       "\"profileId\":%d,\"trackType\":\"%s\"}",
                       v->dv_profile, v->dv_dual_layer ? "dual" : "single");
    }
    contents = cat(contents, ",\"esInfo\":{\"pauseAtDecodeTime\":true,\"seperatedPTS\":true,"
                   "\"ptsToDecode\":%lld,\"videoWidth\":%d,\"videoHeight\":%d",
                   (long long)start_ns, v->w, v->h);
    if (v->fps_num > 0 && v->fps_den > 0)
        contents = cat(contents, ",\"videoFpsValue\":%d,\"videoFpsScale\":%d",
                       v->fps_num, v->fps_den);
    contents = cat(contents, "}%s}", extra);

    char *opt = talloc_strdup(ta, "");
    opt = cat(opt, "{\"appId\":%s,\"transmission\":{\"contentsType\":\"LIVE\","
              "\"trickType\":\"client-side\"},\"seekMode\":\"keep-rate\","
              "\"useDroppedFrameEvent\":true", id);
    if (!s->have_audio)
        opt = cat(opt, ",\"needAudio\":false");
    opt = cat(opt, ",\"externalStreamingInfo\":{\"contents\":%s,\"streamQualityInfo\":true,"
              "\"streamQualityInfoNonFlushable\":true,\"streamQualityInfoCorruptedFrame\":true,"
              "\"bufferingCtrInfo\":{\"preBufferByte\":0,\"bufferMinLevel\":0,"
              "\"bufferMaxLevel\":0,\"qBufferLevelVideo\":0,"
              "\"srcBufferLevelVideo\":{\"minimum\":%d,\"maximum\":%d},"
              "\"qBufferLevelAudio\":0,"
              "\"srcBufferLevelAudio\":{\"minimum\":%d,\"maximum\":%d}}}",
              contents, MIN_SRC_BUFFER, MAX_SRC_BUFFER_VIDEO,
              MIN_SRC_BUFFER, MAX_SRC_BUFFER_AUDIO);
    if (s->window_id)
        opt = cat(opt, ",\"windowId\":%s", quoted(ta, s->window_id));
    if (fn.max_resolution) {
        struct cxx_string name = {0};
        const char *codec = video_codec_name[v->codec];
        name.data = codec;
        name.len = strlen(codec);
        memcpy(name.storage, &name.len, sizeof(name.len));
        int w = 0, h = 0, fps = 0;
        if (fn.max_resolution(&name, &w, &h, &fps) && w > 0 && h > 0)
            opt = cat(opt, ",\"adaptiveStreaming\":{\"adaptiveResolution\":true,"
                      "\"maxWidth\":%d,\"maxHeight\":%d,\"maxFrameRate\":%d}",
                      w, h, MPMAX(fps, 0));
    }
    opt = cat(opt, "}");
    char *out = talloc_asprintf(NULL, "{\"args\":[{\"mediaTransportType\":\"BUFFERSTREAM\","
                                "\"option\":%s}]}", opt);
    talloc_free(ta);
    return out;
}

static char *hdr_payload(const struct starfish_hdr *h)
{
    bool legacy = webos_major < 5;
    char *sei = talloc_strdup(NULL, "");
    int fields = 0;
    static const int order[3] = {1, 2, 0};
#define FIELD(...) \
    do { \
        sei = cat(sei, "%s", fields++ ? "," : ""); \
        sei = cat(sei, __VA_ARGS__); \
    } while (0)
    if (h->has_primaries) {
        for (int slot = 0; slot < 3; slot++) {
            FIELD("\"displayPrimariesX%d\":%ld", slot, lround(h->primaries[order[slot]][0] * 50000));
            FIELD("\"displayPrimariesY%d\":%ld", slot, lround(h->primaries[order[slot]][1] * 50000));
        }
        FIELD("\"whitePointX\":%ld", lround(h->white_point[0] * 50000));
        FIELD("\"whitePointY\":%ld", lround(h->white_point[1] * 50000));
    }
    if (h->has_luminance) {
        FIELD("\"minDisplayMasteringLuminance\":%ld", lround(h->min_luma * 10000));
        FIELD("\"maxDisplayMasteringLuminance\":%ld", lround(h->max_luma * 10000));
    }
    if (h->max_cll > 0)
        FIELD("\"maxContentLightLevel\":%d", h->max_cll);
    if (h->max_fall > 0)
        FIELD("\"maxPicAverageLightLevel\":%d", h->max_fall);
#undef FIELD
    if (!fields) {
        talloc_free(sei);
        return NULL;
    }
    char *out = talloc_asprintf(NULL, "{\"hdrType\":\"%s\"", h->type);
    out = cat(out, ",\"%s\":{%s}", legacy ? "mediaSei" : "sei", sei);
    out = cat(out, ",\"%s\":{\"transferCharacteristics\":%d,\"colorPrimaries\":%d,"
              "\"matrixCoeffs\":%d,\"videoFullRangeFlag\":%s}}",
              legacy ? "mediaVui" : "vui", h->transfer, h->color_primaries,
              h->matrix, h->full_range ? "true" : "false");
    talloc_free(sei);
    return out;
}

static void feed_json(char *buf, size_t size, const void *data, int len, int64_t pts_ns,
                      bool video)
{
    snprintf(buf, size, "{\"bufferAddr\":\"0x%lx\",\"bufferSize\":%d,\"pts\":%lld,\"esData\":%d}",
             (unsigned long)(uintptr_t)data, len, (long long)pts_ns, video ? 1 : 2);
}

static void release_shared(size_t counter)
{
    if (!counter)
        return;
    _Atomic int *use = (_Atomic int *)(counter + sizeof(void *));
    int count = atomic_load(use);
    while (count > 1 && !atomic_compare_exchange_weak(use, &count, count - 1))
        ;
}

static void acb_callback(long id, long task, long event, long app, long play,
                         const char *reply)
{
}

static bool load_acb(struct mp_log *log)
{
    if (acb.lib)
        return true;
    void *lib = dlopen(ACB_LIBRARY, RTLD_LAZY | RTLD_NODELETE);
    if (!lib) {
        mp_err(log, "webos: %s\n", dlerror());
        return false;
    }
#define REQUIRED(field, name) \
    do { \
        *(void **)&acb.field = dlsym(lib, name); \
        if (!acb.field) { \
            mp_err(log, "webos: %s is missing\n", name); \
            return false; \
        } \
    } while (0)
    REQUIRED(create, "AcbAPI_create");
    REQUIRED(initialize, "AcbAPI_initialize");
    REQUIRED(set_sink, "AcbAPI_setSinkType");
    REQUIRED(set_media_id, "AcbAPI_setMediaId");
    REQUIRED(set_state, "AcbAPI_setState");
    REQUIRED(set_video, "AcbAPI_setMediaVideoData");
    REQUIRED(set_window, "AcbAPI_setCustomDisplayWindow");
    REQUIRED(finalize, "AcbAPI_finalize");
    REQUIRED(destroy, "AcbAPI_destroy");
#undef REQUIRED
    *(void **)&acb.set_audio = dlsym(lib, "AcbAPI_setMediaAudioData");
    acb.lib = lib;
    return true;
}

static void acb_state(struct starfish *s, int state)
{
    if (s->acb)
        acb.set_state(s->acb, ACB_FOREGROUND, state, &s->acb_task);
}

static void acb_close(struct starfish *s)
{
    if (!s->acb)
        return;
    acb.finalize(s->acb);
    acb.destroy(s->acb);
    s->acb = 0;
    s->acb_task = 0;
}

static void acb_open(struct starfish *s)
{
    if (s->window_id || s->acb || !load_acb(s->log))
        return;
    s->acb = acb.create();
    if (s->acb && !acb.initialize(s->acb, ACB_PLAYER_MSE, app_id(), acb_callback)) {
        MP_WARN(s, "AcbAPI_initialize failed\n");
        acb_close(s);
    }
}

static void apply_placement(struct starfish *s)
{
    if (!s->loaded || s->vinfo.w <= 0)
        return;
    int src[4] = {0, 0, s->vinfo.w, s->vinfo.h};
    int dst[4] = {0, 0, 1920, 1080};
    if (s->placed) {
        memcpy(src, s->src, sizeof(src));
        memcpy(dst, s->dst, sizeof(dst));
    }
    if (s->acb) {
        acb.set_window(s->acb, src[0], src[1], src[2], src[3], dst[0], dst[1], dst[2], dst[3],
                       false, &s->acb_task);
    } else if (s->window_id && fn.set_exported_window) {
        fn.set_exported_window(s->window_id, src, dst);
    }
}

static void apply_rate(struct starfish *s)
{
    if (!s->loaded || !fn.set_play_rate || user_rate == s->rate)
        return;
    char payload[64];
    snprintf(payload, sizeof(payload), "{\"audioOutput\":%s,\"playRate\":%g}",
             fabs(user_rate) <= 2.0 ? "true" : "false", user_rate);
    if (!fn.set_play_rate(s->obj, payload))
        MP_WARN(s, "the TV refused playback speed %g\n", user_rate);
    s->rate = user_rate;
}

static void apply_pause(struct starfish *s)
{
    if (!s->loaded || s->paused == user_paused)
        return;
    (user_paused ? fn.pause : fn.play)(s->obj);
    s->paused = user_paused;
}

static void seek_to(struct starfish *s, int64_t pts_ns)
{
    char position[64];
    snprintf(position, sizeof(position), "{\"position\":%lld}", (long long)pts_ns);
    bool set = fn.set_time_to_decode && fn.set_time_to_decode(s->obj, position);
    if (!set)
        MP_WARN(s, "setTimeToDecode failed\n");

    size_t held[2] = {0, 0};
    void *player = *(void **)((uint8_t *)s->obj + PLAYER_OFFSET);
    if (player && fn.get_pipeline)
        fn.get_pipeline(held, player);
    void *pipeline = (void *)held[0];
    if (pipeline) {
        if (!set && webos_major < 11 && fn.get_content_info && fn.set_content_info) {
            MEDIA_CUSTOM_CONTENT_INFO_T info = {0};
            fn.get_content_info(pipeline, &info);
            info.ptsToDecode = pts_ns;
            fn.set_content_info(pipeline, MEDIA_CUSTOM_SRC_TYPE_ES, &info);
        }
        if (fn.send_segment)
            fn.send_segment(pipeline);
    }
    release_shared(held[1]);
}

static void handle(struct starfish *s, const struct event *e)
{
    const char *text = e->text ? e->text : "";
    switch (e->kind) {
    case EV_LOAD_COMPLETED:
        s->loaded = true;
        s->flushed = true;
        s->seek_pending = true;
        s->paused = false;
        s->rate = 1;
        if (s->acb) {
            acb.set_sink(s->acb, ACB_SINK_MAIN);
            acb.set_media_id(s->acb, fn.media_id(s->obj));
            acb_state(s, ACB_LOADED);
        }
        apply_placement(s);
        fn.play(s->obj);
        apply_rate(s);
        apply_pause(s);
        break;
    case EV_VIDEO_INFO:
        if (s->acb)
            acb.set_video(s->acb, text, &s->acb_task);
        break;
    case EV_AUDIO_INFO:
        if (s->acb && acb.set_audio)
            acb.set_audio(s->acb, text, &s->acb_task);
        break;
    case EV_FRAME_READY:
        s->started |= !s->flushed;
        s->position_ns = e->number;
        break;
    case EV_PLAYING:
        acb_state(s, ACB_PLAYING);
        break;
    case EV_PAUSED:
        acb_state(s, ACB_PAUSED);
        break;
    case EV_END_OF_STREAM:
        s->ended = true;
        break;
    case EV_ERROR:
        if (!s->loaded) {
            MP_ERR(s, "the TV pipeline failed to load: %s\n", text);
            s->failed = true;
        } else {
            MP_WARN(s, "pipeline error ignored: %s\n", text);
        }
        break;
    default:
        break;
    }
}

static void drain(struct starfish *s)
{
    struct event e;
    while (s->sink && pop_event(s->sink, &e)) {
        handle(s, &e);
        free(e.text);
    }
}

static void new_sink(struct starfish *s)
{
    s->sink = calloc(1, sizeof(*s->sink));
    mp_mutex_init(&s->sink->lock);
    s->sink->live = true;
    s->sink->webos_major = webos_major;
    memcpy(s->sink->wakeup, s->wakeup, sizeof(s->wakeup));
    memcpy(s->sink->wakeup_ctx, s->wakeup_ctx, sizeof(s->wakeup_ctx));
}

static void send_load(struct starfish *s)
{
    if (!s->sink)
        new_sink(s);
    if (!s->obj) {
        if (posix_memalign(&s->obj, 16, OBJECT_SIZE))
            abort();
        memset(s->obj, 0, OBJECT_SIZE);
        fn.ctor(s->obj, NULL);
    }
    acb_open(s);
    fn.notify_foreground(s->obj);
    char *payload = load_payload(s, s->position_ns);
    MP_VERBOSE(s, "load %s\n", payload);
    s->loading = fn.load(s->obj, payload, callback, s->sink);
    talloc_free(payload);
    if (!s->loading) {
        MP_ERR(s, "Load was rejected\n");
        s->failed = true;
        return;
    }
    s->audio_loaded = s->have_audio;
    if (s->vinfo.hdr) {
        char *hdr = hdr_payload(s->vinfo.hdr);
        if (hdr && fn.set_hdr_info && !fn.set_hdr_info(s->obj, hdr))
            MP_WARN(s, "setHdrInfo rejected\n");
        talloc_free(hdr);
    }
    int64_t deadline = mp_time_ns() + MP_TIME_MS_TO_NS(LOAD_WAIT_MS);
    while (drain(s), !s->loaded && !s->failed && mp_time_ns() < deadline)
        mp_sleep_ns(MP_TIME_MS_TO_NS(10));
    if (!s->loaded && !s->failed) {
        MP_ERR(s, "the TV pipeline did not load\n");
        s->failed = true;
    }
}

static void maybe_load(struct starfish *s)
{
    if (s->loading || s->failed || !s->have_video)
        return;
    if (expected[STARFISH_AUDIO] && !s->have_audio)
        return;
    send_load(s);
}

static void unload(struct starfish *s)
{
    if (!s->obj || !s->sink || !s->loading)
        return;
    fn.unload(s->obj);
    int64_t deadline = mp_time_ns() + MP_TIME_MS_TO_NS(UNLOAD_WAIT_MS);
    while (mp_time_ns() < deadline) {
        mp_mutex_lock(&s->sink->lock);
        bool done = s->sink->unloaded;
        mp_mutex_unlock(&s->sink->lock);
        if (done)
            break;
        mp_sleep_ns(MP_TIME_MS_TO_NS(10));
    }
    mp_mutex_lock(&s->sink->lock);
    s->sink->live = false;
    bool unloaded = s->sink->unloaded;
    mp_mutex_unlock(&s->sink->lock);
    struct event e;
    while (pop_event(s->sink, &e))
        free(e.text);
    acb_state(s, ACB_UNLOADED);
    acb_close(s);
    if (unloaded)
        fn.dtor(s->obj);
    s->obj = NULL;
    s->sink = NULL;
    s->loading = s->loaded = s->started = s->ended = false;
}

static void change_audio(struct starfish *s)
{
    if (webos_major < 6 || !fn.change_audio || !s->audio_loaded) {
        unload(s);
        maybe_load(s);
        return;
    }
    void *ta = talloc_new(NULL);
    char *extra = NULL;
    const char *codec = audio_contents(ta, &s->ainfo, &extra, false);
    char *info = talloc_asprintf(ta, "{%s}", *extra ? extra + 1 : "");
    struct cxx_string name = {.data = codec, .len = strlen(codec)};
    struct cxx_string options = {.data = info, .len = strlen(info)};
    memcpy(name.storage, &name.len, sizeof(name.len));
    memcpy(options.storage, &options.len, sizeof(options.len));
    if (!fn.change_audio(s->obj, &name, &options))
        MP_ERR(s, "the TV refused to switch audio to %s\n", codec);
    s->started = false;
    talloc_free(ta);
}

struct starfish *starfish_get(struct mp_log *log)
{
    mp_mutex_lock(&lock);
    struct starfish *s = NULL;
    const char *major = getenv("FLUXA_WEBOS_MAJOR");
    if (major && atoi(major) > 0)
        webos_major = atoi(major);
    if (load_library(log)) {
        if (!session) {
            session = talloc_zero(NULL, struct starfish);
            session->log = mp_log_new(session, log, "starfish");
        }
        s = session;
        s->refs++;
    }
    mp_mutex_unlock(&lock);
    return s;
}

void starfish_put(struct starfish *s)
{
    if (!s)
        return;
    mp_mutex_lock(&lock);
    if (--s->refs == 0) {
        unload(s);
        free(s->window_id);
        talloc_free(s);
        session = NULL;
        user_paused = false;
        user_rate = 1;
    }
    mp_mutex_unlock(&lock);
}

void starfish_set_window_id(struct starfish *s, const char *id)
{
    mp_mutex_lock(&lock);
    free(s->window_id);
    s->window_id = id ? strdup(id) : NULL;
    if (s->window_id && !fn.set_exported_window) {
        void *sdl = dlopen("libSDL2-2.0.so.0", RTLD_LAZY | RTLD_NOLOAD);
        if (!sdl)
            sdl = dlopen("libSDL2.so", RTLD_LAZY | RTLD_NOLOAD);
        if (sdl)
            *(void **)&fn.set_exported_window = dlsym(sdl, "SDL_webOSSetExportedWindow");
    }
    mp_mutex_unlock(&lock);
}

void starfish_set_placement(struct starfish *s, const int src[4], const int dst[4])
{
    mp_mutex_lock(&lock);
    if (!s->placed || memcmp(s->src, src, sizeof(s->src)) ||
        memcmp(s->dst, dst, sizeof(s->dst)))
    {
        memcpy(s->src, src, sizeof(s->src));
        memcpy(s->dst, dst, sizeof(s->dst));
        s->placed = true;
        apply_placement(s);
    }
    mp_mutex_unlock(&lock);
}

void starfish_expect(enum starfish_stream type, bool on)
{
    mp_mutex_lock(&lock);
    expected[type] = on;
    if (session)
        maybe_load(session);
    mp_mutex_unlock(&lock);
}

bool starfish_video_open(struct starfish *s, const struct starfish_video_info *info)
{
    mp_mutex_lock(&lock);
    bool ok = !s->failed;
    if (ok) {
        bool same = s->loaded && s->vinfo.codec == info->codec && s->vinfo.w == info->w &&
                    s->vinfo.h == info->h && s->vinfo.dv_profile == info->dv_profile &&
                    !s->vinfo.hdr == !info->hdr;
        if (s->loading && !same)
            unload(s);
        s->vinfo = *info;
        if (info->hdr) {
            s->hdr = *info->hdr;
            s->vinfo.hdr = &s->hdr;
        }
        s->have_video = true;
        maybe_load(s);
        ok = !s->failed;
    }
    mp_mutex_unlock(&lock);
    return ok;
}

bool starfish_audio_open(struct starfish *s, const struct starfish_audio_info *info)
{
    mp_mutex_lock(&lock);
    bool ok = !s->failed;
    if (ok) {
        s->ainfo = *info;
        talloc_free(s->aextra);
        s->aextra = info->extradata_len > 0
            ? talloc_memdup(s, (void *)info->extradata, info->extradata_len) : NULL;
        s->ainfo.extradata = s->aextra;
        s->have_audio = true;
        if (s->loaded)
            change_audio(s);
        else
            maybe_load(s);
        ok = !s->failed;
    }
    mp_mutex_unlock(&lock);
    return ok;
}

void starfish_close(struct starfish *s, enum starfish_stream type)
{
    mp_mutex_lock(&lock);
    if (type == STARFISH_AUDIO)
        s->have_audio = false;
    else
        s->have_video = false;
    mp_mutex_unlock(&lock);
}

void starfish_set_wakeup(struct starfish *s, enum starfish_stream type,
                         void (*cb)(void *ctx), void *ctx)
{
    mp_mutex_lock(&lock);
    s->wakeup[type] = cb;
    s->wakeup_ctx[type] = ctx;
    if (s->sink) {
        mp_mutex_lock(&s->sink->lock);
        s->sink->wakeup[type] = cb;
        s->sink->wakeup_ctx[type] = ctx;
        mp_mutex_unlock(&s->sink->lock);
    }
    mp_mutex_unlock(&lock);
}

enum starfish_submit starfish_submit(struct starfish *s, enum starfish_stream type,
                                     const void *data, int len, double pts)
{
    enum starfish_submit res = STARFISH_AGAIN;
    int64_t pts_ns = pts > 0 ? llrint(pts * 1e9) : 0;
    bool video = type == STARFISH_VIDEO;
    mp_mutex_lock(&lock);
    if (s->failed) {
        res = STARFISH_ERROR;
        goto done;
    }
    maybe_load(s);
    drain(s);
    if (!s->loaded)
        goto done;
    if (pts < 0) {
        res = STARFISH_OK;
        goto done;
    }
    if (s->seek_pending) {
        if (!video)
            goto done;
        s->seek_pending = false;
        seek_to(s, pts_ns);
        wake(s->sink, STARFISH_AUDIO);
    }
    if (video)
        pts_ns = MPMAX(pts_ns - s->video_delay_ns, 0);
    if (s->started && pts_ns - s->position_ns > MAX_FEED_AHEAD_NS)
        goto done;
    char payload[160];
    feed_json(payload, sizeof(payload), data, len, pts_ns, video);
    uint8_t reply[STRING_SIZE] __attribute__((aligned(16))) = {0};
    fn.feed(reply, s->obj, payload);
    const char *text = *(const char **)reply;
    if (!text) {
        res = STARFISH_OK;
        goto done;
    }
    bool full = strstr(text, "BufferFull");
    bool ok = full || strstr(text, "Ok");
    if (fn.feed_cow && fn.cow_string_dtor)
        fn.cow_string_dtor(reply);
    if (full)
        goto done;
    if (!ok)
        MP_WARN(s, "feed failed, packet dropped\n");
    else if (video)
        s->flushed = false;
    res = STARFISH_OK;
done:
    mp_mutex_unlock(&lock);
    return res;
}

void starfish_submit_eos(struct starfish *s)
{
    mp_mutex_lock(&lock);
    if (s->loaded && !fn.push_eos(s->obj))
        MP_WARN(s, "pushEOS rejected\n");
    mp_mutex_unlock(&lock);
}

void starfish_flush(struct starfish *s, enum starfish_stream type)
{
    mp_mutex_lock(&lock);
    if (type == STARFISH_VIDEO && s->loaded) {
        if (!fn.flush(s->obj))
            MP_WARN(s, "flush rejected\n");
        s->seek_pending = true;
        s->flushed = true;
        s->started = false;
        s->ended = false;
    }
    mp_mutex_unlock(&lock);
}

void starfish_user_pause(bool paused)
{
    mp_mutex_lock(&lock);
    user_paused = paused;
    if (session)
        apply_pause(session);
    mp_mutex_unlock(&lock);
}

void starfish_user_speed(double speed)
{
    mp_mutex_lock(&lock);
    user_rate = speed;
    if (session)
        apply_rate(session);
    mp_mutex_unlock(&lock);
}

void starfish_set_video_delay(struct starfish *s, double secs)
{
    mp_mutex_lock(&lock);
    s->video_delay_ns = llrint(secs * 1e9);
    mp_mutex_unlock(&lock);
}

void starfish_poll(struct starfish *s)
{
    mp_mutex_lock(&lock);
    drain(s);
    mp_mutex_unlock(&lock);
}

bool starfish_started(struct starfish *s)
{
    mp_mutex_lock(&lock);
    bool r = s->started;
    mp_mutex_unlock(&lock);
    return r;
}

bool starfish_ended(struct starfish *s)
{
    mp_mutex_lock(&lock);
    bool r = s->ended;
    mp_mutex_unlock(&lock);
    return r;
}

double starfish_time(struct starfish *s)
{
    mp_mutex_lock(&lock);
    double t = s->started ? s->position_ns / 1e9 : MP_NOPTS_VALUE;
    mp_mutex_unlock(&lock);
    return t;
}
