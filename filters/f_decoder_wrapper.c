/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * mpv is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with mpv.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "config.h"

#include <float.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <math.h>
#include <assert.h>
#include <string.h>

#include <libavutil/buffer.h>
#include <libavutil/common.h>
#include <libavutil/rational.h>

#include "options/options.h"
#include "common/msg.h"
#include "options/m_config.h"
#include "osdep/timer.h"
#include "osdep/threads.h"

#include "demux/demux.h"
#include "demux/packet.h"
#include "demux/packet_pool.h"
#if HAVE_TIZEN_ESPLUS
#include <dirent.h>
#include <sys/resource.h>
#include "video/out/tizen_esplus.h"
#include "video/out/tizen_steps.h"
#endif
#if HAVE_WEBOS_STARFISH
#include "video/out/webos_starfish.h"
#endif

#include "common/codecs.h"
#include "common/global.h"
#include "common/recorder.h"
#include "misc/dispatch.h"

#include "audio/aframe.h"
#include "audio/out/ao.h"
#include "video/out/vo.h"
#include "video/csputils.h"

#include "demux/stheader.h"

#include "f_async_queue.h"
#include "f_decoder_wrapper.h"
#include "f_demux_in.h"
#include "f_lavfi.h"
#include "filter_internal.h"

#if HAVE_ANDROID
#include "misc/jni.h"
#endif

struct dec_queue_opts {
    bool use_queue;
    int64_t max_bytes;
    int64_t max_samples;
    double max_duration;
};

#define OPT_BASE_STRUCT struct dec_queue_opts

static const struct m_option dec_queue_opts_list[] = {
    {"enable", OPT_BOOL(use_queue)},
    {"max-secs", OPT_DOUBLE(max_duration), M_RANGE(0, DBL_MAX)},
    {"max-bytes", OPT_BYTE_SIZE(max_bytes), M_RANGE(0, M_MAX_MEM_BYTES)},
    {"max-samples", OPT_INT64(max_samples), M_RANGE(0, DBL_MAX)},
    {0}
};

static const struct m_sub_options vdec_queue_conf = {
    .opts = dec_queue_opts_list,
    .size = sizeof(struct dec_queue_opts),
    .defaults = &(const struct dec_queue_opts){
        .max_bytes = 512 * 1024 * 1024,
        .max_samples = 50,
        .max_duration = 2,
    },
};

static const struct m_sub_options adec_queue_conf = {
    .opts = dec_queue_opts_list,
    .size = sizeof(struct dec_queue_opts),
    .defaults = &(const struct dec_queue_opts){
        .max_bytes = 1 * 1024 * 1024,
        .max_samples = 48000,
        .max_duration = 1,
    },
};

#undef OPT_BASE_STRUCT
#define OPT_BASE_STRUCT struct dec_wrapper_opts

struct dec_wrapper_opts {
    double movie_aspect;
    int aspect_method;
    double fps_override;
    bool correct_pts;
    int video_rotate;
    char *audio_decoders;
    int audio_decoder_mode;
    int audio_output_mode;
    char *video_decoders;
    char *audio_spdif;
    struct dec_queue_opts *vdec_queue_opts;
    struct dec_queue_opts *adec_queue_opts;
    int64_t video_reverse_size;
    int64_t audio_reverse_size;
};

static int decoder_list_help(struct mp_log *log, const m_option_t *opt,
                             struct bstr name);

const struct m_sub_options dec_wrapper_conf = {
    .opts = (const struct m_option[]){
        {"correct-pts", OPT_BOOL(correct_pts)},
        {"container-fps-override", OPT_DOUBLE(fps_override), M_RANGE(0, DBL_MAX)},
        {"ad", OPT_STRING(audio_decoders),
            .flags = UPDATE_AD,
            .help = decoder_list_help},
        {"audio-decoder", OPT_CHOICE(audio_decoder_mode,
            {"auto", 0}, {"native", 1}, {"ffmpeg", 2}),
            .flags = UPDATE_AD},
        {"audio-output-mode", OPT_CHOICE(audio_output_mode,
            {"auto", 0}, {"passthrough", 1}, {"pcm", 2}),
            .flags = UPDATE_AD},
        {"vd", OPT_STRING(video_decoders),
            .flags = UPDATE_VD,
            .help = decoder_list_help},
        {"audio-spdif", OPT_STRING(audio_spdif),
            .flags = UPDATE_AD,
            .help = decoder_list_help},
        {"video-rotate", OPT_CHOICE(video_rotate, {"no", -1}),
            .flags = UPDATE_IMGPAR, M_RANGE(0, 359)},
        {"video-aspect-override", OPT_ASPECT(movie_aspect),
            .flags = UPDATE_IMGPAR, M_RANGE(-2, 10)},
        {"video-aspect-method", OPT_CHOICE(aspect_method,
            {"bitstream", 1}, {"container", 2}, {"ignore", 3}),
            .flags = UPDATE_IMGPAR},
        {"vd-queue", OPT_SUBSTRUCT(vdec_queue_opts, vdec_queue_conf)},
        {"ad-queue", OPT_SUBSTRUCT(adec_queue_opts, adec_queue_conf)},
        {"video-reversal-buffer", OPT_BYTE_SIZE(video_reverse_size),
            M_RANGE(0, M_MAX_MEM_BYTES)},
        {"audio-reversal-buffer", OPT_BYTE_SIZE(audio_reverse_size),
            M_RANGE(0, M_MAX_MEM_BYTES)},
        {0}
    },
    .size = sizeof(struct dec_wrapper_opts),
    .defaults = &(const struct dec_wrapper_opts){
        .correct_pts = true,
        .movie_aspect = -2.,
        .aspect_method = 2,
        .video_reverse_size = 1 * 1024 * 1024 * 1024,
        .audio_reverse_size = 64 * 1024 * 1024,
#if !HAVE_TIZEN_ESPLUS && !HAVE_WEBOS_STARFISH && !HAVE_AUDIOUNIT
        .audio_spdif = "auto",
#endif
    },
};

struct priv {
    struct mp_log *log;
    struct sh_stream *header;

    // --- The following fields are to be accessed by dec_dispatch (or if that
    //     field is NULL, by the mp_decoder_wrapper user thread).
    //     Use thread_lock() for access outside of the decoder thread.

    bool request_terminate_dec_thread;
    struct mp_filter *dec_root_filter; // thread root filter; no thread => NULL
    struct mp_filter *decf; // wrapper filter which drives the decoder
    struct m_config_cache *opt_cache;
    struct dec_wrapper_opts *opts;
    struct dec_queue_opts *queue_opts;
    struct mp_stream_info stream_info;

    struct mp_codec_params *codec;
    struct mp_decoder *decoder;
    bool video_plane;
    bool native_audio;
    char **failed_decoders;
    int num_failed_decoders;

    // Demuxer output.
    struct mp_pin *demux;

    // Last PTS from decoder (set with each vd_driver->decode() call)
    double codec_pts;
    int num_codec_pts_problems;

    // Last packet DTS from decoder (passed through from source packets)
    double codec_dts;
    int num_codec_dts_problems;

    // PTS or DTS of packet first read
    double first_packet_pdts;

    // There was at least one packet with nonsense timestamps.
    // Intentionally not reset on seeks; its whole purpose is to enable faster
    // future seeks.
    int has_broken_packet_pts; // <0: uninitialized, 0: no problems, 1: broken

    int has_broken_decoded_pts;

    int packets_without_output; // number packets sent without frame received

    // Final PTS of previously decoded frame
    double pts;

    struct mp_image_params dec_format, last_format, fixed_format;

    double fps;

    double start_pts;
    double start, end;
    struct demux_packet *new_segment;
    struct mp_frame packet;
    bool packet_fed, eof_fed, preroll_discard;

    size_t reverse_queue_byte_size;
    struct mp_frame *reverse_queue;
    int num_reverse_queue;
    bool reverse_queue_complete;

    struct mp_frame decoded_coverart;
    int coverart_returned; // 0: no, 1: coverart frame itself, 2: EOF returned

    int play_dir;

    // --- The following fields can be accessed only from the mp_decoder_wrapper
    //     user thread.
    struct mp_decoder_wrapper public;

    // --- Specific access depending on threading stuff.
    struct mp_async_queue *queue; // decoded frame output queue
    struct mp_dispatch_queue *dec_dispatch; // non-NULL if decoding thread used
    bool eof_output;    // an EOF went out: the stream is done for this decoder
    bool dec_thread_lock; // debugging (esp. for no-thread case)
    mp_thread dec_thread;
    bool dec_thread_valid;
    mp_mutex cache_lock;

    // --- Protected by cache_lock.
    char *cur_hwdec;
    bool try_spdif;
    bool attached_picture;
    bool pts_reset;
    int attempt_framedrops; // try dropping this many frames
    // Catch-up skipping (MPV_CATCHUP_SKIP=1, Fluxa): while the output queue
    // (vd-queue) has run dry, skip decoding pictures nothing refers to.
    bool catchup_skip;
    int catchup_out;          // pictures output since the last reset
    int catchup_skipped;      // packets skipped in the current run
    int64_t refill_next;     // see calm_refill()
    int refill_num;
    int64_t refill_from;
    bool refill_rested;
    int64_t refill_bytes;   // of the first few packets after the keyframe
    int64_t refill_size;    // of a packet lately
    atomic_int jump_lead;
    bool core_left;                 // the decoder's threads keep off the first core
    _Atomic int64_t playing_since; // 0: not yet since the jump
    struct {                // of the first 1.4 s from then on, for the log
        int64_t from, at;
        double self, tv;
        char ready[120], cores[120], all[120];
    } refill_log;
    int64_t framedrop_logged; // last log of mpv's own decoder framedrop
    int dropped_frames; // total frames _probably_ dropped
    int extra_hw_frames; // extra surfaces retained outside the decoder

    // --- Decoder group.
    //     The group of decoders this wrapper manages. Decodes dependent streams
    //     which then can be passed further for processing. Currently, the
    //     supported configuration is multiple video decoders into single output
    //     pin that which has output merged by specified mp_lavfi graph.
    //     When is_group is true, the wrapper acts as a manager of the group.
    bool is_group;
    struct mp_decoder_wrapper **children;
    int num_children;
};

static int decoder_list_help(struct mp_log *log, const m_option_t *opt,
                             struct bstr name)
{
    if (strcmp(opt->name, "ad") == 0) {
        struct mp_decoder_list *list = audio_decoder_list();
        mp_print_decoders(log, MSGL_INFO, "Audio decoders:", list);
        talloc_free(list);
        return M_OPT_EXIT;
    }
    if (strcmp(opt->name, "vd") == 0) {
        struct mp_decoder_list *list = video_decoder_list();
        mp_print_decoders(log, MSGL_INFO, "Video decoders:", list);
        talloc_free(list);
        return M_OPT_EXIT;
    }
    if (strcmp(opt->name, "audio-spdif") == 0) {
        mp_info(log, "Choices: ac3,dts-hd,dts,dsd (and possibly more)\n");
        return M_OPT_EXIT;
    }
    return 1;
}

// Update cached values for main thread which require access to the decoder
// thread state. Must run on/locked with decoder thread.
static int update_cached_values(struct priv *p)
{
    int res = CONTROL_UNKNOWN;
    mp_mutex_lock(&p->cache_lock);

    p->cur_hwdec = NULL;
    if (p->decoder && p->decoder->control)
        res = p->decoder->control(p->decoder->f, VDCTRL_GET_HWDEC, &p->cur_hwdec);

    mp_mutex_unlock(&p->cache_lock);
    return res;
}

// Lock the decoder thread. This may synchronously wait until the decoder thread
// is done with its current work item (such as waiting for a frame), and thus
// may block for a while. (I.e. avoid during normal playback.)
// If no decoder thread is running, this is a no-op, except for some debug stuff.
static void thread_lock(struct priv *p)
{
    if (p->dec_dispatch)
        mp_dispatch_lock(p->dec_dispatch);

    mp_assert(!p->dec_thread_lock);
    p->dec_thread_lock = true;
}

// Undo thread_lock().
static void thread_unlock(struct priv *p)
{
    mp_assert(p->dec_thread_lock);
    p->dec_thread_lock = false;

    if (p->dec_dispatch)
        mp_dispatch_unlock(p->dec_dispatch);
}

// This resets only the decoder. Unlike a full reset(), this doesn't imply a
// seek reset. This distinction exists only when using timeline stuff (EDL and
// ordered chapters). timeline stuff needs to reset the decoder state, but keep
// some of the user-relevant state.
static void reset_decoder(struct priv *p)
{
    p->first_packet_pdts = MP_NOPTS_VALUE;
    p->start_pts = MP_NOPTS_VALUE;
    p->codec_pts = MP_NOPTS_VALUE;
    p->codec_dts = MP_NOPTS_VALUE;
    p->num_codec_pts_problems = 0;
    p->num_codec_dts_problems = 0;
    p->has_broken_decoded_pts = 0;
    p->packets_without_output = 0;
    mp_frame_unref(&p->packet);
    p->packet_fed = false;
    p->eof_fed = false;
    p->preroll_discard = false;
    talloc_free(p->new_segment);
    p->new_segment = NULL;
    p->start = p->end = MP_NOPTS_VALUE;

    if (p->decoder)
        mp_filter_reset(p->decoder->f);
}

#if HAVE_TIZEN_ESPLUS
extern const struct m_sub_options ao_conf;

// Not for an instance that writes its sound to a file or drops it (the app reads
// subtitles and speech ahead that way): the TV's player would wait for that sound.
static bool sound_for_tv(struct mpv_global *global)
{
    struct ao_opts *opts = mp_get_config_group(NULL, global, &ao_conf);
    struct m_obj_settings *list = opts->audio_driver_list;
    bool r = !list || !list[0].name || !list[0].name[0] || !strcmp(list[0].name, "esplus");
    talloc_free(opts);
    return r;
}
#endif

static void decf_reset(struct mp_filter *f)
{
    struct priv *p = f->priv;
    mp_assert(p->decf == f);

    p->pts = MP_NOPTS_VALUE;
    p->last_format = p->fixed_format = (struct mp_image_params){0};

    mp_mutex_lock(&p->cache_lock);
    p->pts_reset = false;
    p->attempt_framedrops = 0;
    p->catchup_skip = false;
    p->catchup_out = 0;
    p->catchup_skipped = 0;
    p->dropped_frames = 0;
    mp_mutex_unlock(&p->cache_lock);

    p->refill_next = p->refill_num = 0;
    p->refill_rested = false;
    p->refill_bytes = p->refill_size = 0;
    atomic_store(&p->jump_lead, 0);
    atomic_store(&p->playing_since, 0);
    p->refill_log.from = 0;

    p->coverart_returned = 0;
    p->eof_output = false;

    for (int n = 0; n < p->num_reverse_queue; n++)
        mp_frame_unref(&p->reverse_queue[n]);
    p->num_reverse_queue = 0;
    p->reverse_queue_byte_size = 0;
    p->reverse_queue_complete = false;

    reset_decoder(p);
}

int mp_decoder_wrapper_control(struct mp_decoder_wrapper *d,
                               enum dec_ctrl cmd, void *arg)
{
    struct priv *p = d->f->priv;
    int res = CONTROL_UNKNOWN;
    if (p->is_group) {
        mp_assert(p->num_children);
        for (int i = 0; i < p->num_children; i++) {
            // Forward control to all children, but get the result from the last
            // one. Currently it is used only for same decoders, so we care only
            // about the control, and the result for GET can be whatever.
            res = mp_decoder_wrapper_control(p->children[i], cmd, arg);
            if (i == p->num_children - 1)
                return res;
        }
        return res;
    }
    thread_lock(p);
    if (cmd == VDCTRL_GET_HWDEC) {
        res = update_cached_values(p);
        mp_mutex_lock(&p->cache_lock);
        *(char **)arg = p->cur_hwdec;
        mp_mutex_unlock(&p->cache_lock);
    } else {
        if (p->decoder && p->decoder->control)
            res = p->decoder->control(p->decoder->f, cmd, arg);
        update_cached_values(p);
    }
    thread_unlock(p);
    return res;
}

static void decf_destroy(struct mp_filter *f)
{
    struct priv *p = f->priv;
    mp_assert(p->decf == f);

    if (p->decoder) {
        MP_DBG(f, "Uninit decoder.\n");
        talloc_free(p->decoder->f);
        p->decoder = NULL;
        p->codec->decoder = NULL;
        p->codec->decoder_desc = NULL;
    }

    decf_reset(f);
    mp_frame_unref(&p->decoded_coverart);
}

struct mp_decoder_list *video_decoder_list(void)
{
    struct mp_decoder_list *list = talloc_zero(NULL, struct mp_decoder_list);
    vd_lavc.add_decoders(list);
    return list;
}

struct mp_decoder_list *audio_decoder_list(void)
{
    struct mp_decoder_list *list = talloc_zero(NULL, struct mp_decoder_list);
#if HAVE_AVFOUNDATION
    ad_avfoundation.add_decoders(list);
#endif
#if HAVE_ANDROID
    ad_mediacodec.add_decoders(list);
#endif
    ad_lavc.add_decoders(list);
    return list;
}

static char *auto_spdif_codecs(struct priv *p)
{
    struct ao_caps caps;
    if (!ao_query_caps(p->decf->global, &caps))
        return NULL;
    char *list = talloc_strdup(NULL, "");
    if (caps.ac3)
        list = talloc_strdup_append(list, "ac3,");
    if (caps.eac3)
        list = talloc_strdup_append(list, "eac3,");
    if (caps.dts || caps.dtshd)
        list = talloc_strdup_append(list, caps.dtshd ? "dts-hd," : "dts,");
    if (caps.truehd)
        list = talloc_strdup_append(list, "truehd,");
    return list;
}

static void add_native_audio_decoders(struct mp_decoder_list *list)
{
#if HAVE_AVFOUNDATION
    ad_avfoundation.add_decoders(list);
#endif
#if HAVE_ANDROID
    ad_mediacodec.add_decoders(list);
#endif
}

static bool has_failed_before(struct priv *p, const char *decoder)
{
    for (int n = 0; n < p->num_failed_decoders; n++) {
        if (strcmp(p->failed_decoders[n], decoder) == 0)
            return true;
    }
    return false;
}

static bool reinit_decoder(struct priv *p)
{
    if (p->decoder)
        talloc_free(p->decoder->f);
    p->decoder = NULL;
    p->video_plane = false;
    p->native_audio = false;

    reset_decoder(p);
    p->has_broken_packet_pts = -10; // needs 10 packets to reach decision

    const struct mp_decoder_fns *driver = NULL;
    struct mp_decoder_list *list = NULL;
    char *user_list = NULL;
    char *fallback = NULL;

    if (p->codec->type == STREAM_VIDEO) {
        driver = &vd_lavc;
        user_list = p->opts->video_decoders;
        fallback = "h264";
    } else if (p->codec->type == STREAM_AUDIO) {
        driver = &ad_lavc;
        user_list = p->opts->audio_decoders;
        fallback = "aac";

        mp_mutex_lock(&p->cache_lock);
        bool try_spdif = p->try_spdif;
        mp_mutex_unlock(&p->cache_lock);

        if (try_spdif && p->codec->codec) {
            const char *pref = p->opts->audio_spdif;
            char *detected = NULL;
            if (pref && strcmp(pref, "auto") == 0)
                pref = detected = auto_spdif_codecs(p);
            if (p->opts->audio_output_mode == 1 && (!pref || !pref[0]))
                pref = "ac3,dts,dts-hd,eac3,truehd";
            struct mp_decoder_list *spdif =
                select_spdif_codec(p->codec, pref);
            talloc_free(detected);
            if (spdif->num_entries) {
                driver = &ad_spdif;
                list = spdif;
            } else {
                talloc_free(spdif);
                struct mp_decoder_list *dsd =
                    select_dsd_codec(p->codec->codec, p->opts->audio_spdif);
                if (dsd->num_entries) {
                    driver = &ad_dsd;
                    list = dsd;
                } else {
                    talloc_free(dsd);
                    if (p->opts->audio_output_mode == 1) {
                        MP_ERR(p, "Strict audio passthrough requested, but codec '%s' is not supported by the passthrough wrapper.\n",
                               p->codec->codec ? p->codec->codec : "<?>");
                        return false;
                    }
                }
            }
        }
    }

    if (!driver)
        return false;

#if HAVE_AVFOUNDATION
    if (p->codec->type == STREAM_VIDEO && !list) {
        p->decoder = vd_apple_native.create(p->decf, p->codec, "apple_native");
        if (p->decoder) {
            p->codec->decoder = talloc_strdup(p->codec, "apple_native");
            p->codec->decoder_desc = talloc_strdup(p->codec, "AVSampleBufferDisplayLayer");
            MP_VERBOSE(p, "Selected decoder: apple_native\n");
            update_cached_values(p);
            return true;
        }
    }
#endif

#if HAVE_TIZEN_ESPLUS
    if (p->codec->type == STREAM_VIDEO && !list) {
        p->decoder = vd_mfc.create(p->decf, p->codec, "mfc");
        if (p->decoder) {
            p->codec->decoder = talloc_strdup(p->codec, "mfc");
            p->codec->decoder_desc = talloc_strdup(p->codec, "Tizen MFC hardware decoder");
            MP_VERBOSE(p, "Selected decoder: mfc\n");
            update_cached_values(p);
            return true;
        }
        if (!p->decoder && !p->codec->esplus_failed)
            p->decoder = vd_esplus.create(p->decf, p->codec, "esplus");
        if (p->decoder) {
            p->codec->decoder = talloc_strdup(p->codec, "esplus");
            p->codec->decoder_desc = talloc_strdup(p->codec, "Tizen hardware video plane");
            p->video_plane = true;
            MP_VERBOSE(p, "Selected decoder: esplus\n");
            update_cached_values(p);
            return true;
        }
        if (esplus_refused())
            return false;
    }
#endif

#if HAVE_WEBOS_STARFISH
    if (p->codec->type == STREAM_VIDEO && !list) {
        p->decoder = vd_starfish.create(p->decf, p->codec, "starfish");
        if (p->decoder) {
            p->codec->decoder = talloc_strdup(p->codec, "starfish");
            p->codec->decoder_desc = talloc_strdup(p->codec, "webOS hardware video pipeline");
            p->video_plane = true;
            MP_VERBOSE(p, "Selected decoder: starfish\n");
            update_cached_values(p);
            return true;
        }
    }
    if (p->codec->type == STREAM_AUDIO && !list) {
        p->decoder = ad_starfish.create(p->decf, p->codec, "starfish");
        starfish_expect(STARFISH_AUDIO, !!p->decoder);
        if (!p->decoder)
            return false;
        p->codec->decoder = talloc_strdup(p->codec, "starfish");
        p->codec->decoder_desc = talloc_strdup(p->codec, "webOS audio passthrough");
        MP_VERBOSE(p, "Selected decoder: starfish\n");
        update_cached_values(p);
        return true;
    }
#endif

    if (!list) {
        struct mp_decoder_list *full = talloc_zero(NULL, struct mp_decoder_list);
        bool audio = p->codec->type == STREAM_AUDIO;
        int mode = p->opts->audio_decoder_mode;
        if (audio && mode == 1)
            add_native_audio_decoders(full);
        driver->add_decoders(full);
        if (audio && mode == 0)
            add_native_audio_decoders(full);
        const char *codec = p->codec->codec;
        if (codec && strcmp(codec, "null") == 0)
            codec = fallback;
        list = mp_select_decoders(p->log, full, codec, user_list);
        talloc_free(full);
    }

    mp_print_decoders(p->log, MSGL_V, "Codec list:", list);

    for (int n = 0; n < list->num_entries; n++) {
        struct mp_decoder_entry *sel = &list->entries[n];
        if (has_failed_before(p, sel->decoder))
            continue;
        MP_VERBOSE(p, "Opening decoder %s\n", sel->decoder);

        const struct mp_decoder_fns *decoder_driver = driver;
#if HAVE_AVFOUNDATION
        if (p->codec->type == STREAM_AUDIO &&
            strncmp(sel->decoder, "avfoundation_", 13) == 0)
            decoder_driver = &ad_avfoundation;
#endif
#if HAVE_ANDROID
        if (p->codec->type == STREAM_AUDIO &&
            strncmp(sel->decoder, "mediacodec_", 11) == 0)
            decoder_driver = &ad_mediacodec;
#endif
        p->decoder = decoder_driver->create(p->decf, p->codec, sel->decoder);
        if (p->decoder) {
            p->native_audio = decoder_driver != driver;
            if (p->native_audio)
                mp_filter_set_error_handler(p->decoder->f, p->decf);
            p->codec->decoder = talloc_strdup(p->codec, sel->decoder);
            p->codec->decoder_desc = talloc_strdup(p->codec, sel->desc && sel->desc[0] ? sel->desc : NULL);
            MP_VERBOSE(p, "Selected decoder: %s", sel->decoder);
            if (p->codec->decoder_desc)
                MP_VERBOSE(p, " - %s", p->codec->decoder_desc);
            MP_VERBOSE(p, "\n");
            break;
        }

        MP_WARN(p, "Decoder init failed for %s\n", sel->decoder);
    }

    if (!p->decoder) {
        MP_ERR(p, "Failed to initialize a decoder for codec '%s'.\n",
               p->codec->codec ? p->codec->codec : "<?>");
    }

    if (p->decoder && p->decoder->control) {
        mp_mutex_lock(&p->cache_lock);
        int extra_hw_frames = p->extra_hw_frames;
        mp_mutex_unlock(&p->cache_lock);
        if (extra_hw_frames > 0) {
            p->decoder->control(p->decoder->f, VDCTRL_SET_EXTRA_HW_FRAMES,
                                &extra_hw_frames);
        }
    }

    update_cached_values(p);

#if HAVE_TIZEN_ESPLUS
    if (p->codec->type == STREAM_AUDIO && sound_for_tv(p->decf->global))
        esplus_expect(ESPLUS_AUDIO, !!p->decoder);
#endif

    talloc_free(list);
    return !!p->decoder;
}

static bool decoder_wrapper_reinit(struct mp_decoder_wrapper *d)
{
    struct priv *p = d->f->priv;
    return reinit_decoder(p);
}

bool mp_decoder_wrapper_reinit(struct mp_decoder_wrapper *d)
{
    struct priv *p = d->f->priv;
    if (p->is_group) {
        for (int i = 0; i < p->num_children; i++) {
            if (!mp_decoder_wrapper_reinit(p->children[i]))
                return false;
        }
        return true;
    }
    thread_lock(p);
    bool res = reinit_decoder(p);
    thread_unlock(p);
    return res;
}

bool mp_decoder_wrapper_is_strict_passthrough(struct mp_decoder_wrapper *d)
{
    struct priv *p = d->f->priv;
    return p->opts->audio_output_mode == 1;
}

bool mp_audio_output_pcm_only(struct mpv_global *global)
{
    struct dec_wrapper_opts *opts = mp_get_config_group(NULL, global, &dec_wrapper_conf);
    bool r = opts->audio_output_mode == 2;
    talloc_free(opts);
    return r;
}

bool mp_audio_spdif_is_auto(struct mpv_global *global)
{
    struct dec_wrapper_opts *opts = mp_get_config_group(NULL, global, &dec_wrapper_conf);
    bool r = opts->audio_output_mode != 2 && opts->audio_spdif &&
             strcmp(opts->audio_spdif, "auto") == 0;
    talloc_free(opts);
    return r;
}

bool mp_decoder_wrapper_should_try_passthrough(struct mp_decoder_wrapper *d)
{
    struct priv *p = d->f->priv;
    return p->opts->audio_output_mode != 2;
}

void mp_decoder_wrapper_set_extra_hw_frames(struct mp_decoder_wrapper *d, int n)
{
    struct priv *p = d->f->priv;
    if (p->is_group) {
        for (int i = 0; i < p->num_children; i++)
            mp_decoder_wrapper_set_extra_hw_frames(p->children[i], n);
        return;
    }
    mp_mutex_lock(&p->cache_lock);
    p->extra_hw_frames = n;
    mp_mutex_unlock(&p->cache_lock);
}

void mp_decoder_wrapper_set_frame_drops(struct mp_decoder_wrapper *d, int num)
{
    struct priv *p = d->f->priv;
    mp_mutex_lock(&p->cache_lock);
    p->attempt_framedrops = num;
    mp_mutex_unlock(&p->cache_lock);
}

int mp_decoder_wrapper_get_frames_dropped(struct mp_decoder_wrapper *d)
{
    struct priv *p = d->f->priv;
    mp_mutex_lock(&p->cache_lock);
    int res = p->dropped_frames;
    mp_mutex_unlock(&p->cache_lock);
    return res;
}

// Decoded frames waiting in the output queue (vd-queue), or -1 without one.
int mp_decoder_wrapper_get_queued_frames(struct mp_decoder_wrapper *d)
{
    struct priv *p = d->f->priv;
    if (!p->queue)
        return -1;
    return mp_async_queue_get_frames(p->queue);
}

// Whether the output queue is full (vd-queue), so waiting gains nothing.
bool mp_decoder_wrapper_queue_full(struct mp_decoder_wrapper *d)
{
    struct priv *p = d->f->priv;
    return p->queue && mp_async_queue_is_full(p->queue);
}

void mp_decoder_wrapper_playing(struct mp_decoder_wrapper *d)
{
    struct priv *p = d->f->priv;
    int64_t none = 0;
    atomic_compare_exchange_strong(&p->playing_since, &none, mp_time_ns());
}

int mp_decoder_wrapper_get_jump_lead(struct mp_decoder_wrapper *d)
{
    struct priv *p = d->f->priv;
    return atomic_load(&p->jump_lead);
}

double mp_decoder_wrapper_get_container_fps(struct mp_decoder_wrapper *d)
{
    struct priv *p = d->f->priv;
    thread_lock(p);
    double res = p->fps;
    thread_unlock(p);
    return res;
}

void mp_decoder_wrapper_set_spdif_flag(struct mp_decoder_wrapper *d, bool spdif)
{
    struct priv *p = d->f->priv;
    mp_mutex_lock(&p->cache_lock);
    p->try_spdif = spdif;
    mp_mutex_unlock(&p->cache_lock);
}

void mp_decoder_wrapper_set_coverart_flag(struct mp_decoder_wrapper *d, bool c)
{
    struct priv *p = d->f->priv;
    mp_mutex_lock(&p->cache_lock);
    p->attached_picture = c;
    mp_mutex_unlock(&p->cache_lock);
}

bool mp_decoder_wrapper_is_video_plane(struct mp_decoder_wrapper *d)
{
    struct priv *p = d->f->priv;
    return p->video_plane;
}

bool mp_decoder_wrapper_get_pts_reset(struct mp_decoder_wrapper *d)
{
    struct priv *p = d->f->priv;
    mp_mutex_lock(&p->cache_lock);
    bool res = p->pts_reset;
    mp_mutex_unlock(&p->cache_lock);
    return res;
}

void mp_decoder_wrapper_set_play_dir(struct mp_decoder_wrapper *d, int dir)
{
    struct priv *p = d->f->priv;
    if (p->is_group) {
        for (int i = 0; i < p->num_children; i++)
            mp_decoder_wrapper_set_play_dir(p->children[i], dir);
        p->play_dir = dir;
        return;
    }
    thread_lock(p);
    p->play_dir = dir;
    thread_unlock(p);
}

static void fix_image_params(struct priv *p,
                             struct mp_image_params *params,
                             bool quiet)
{
    struct mp_image_params m = *params;
    struct mp_codec_params *c = p->codec;
    struct dec_wrapper_opts *opts = p->opts;

    if (!quiet)
        MP_VERBOSE(p, "Decoder format: %s\n", mp_image_params_to_str(params));
    p->dec_format = *params;

    if (!quiet && opts->movie_aspect == 0)
        MP_WARN(p, "Setting video-aspect-override to 0 is deprecated.\n"
                   "Use --video-aspect-override=no --video-aspect-mode=ignore instead.\n");
    if (!quiet && opts->movie_aspect == -1)
        MP_WARN(p, "Setting video-aspect-override to -1 is deprecated.\n"
                   "Use --video-aspect-override=no --video-aspect-mode=container instead.\n");

    // While mp_image_params normally always have to have d_w/d_h set, the
    // decoder signals unknown bitstream aspect ratio with both set to 0.
    bool use_container = true;
    if (opts->aspect_method == 1 && m.p_w > 0 && m.p_h > 0 &&
        opts->movie_aspect != -1) {
        if (!quiet)
            MP_VERBOSE(p, "Using bitstream aspect ratio.\n");
        use_container = false;
    }

    if (opts->aspect_method == 3 && opts->movie_aspect != -1) {
        if (!quiet)
            MP_VERBOSE(p, "Ignoring aspect ratio.\n");
        use_container = false;
        m.p_w = m.p_h = 1;
    }

    if (use_container && c->dar_w > 0 && c->dar_h > 0) {
        if (!quiet)
            MP_VERBOSE(p, "Using container display aspect ratio.\n");
        mp_image_params_set_dsize(&m, c->dar_w, c->dar_h);
    } else if (use_container && c->par_w > 0 && c->par_h) {
        if (!quiet)
            MP_VERBOSE(p, "Using container aspect ratio.\n");
        m.p_w = c->par_w;
        m.p_h = c->par_h;
    }

    if (opts->movie_aspect >= 0) {
        if (!quiet)
            MP_VERBOSE(p, "Forcing user-set aspect ratio.\n");
        if (opts->movie_aspect == 0) {
            m.p_w = m.p_h = 1;
        } else {
            AVRational a = av_d2q(opts->movie_aspect, INT_MAX);
            mp_image_params_set_dsize(&m, a.num, a.den);
        }
    }

    // Assume square pixels if no aspect ratio is set at all.
    if (m.p_w <= 0 || m.p_h <= 0)
        m.p_w = m.p_h = 1;

    if (!m.stereo3d)
        m.stereo3d = p->codec->stereo_mode;

    if (!mp_rect_equals(&p->codec->crop, &(struct mp_rect){0})) {
        struct mp_rect crop = p->codec->crop;
        // Offset to respect existing decoder crop.
        crop.x0 += m.crop.x0;
        crop.x1 += m.crop.x0;
        crop.y0 += m.crop.y0;
        crop.y1 += m.crop.y0;
        // Crop has to be inside existing image bounds.
        if (mp_image_crop_valid(&(struct mp_image_params) {
            .w = mp_rect_w(m.crop), .h = mp_rect_h(m.crop), .crop = crop }))
        {
            m.crop = crop;
        } else {
            MP_WARN(p, "Invalid container crop %dx%d+%d+%d for %dx%d image\n",
            mp_rect_w(crop), mp_rect_h(crop), crop.x0, crop.y0,
            mp_rect_w(m.crop), mp_rect_h(m.crop));
        }
    }

    if (opts->video_rotate < 0) {
        m.rotate = 0;
    } else {
        // ffmpeg commit 535a835e51 says that frame rotate takes priority
        if (!m.rotate)
            m.rotate = p->codec->rotate;
        m.rotate = (m.rotate + opts->video_rotate) % 360;
    }

    pl_color_space_merge(&m.color, &c->color);
    pl_color_repr_merge(&m.repr, &c->repr);

    if (m.chroma_location == PL_CHROMA_UNKNOWN)
        m.chroma_location = c->chroma_location;

    // Guess missing colorspace fields from metadata. This guarantees all
    // fields are at least set to legal values afterwards.
    mp_image_params_guess_csp(&m);

    p->last_format = *params;
    p->fixed_format = m;
}

void mp_decoder_wrapper_reset_params(struct mp_decoder_wrapper *d)
{
    struct priv *p = d->f->priv;
    p->last_format = (struct mp_image_params){0};
}

void mp_decoder_wrapper_get_video_dec_params(struct mp_decoder_wrapper *d,
                                             struct mp_image_params *m)
{
    struct priv *p = d->f->priv;
    *m = p->dec_format;
}

// This code exists only because multimedia is so god damn crazy. In a sane
// world, the video decoder would always output a video frame with a valid PTS;
// this deals with cases where it doesn't.
static void crazy_video_pts_stuff(struct priv *p, struct mp_image *mpi)
{
    // Note: the PTS is reordered, but the DTS is not. Both must be monotonic.

    if (mpi->pts != MP_NOPTS_VALUE) {
        if (mpi->pts < p->codec_pts)
            p->num_codec_pts_problems++;
        p->codec_pts = mpi->pts;
    }

    if (mpi->dts != MP_NOPTS_VALUE) {
        if (mpi->dts <= p->codec_dts)
            p->num_codec_dts_problems++;
        p->codec_dts = mpi->dts;
    }

    if (p->has_broken_packet_pts < 0)
        p->has_broken_packet_pts++;
    if (p->num_codec_pts_problems)
        p->has_broken_packet_pts = 1;

    // If PTS is unset, or non-monotonic, fall back to DTS.
    if ((p->num_codec_pts_problems > p->num_codec_dts_problems ||
        mpi->pts == MP_NOPTS_VALUE) && mpi->dts != MP_NOPTS_VALUE)
        mpi->pts = mpi->dts;

    // Compensate for incorrectly using mpeg-style DTS for avi timestamps.
    if (p->decoder && p->decoder->control && p->codec->avi_dts &&
        mpi->pts != MP_NOPTS_VALUE && p->fps > 0)
    {
        int delay = -1;
        p->decoder->control(p->decoder->f, VDCTRL_GET_BFRAMES, &delay);
        mpi->pts -= MPMAX(delay, 0) / p->fps;
    }
}

// Return true if the current frame is outside segment range.
static bool process_decoded_frame(struct priv *p, struct mp_frame *frame)
{
    if (frame->type == MP_FRAME_EOF) {
        // if we were just draining current segment, don't propagate EOF
        if (p->new_segment)
            mp_frame_unref(frame);
        return true;
    }

    bool segment_ended = false;

    if (frame->type == MP_FRAME_VIDEO) {
        struct mp_image *mpi = frame->data;

        crazy_video_pts_stuff(p, mpi);

        struct demux_packet *ccpkt = new_demux_packet_from_buf(p->public.f->packet_pool,
                                                               mpi->a53_cc);
        if (ccpkt) {
            av_buffer_unref(&mpi->a53_cc);
            ccpkt->pts = mpi->pts;
            ccpkt->dts = mpi->dts;
            demuxer_feed_caption(p->header, ccpkt);
        }

        // Stop hr-seek logic.
        if (mpi->pts == MP_NOPTS_VALUE || mpi->pts >= p->start_pts)
            p->start_pts = MP_NOPTS_VALUE;

        if (mpi->pts != MP_NOPTS_VALUE) {
            segment_ended = p->end != MP_NOPTS_VALUE && mpi->pts >= p->end;
            if ((p->start != MP_NOPTS_VALUE && mpi->pts < p->start) ||
                segment_ended)
            {
                mp_frame_unref(frame);
                goto done;
            }
        }
    } else if (frame->type == MP_FRAME_AUDIO) {
        struct mp_aframe *aframe = frame->data;

        mp_aframe_clip_timestamps(aframe, p->start, p->end);
        double pts = mp_aframe_get_pts(aframe);
        if (pts != MP_NOPTS_VALUE && p->start != MP_NOPTS_VALUE)
            segment_ended = pts >= p->end;

        if (mp_aframe_get_size(aframe) == 0) {
            mp_frame_unref(frame);
            goto done;
        }
    } else {
        MP_ERR(p, "unknown frame type from decoder\n");
    }

done:
    return segment_ended;
}

static void correct_video_pts(struct priv *p, struct mp_image *mpi)
{
    mpi->pts *= p->play_dir;

    if (!p->opts->correct_pts || mpi->pts == MP_NOPTS_VALUE) {
        double fps = p->fps > 0 ? p->fps : 25;

        if (p->opts->correct_pts) {
            if (p->has_broken_decoded_pts <= 1) {
                MP_WARN(p, "No video PTS! Making something up. Using "
                        "%f FPS.\n", fps);
                if (p->has_broken_decoded_pts == 1)
                    MP_WARN(p, "Ignoring further missing PTS warnings.\n");
                p->has_broken_decoded_pts++;
            }
        }

        double frame_time = 1.0f / fps;
        double base = p->first_packet_pdts;
        mpi->pts = p->pts;
        if (mpi->pts == MP_NOPTS_VALUE) {
            mpi->pts = base == MP_NOPTS_VALUE ? 0 : base;
        } else {
            mpi->pts += frame_time;
        }
    }

    p->pts = mpi->pts;
}

static void correct_audio_pts(struct priv *p, struct mp_aframe *aframe)
{
    double dir = p->play_dir;

    double frame_pts = mp_aframe_get_pts(aframe);
    double frame_len = mp_aframe_duration(aframe);

    if (frame_pts != MP_NOPTS_VALUE) {
        if (dir < 0)
            frame_pts = -(frame_pts + frame_len);

        if (p->pts != MP_NOPTS_VALUE)
            MP_STATS(p, "value %f audio-pts-err", p->pts - frame_pts);

        double diff = fabs(p->pts - frame_pts);

        // Attempt to detect jumps in PTS. Even for the lowest sample rates and
        // with worst container rounded timestamp, this should be a margin more
        // than enough.
        if (p->pts != MP_NOPTS_VALUE && diff > 0.1) {
            MP_WARN(p, "Invalid audio PTS: %f -> %f\n", p->pts, frame_pts);
            if (diff >= 5) {
                mp_mutex_lock(&p->cache_lock);
                p->pts_reset = true;
                mp_mutex_unlock(&p->cache_lock);
            }
        }

        // The timestamps of the file are rounded, and can be off by more
        // than that for a few packets. The pts continues by the samples and
        // moves to the timestamp by their distance per second, which follows
        // timestamps that run faster or slower than the samples. Further
        // apart than the rounding tolerance they are a jump in the file.
        if (p->pts == MP_NOPTS_VALUE || diff >= MP_PTS_ROUNDING_TOLERANCE)
            p->pts = frame_pts;
        else
            p->pts += (frame_pts - p->pts) * frame_len;
    }

    if (p->pts == MP_NOPTS_VALUE && p->header->missing_timestamps)
        p->pts = 0;

    mp_aframe_set_pts(aframe, p->pts);

    if (p->pts != MP_NOPTS_VALUE)
        p->pts += frame_len;
}

static void process_output_frame(struct priv *p, struct mp_frame frame)
{
    if (frame.type == MP_FRAME_VIDEO)
        p->catchup_out++;
    if (frame.type == MP_FRAME_VIDEO) {
        struct mp_image *mpi = frame.data;

        correct_video_pts(p, mpi);

        if (!mp_image_params_equal(&p->last_format, &mpi->params)) {
            fix_image_params(p, &mpi->params,
                mp_image_params_static_equal(&p->last_format, &mpi->params));
        }

        mpi->params = p->fixed_format;
        mpi->nominal_fps = p->fps;
    } else if (frame.type == MP_FRAME_AUDIO) {
        struct mp_aframe *aframe = frame.data;

        if (p->play_dir < 0 && !mp_aframe_reverse(aframe))
            MP_ERR(p, "Couldn't reverse audio frame.\n");

        correct_audio_pts(p, aframe);
    }
}

void mp_decoder_wrapper_set_start_pts(struct mp_decoder_wrapper *d, double pts)
{
    struct priv *p = d->f->priv;
    if (p->is_group) {
        for (int i = 0; i < p->num_children; i++)
            mp_decoder_wrapper_set_start_pts(p->children[i], pts);
        return;
    }
    p->start_pts = pts;
}

static bool is_new_segment(struct priv *p, struct mp_frame frame)
{
    if (frame.type != MP_FRAME_PACKET)
        return false;
    struct demux_packet *pkt = frame.data;
    return (pkt->segmented && (pkt->start != p->start || pkt->end != p->end ||
                               pkt->codec != p->codec)) ||
           (p->play_dir < 0 && pkt->back_restart && p->packet_fed);
}

#if HAVE_TIZEN_ESPLUS
// FFmpeg names its threads itself, a moment after they start, so not when the codec is
// opened. An ordinary thread cannot get a higher priority back.
static MP_UNUSED void lower_decoder(struct priv *p)
{
    int num = 0, least = 20;
    DIR *dir = opendir("/proc/self/task");
    for (struct dirent *d; dir && (d = readdir(dir));) {
        char path[64], name[32] = "";
        int tid = atoi(d->d_name);
        snprintf(path, sizeof(path), "/proc/self/task/%d/comm", tid);
        FILE *f = tid ? fopen(path, "r") : NULL;
        if (!f)
            continue;
        bool ours = fgets(name, sizeof(name), f) && !strncmp(name, "av:", 3);
        fclose(f);
        if (!ours)
            continue;
        setpriority(PRIO_PROCESS, tid, 10);
        least = MPMIN(least, getpriority(PRIO_PROCESS, tid));
        num++;
    }
    if (dir)
        closedir(dir);
    MP_INFO(p, "decoder threads: %d at nice %d or lower priority\n", num, num ? least : 0);
}

// Three decoder threads and one for the subtitles took all four cores, and the GPU's driver
// got none: pictures that were drawn in time were done 100 to 350 ms late. On average the
// two need less than three cores. The subtitles' see to it themselves (sd_ass.c).
// For how many pictures after a jump the subtitles' threads keep off that core as well.
static int core_free_for(void)
{
    return atomic_load(&esplus_fix) & ESPLUS_FIX_EASE ? 168 : 84;
}

static void leave_a_core(struct priv *p, bool on)
{
    int num = 0, bad = 0;
    p->core_left = on;
    // The subtitles' threads only for a moment after a jump. Later they may use it: they let the
    // GPU's driver go first, and next to the decoder on three cores they were too many.
    atomic_store(&esplus_core_free, on && p->refill_num < core_free_for());
    DIR *dir = opendir("/proc/self/task");
    for (struct dirent *d; dir && (d = readdir(dir));) {
        char path[64], name[32] = "";
        int tid = atoi(d->d_name);
        snprintf(path, sizeof(path), "/proc/self/task/%d/comm", tid);
        FILE *f = tid ? fopen(path, "r") : NULL;
        if (!f)
            continue;
        bool ours = fgets(name, sizeof(name), f) &&
                    !strncmp(name, "av:", 3);
        fclose(f);
        if (!ours)
            continue;
        num++;
        bad += !esplus_leave_core(tid, on);
    }
    if (dir)
        closedir(dir);
    if (p->refill_num != 12)
        MP_INFO(p, "%d threads %s the first core%s\n", num, on ? "leave" : "may use",
                bad ? ", NOT ALLOWED" : "");
}

// After a jump the queue is empty, and a decoder on the CPU filled it at full speed.
// That is when the first pictures are drawn, and the GPU took up to 130 ms longer for
// them. So once playback is there, hardly faster than it plays, until the queue
// holds a second or so. Not when it runs empty: then every picture counts.
static void update_queue_config(struct priv *p);

// Every 0.1 s after enough pictures were ready: how many are, and how many cores this
// app and the whole TV used since. The GPU's work waits when all are taken.
static void log_memory(struct priv *p, const char *when)
{
    static const char *const names[] = {"MemFree:", "MemAvailable:", "CmaFree:", "allocstall",
        "pgscan_direct", "pgscan_kswapd", "pgsteal_direct", "compact_stall", "pswpout", "pswpin"};
    static long long was[10];
    char out[400] = "", line[160];
    for (int f = 0; f < 2; f++) {
        FILE *file = fopen(f ? "/proc/vmstat" : "/proc/meminfo", "r");
        long long is[10] = {0};
        while (file && fgets(line, sizeof(line), file)) {
            char *value = strchr(line, ' ');
            for (int i = f ? 3 : 0; value && i < (f ? 10 : 3); i++) {
                if (!strncmp(line, names[i], strlen(names[i])))
                    is[i] += atoll(value);
            }
        }
        if (file)
            fclose(file);
        for (int i = f ? 3 : 0; i < (f ? 10 : 3); i++) {
            size_t n = strlen(out);
            snprintf(out + n, sizeof(out) - n, " %s %lld", names[i], f ? is[i] - was[i] : is[i] / 1024);
            was[i] = is[i];
        }
    }
    MP_INFO(p, "memory %s (MB, then counts since the last):%s\n", when, out);
}

static void log_refill(struct priv *p, int64_t now, int queued)
{
    if (!p->refill_log.from ||
        (p->refill_log.self && now - p->refill_log.at < MP_TIME_MS_TO_NS(100)))
        return;
    struct rusage u = {0};
    getrusage(RUSAGE_SELF, &u);
    double self = u.ru_utime.tv_sec + u.ru_stime.tv_sec +
                  (u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e6, tv = 0;
    FILE *f = fopen("/proc/stat", "r");
    long long t[8] = {0};
    if (f && fscanf(f, "cpu %lld %lld %lld %lld %lld %lld %lld %lld", &t[0], &t[1], &t[2],
                    &t[3], &t[4], &t[5], &t[6], &t[7]) == 8)
        tv = (t[0] + t[1] + t[2] + t[5] + t[6] + t[7]) / (double)sysconf(_SC_CLK_TCK);
    if (f)
        fclose(f);
    double step = MPMAX(now - p->refill_log.at, 1) / 1e9;
    size_t a = strlen(p->refill_log.ready), b = strlen(p->refill_log.cores), c = strlen(p->refill_log.all);
    if (p->refill_log.self) {
        snprintf(p->refill_log.ready + a, sizeof(p->refill_log.ready) - a, " %.2f:%d",
                 (now - p->refill_log.from) / 1e9, queued);
        snprintf(p->refill_log.cores + b, sizeof(p->refill_log.cores) - b, " %.1f",
                 (self - p->refill_log.self) / step);
        snprintf(p->refill_log.all + c, sizeof(p->refill_log.all) - c, " %.1f",
                 (tv - p->refill_log.tv) / step);
    }
    p->refill_log.self = self;
    p->refill_log.tv = tv;
    p->refill_log.at = now;
    if (now - p->refill_log.from > MP_TIME_MS_TO_NS(1400)) {
        MP_INFO(p, "refill after a jump, rest %d ms: pictures ready%s | cores, Fluxa%s | cores, "
                "TV%s\n", atomic_load(&esplus_rest), p->refill_log.ready, p->refill_log.cores,
                p->refill_log.all);
        p->refill_log.from = 0;
    }
}

static void calm_refill(struct priv *p, size_t bytes)
{
    double fps = p->fps > 0 ? p->fps : 24;
    if (!p->queue || p->header->type != STREAM_VIDEO || p->start_pts != MP_NOPTS_VALUE ||
        !esplus_sound_only())
        return;
    int fix = atomic_load(&esplus_fix);
    // All the slowing down below was made while the TV ran every thread of the app as a
    // real-time one: the decoder then really kept the GPU's driver from its cores. As an
    // ordinary thread it does not, and what it gets done early covers the heavy parts.
    if (fix & ESPLUS_FIX_FREE_RUN) {
        if (p->core_left)
            leave_a_core(p, false);
        if (p->refill_num > 60)
            return;
        int64_t at = mp_time_ns();
        if (!p->refill_num) {
            update_queue_config(p); // the option may have changed
            p->refill_log.from = p->refill_log.at = at;
            p->refill_log.self = p->refill_log.tv = 0;
            p->refill_log.ready[0] = p->refill_log.cores[0] = p->refill_log.all[0] = 0;
        }
        p->refill_num++;
        if (p->refill_num <= 5)
            p->refill_bytes += bytes;
        if (p->refill_num == 5 && (fix & ESPLUS_FIX_HEAVY) && p->refill_bytes > 5 * ESPLUS_HEAVY_BYTES)
            atomic_store(&p->jump_lead, ESPLUS_HEAVY_LEAD);
        log_refill(p, at, mp_async_queue_get_frames(p->queue));
        return;
    }
    // Large and small ones take turns: go by the last few, not by each. They can also begin
    // later (small ones after the jump, then 600 to 900 kB each 2 s after the start), so this
    // looks at all of them, not only at those after a jump.
    p->refill_size += ((int64_t)bytes - p->refill_size) / 6;
    bool large = (fix & ESPLUS_FIX_HEAVY) && p->refill_size > ESPLUS_HEAVY_BYTES;
    if (p->refill_num > 10 * fps && !large) {
        if (p->core_left)
            leave_a_core(p, false);
        return;
    }
    if (!p->refill_num)
        p->refill_from = mp_time_ns();
    int64_t since_jump = mp_time_ns() - p->refill_from;
    if ((fix & ESPLUS_FIX_NICE) && since_jump > MP_TIME_MS_TO_NS(2900) && since_jump < MP_TIME_MS_TO_NS(3450)) {
        int before = mp_async_queue_get_frames(p->queue), ready = before;
        while (ready > 7 && mp_time_ns() - p->refill_from < MP_TIME_MS_TO_NS(3450)) {
            mp_sleep_ns(MP_TIME_MS_TO_NS(5));
            ready = mp_async_queue_get_frames(p->queue);
        }
        MP_INFO(p, "rested while the controls go: %.0f ms, pictures ready %d, then %d\n",
                (mp_time_ns() - p->refill_from - since_jump) / 1e6, before, ready);
    }
    // the threads get their names a moment after they start
    // Only until the queue is filled again: over a long heavy part the decoder was late
    // on three cores.
    if ((fix & ESPLUS_FIX_CORE) && (p->refill_num == 1 || p->refill_num == 12))
        leave_a_core(p, true);
    // Then for as long as the pictures are large, in long heavy parts too: two hitches a minute
    // came from there. Not when it falls behind.
    if (p->refill_num >= 84 && (fix & ESPLUS_FIX_CORE)) {
        int ready = mp_async_queue_get_frames(p->queue);
        bool keep = fix & ESPLUS_FIX_KEEP_CORE, free = p->core_left;
        // With the decoder on the three others the subtitles' threads mostly got that core, for
        // 10 ms a frame. They wait for a place on the others while enough pictures are ready.
        if (p->refill_num >= core_free_for()) {
            bool aside = atomic_load(&esplus_core_free) ? ready > 10 : ready > 14;
            atomic_store(&esplus_core_free, (fix & ESPLUS_FIX_SUBS_ASIDE) && free && large && aside);
        }
        if (free && (!keep || ready < 8 || !large))
            leave_a_core(p, false);
        else if (!free && keep && ready > 14 && p->refill_size > 2 * ESPLUS_HEAVY_BYTES)
            leave_a_core(p, true);
    }
    if ((fix & ESPLUS_FIX_WATCH) && (p->refill_num == 1 || p->refill_num == 30 || p->refill_num == 84))
        log_memory(p, p->refill_num == 1 ? "at the jump" : p->refill_num == 30 ? "30 pictures later" : "84 pictures later");
    if (!p->refill_num)
        update_queue_config(p); // the option may have changed
    int64_t now = mp_time_ns();
    // Twenty and more large pictures in a row (210 kB each, 40 Mbit/s) took every core at the
    // speed they play, however even the pace. So start with more of them ready and decode
    // slower than it plays while they last.
    if (p->refill_num > 0 && p->refill_num <= 5)
        p->refill_bytes += bytes;
    if (p->refill_num == 5 && (fix & ESPLUS_FIX_HEAVY) && p->refill_bytes > 5 * ESPLUS_HEAVY_BYTES) {
        atomic_store(&p->jump_lead, ESPLUS_HEAVY_LEAD);
        MP_INFO(p, "large pictures after the jump, %d kB each: %d of them before the start\n",
                (int)(p->refill_bytes / 5 >> 10), ESPLUS_HEAVY_LEAD);
    }
    int lead = MPMAX(ESPLUS_JUMP_LEAD, atomic_load(&p->jump_lead));
    p->refill_num++;
    int queued = mp_async_queue_get_frames(p->queue);
    // At full speed for the first few, then twice as fast as it plays, up to what playback
    // starts with. From then on hardly faster than it plays until the queue is full:
    // whenever the decoder takes every core, the GPU's own work waits, 100 ms at a time.
    // It used to rest for 0.2 s there, so that the first pictures got through. By then
    // half of them were used up, and it filled up again at twice the speed: the holds
    // only came 0.2 s later. At an even speed there is no peak at all.
    int calm = fix & ESPLUS_FIX_PACE ? 4 : ESPLUS_JUMP_LEAD;
    int rest = atomic_load(&esplus_rest);
    if (queued < calm || p->refill_next < now - MP_TIME_MS_TO_NS(200))
        p->refill_next = now;
    if (queued >= lead && !p->refill_rested) {
        p->refill_rested = true;
        p->refill_next = now + MP_TIME_MS_TO_NS(rest);
        p->refill_log.from = p->refill_log.at = now;
        p->refill_log.self = p->refill_log.tv = 0;
        p->refill_log.ready[0] = p->refill_log.cores[0] = p->refill_log.all[0] = 0;
    }
    log_refill(p, now, queued);
    // Large pictures: nothing more until playback runs, and a moment longer. The first
    // pictures then have the cores to themselves; 130 to 250 kB each kept all of them busy
    // at any pace, and 4 to 6 of the first ten pictures were shown too late.
    if ((fix & ESPLUS_FIX_REST) && lead > ESPLUS_JUMP_LEAD && p->refill_rested &&
        queued > lead / 2)
    {
        int64_t since = atomic_load(&p->playing_since);
        int64_t until = since ? since + MP_TIME_MS_TO_NS(ESPLUS_HEAVY_REST) : INT64_MAX;
        for (int n = 0; n < 60 && mp_time_ns() < until; n++) {
            mp_sleep_ns(MP_TIME_MS_TO_NS(5));
            if (!since && (since = atomic_load(&p->playing_since)))
                until = since + MP_TIME_MS_TO_NS(ESPLUS_HEAVY_REST);
        }
        now = mp_time_ns();
        p->refill_next = MPMAX(p->refill_next, now);
    }
    if (p->refill_next > now && queued >= calm)
        mp_sleep_ns(MPMIN(p->refill_next - now, MP_TIME_MS_TO_NS(MPMAX(rest, 200))));
    bool hurry = queued < lead && (rest || !p->refill_rested);
    // Slower than it plays only for a moment after a jump. A long heavy part used up what was
    // ready that way, and fell behind at its hardest place: the easier seconds before it are
    // there to get ahead.
    bool gently = p->refill_num < lead + 1.5 * fps && queued > 7 &&
        (large || (lead > ESPLUS_JUMP_LEAD && p->refill_size > ESPLUS_HEAVY_BYTES / 2));
    double speed = hurry ? 2.0 : gently ? 0.6 : 1.1;
    // That left 8 of 22 pictures, and then the pace doubled among the largest ones: the GPU was
    // late there, also because Fluxa draws its window once more 3.6 s after a jump. So the fewer are ready, the faster.
    if ((fix & ESPLUS_FIX_EASE) && !hurry && large && lead > ESPLUS_JUMP_LEAD && p->refill_num < 10 * fps)
        speed = queued >= 20 ? 0.6 : queued >= 17 ? 0.8 : queued >= 13 ? 0.95 : 1.1;
    double pace = 1.0 / (speed * fps);
    // Five pictures of 600 to 900 kB in a row are half a second of work. At the speed they play
    // they took every core, and the GPU's work waited for up to 90 ms. A core unpacks about
    // 6 MB a second here: spaced like this they take two, and what is ready covers the rest.
    if ((fix & ESPLUS_FIX_SPREAD) && !hurry && queued > 7)
        pace = MPMAX(pace, bytes / 12e6);
    // With many ready there is time for one after another.
    if ((fix & ESPLUS_FIX_EASE) && !hurry && queued > 13 && bytes > 400 << 10)
        pace = MPMAX(pace, bytes / 6.5e6);
    p->refill_next += (int64_t)(pace * 1e9);
}
#endif

static void feed_packet(struct priv *p)
{
    if (!p->decoder || !mp_pin_in_needs_data(p->decoder->f->pins[0]))
        return;

    if (p->decoded_coverart.type)
        return;

    // Don't read after EOF was output. If the stream continues, the player
    // creates a new decoder.
    if (p->eof_output)
        return;

    if (!p->packet.type && !p->new_segment) {
        p->packet = mp_pin_out_read(p->demux);
        if (!p->packet.type)
            return;
        if (p->packet.type != MP_FRAME_EOF && p->packet.type != MP_FRAME_PACKET) {
            MP_ERR(p, "invalid frame type from demuxer\n");
            mp_frame_unref(&p->packet);
            mp_filter_internal_mark_failed(p->decf);
            return;
        }
    }

    if (!p->packet.type)
        return;

    // Flush current data if the packet is a new segment.
    if (is_new_segment(p, p->packet)) {
        mp_assert(!p->new_segment);
        p->new_segment = p->packet.data;
        p->packet = MP_EOF_FRAME;
    }

    mp_assert(p->packet.type == MP_FRAME_PACKET || p->packet.type == MP_FRAME_EOF);
    struct demux_packet *packet =
        p->packet.type == MP_FRAME_PACKET ? p->packet.data : NULL;

    // For video framedropping, including parts of the hr-seek logic.
    if (p->decoder->control) {
        double start_pts = p->start_pts;
        if (p->start != MP_NOPTS_VALUE && (start_pts == MP_NOPTS_VALUE ||
                                           p->start > start_pts))
            start_pts = p->start;

        int framedrop_type = 0;

        mp_mutex_lock(&p->cache_lock);
        int attempt = p->attempt_framedrops;
        mp_mutex_unlock(&p->cache_lock);
        if (attempt) {
            framedrop_type = 1;
            int64_t now = mp_time_ns();
            if (now - p->framedrop_logged > MP_TIME_S_TO_NS(5)) {
                MP_INFO(p, "decoder framedrop requested: %d behind\n", attempt);
                p->framedrop_logged = now;
            }
        }

        const char *catchup_env = getenv("MPV_CATCHUP_SKIP");
        bool catchup = catchup_env && strcmp(catchup_env, "1") == 0 &&
                       p->header && p->header->type == STREAM_VIDEO;
        if (catchup && p->queue && packet && framedrop_type == 0) {
            int queued = mp_async_queue_get_frames(p->queue);
            if (p->catchup_skip && queued >= 6) {
                MP_INFO(p, "catch-up over after %d pictures (non-reference ones skipped), %d queued\n",
                        p->catchup_skipped, queued);
                p->catchup_skip = false;
            } else if (!p->catchup_skip && queued < 2 && p->catchup_out >= 24) {
                p->catchup_skip = true;
                p->catchup_skipped = 0;
            }
            if (p->catchup_skip) {
                framedrop_type = 1;
                p->catchup_skipped++;
            }
        }

        if (start_pts != MP_NOPTS_VALUE && packet && p->play_dir > 0 &&
            packet->pts < start_pts - .005 && !p->has_broken_packet_pts)
            framedrop_type = 2;

        p->decoder->control(p->decoder->f, VDCTRL_SET_FRAMEDROP, &framedrop_type);
    }

    if (!p->dec_dispatch && p->public.recorder_sink)
        mp_recorder_feed_packet(p->public.recorder_sink, packet);

#if HAVE_TIZEN_ESPLUS
    if (packet)
        calm_refill(p, packet->len);
#endif

    double pkt_pts = packet ? packet->pts : MP_NOPTS_VALUE;
    double pkt_dts = packet ? packet->dts : MP_NOPTS_VALUE;

    if (pkt_pts == MP_NOPTS_VALUE)
        p->has_broken_packet_pts = 1;

    if (packet && packet->dts == MP_NOPTS_VALUE && !p->codec->avi_dts)
        packet->dts = packet->pts;

    double pkt_pdts = pkt_pts == MP_NOPTS_VALUE ? pkt_dts : pkt_pts;
    if (p->first_packet_pdts == MP_NOPTS_VALUE)
        p->first_packet_pdts = pkt_pdts;

    if (packet && packet->back_preroll) {
        p->preroll_discard = true;
        packet->pts = packet->dts = MP_NOPTS_VALUE;
    }

    mp_pin_in_write(p->decoder->f->pins[0], p->packet);
    p->packet_fed = true;
    p->eof_fed = !packet;
    p->packet = MP_NO_FRAME;

    p->packets_without_output += 1;
}

static void enqueue_backward_frame(struct priv *p, struct mp_frame frame)
{
    bool eof = frame.type == MP_FRAME_EOF;

    if (!eof) {
        struct dec_wrapper_opts *opts = p->opts;

        uint64_t queue_size = 0;
        switch (p->header->type) {
        case STREAM_VIDEO: queue_size = opts->video_reverse_size; break;
        case STREAM_AUDIO: queue_size = opts->audio_reverse_size; break;
        }

        if (p->reverse_queue_byte_size >= queue_size) {
            MP_ERR(p, "Reversal queue overflow, discarding frame.\n");
            mp_frame_unref(&frame);
            return;
        }

        p->reverse_queue_byte_size += mp_frame_approx_size(frame);
    }

    // Note: EOF (really BOF) is propagated, but not reversed.
    MP_TARRAY_INSERT_AT(p, p->reverse_queue, p->num_reverse_queue,
                        eof ? 0 : p->num_reverse_queue, frame);

    p->reverse_queue_complete = eof;
}

static void read_frame(struct priv *p)
{
    struct mp_pin *pin = p->decf->ppins[0];
    struct mp_frame frame = {0};

    if (!p->decoder) {
        if (mp_pin_in_needs_data(pin))
            mp_pin_in_write(pin, MP_EOF_FRAME);
        return;
    }
    if (!mp_pin_in_needs_data(pin))
        return;

    if (p->decoded_coverart.type) {
        if (p->coverart_returned == 0) {
            frame = mp_frame_ref(p->decoded_coverart);
            p->coverart_returned = 1;
            goto output_frame;
        } else if (p->coverart_returned == 1) {
            frame = MP_EOF_FRAME;
            p->coverart_returned = 2;
            goto output_frame;
        }
        return;
    }

    if (p->reverse_queue_complete && p->num_reverse_queue) {
        frame = p->reverse_queue[p->num_reverse_queue - 1];
        p->num_reverse_queue -= 1;
        goto output_frame;
    }
    p->reverse_queue_complete = false;

    frame = mp_pin_out_read(p->decoder->f->pins[1]);
    if (!frame.type)
        return;

    mp_mutex_lock(&p->cache_lock);
    if (p->attached_picture && frame.type == MP_FRAME_VIDEO)
        p->decoded_coverart = frame;
    if (p->attempt_framedrops) {
        int dropped = MPMAX(0, p->packets_without_output - 1);
        p->attempt_framedrops = MPMAX(0, p->attempt_framedrops - dropped);
        p->dropped_frames += dropped;
    }
    mp_mutex_unlock(&p->cache_lock);

    if (p->decoded_coverart.type) {
        mp_filter_internal_mark_progress(p->decf);
        return;
    }

    p->packets_without_output = 0;

    if (p->preroll_discard && frame.type != MP_FRAME_EOF) {
        double ts = mp_frame_get_pts(frame);
        if (ts == MP_NOPTS_VALUE) {
            mp_frame_unref(&frame);
            mp_filter_internal_mark_progress(p->decf);
            return;
        }
        p->preroll_discard = false;
    }

    bool segment_ended = process_decoded_frame(p, &frame);

    if (p->play_dir < 0 && frame.type) {
        enqueue_backward_frame(p, frame);
        frame = MP_NO_FRAME;
    }

    // If there's a new segment, start it as soon as we're drained/finished.
    if (segment_ended && p->new_segment) {
        struct demux_packet *new_segment = p->new_segment;
        p->new_segment = NULL;

        reset_decoder(p);

        if (new_segment->segmented) {
            if (p->codec != new_segment->codec) {
                p->codec = new_segment->codec;
                if (!decoder_wrapper_reinit(&p->public))
                    mp_filter_internal_mark_failed(p->decf);
            }

            p->start = new_segment->start;
            p->end = new_segment->end;
        }

        p->reverse_queue_byte_size = 0;
        p->reverse_queue_complete = p->num_reverse_queue > 0;

        p->packet = MAKE_FRAME(MP_FRAME_PACKET, new_segment);
        mp_filter_internal_mark_progress(p->decf);
    }

    if (!frame.type) {
        mp_filter_internal_mark_progress(p->decf); // make it retry
        return;
    }

output_frame:
    process_output_frame(p, frame);
    p->eof_output = frame.type == MP_FRAME_EOF;
    mp_pin_in_write(pin, frame);
}

static void update_queue_config(struct priv *p)
{
    if (!p->queue)
        return;

    struct mp_async_queue_config cfg = {
        .max_bytes = p->queue_opts->max_bytes,
        .sample_unit = AQUEUE_UNIT_SAMPLES,
        .max_samples = p->queue_opts->max_samples,
        .max_duration = p->queue_opts->max_duration,
    };
#if HAVE_TIZEN_ESPLUS
    // Pictures of a decoder on the CPU: 1080p with 10 bits has 6 MB each, and those that
    // the GPU reads in place cannot be swapped out. 170 MB are a second and more of it, on
    // the TV this was made on; a TV with less memory keeps less, but never fewer than
    // playback starts with. (The TV's own decoder keeps its pictures itself.)
    if (p->header->type == STREAM_VIDEO && p->codec &&
        (atomic_load(&esplus_fix) & ESPLUS_FIX_QUEUE))
    {
        int64_t least = (ESPLUS_JUMP_LEAD + 2) * (int64_t)p->codec->disp_w * p->codec->disp_h * 7 / 2;
        int64_t most = MPMAX(least, (int64_t)esplus_memory_for(170 << 20));
        cfg.max_bytes = MPMIN(cfg.max_bytes, most);
    }
#endif
    mp_async_queue_set_config(p->queue, cfg);
}

static void replace_failed_decoder(struct priv *p)
{
    MP_WARN(p, "Decoder %s failed, trying the next one.\n", p->codec->decoder);
    MP_TARRAY_APPEND(p, p->failed_decoders, p->num_failed_decoders,
                     talloc_strdup(p, p->codec->decoder));

    struct demux_packet *segment = p->new_segment;
    struct mp_frame packet = p->eof_fed ? MP_EOF_FRAME : p->packet;
    p->new_segment = NULL;
    p->packet = MP_NO_FRAME;

    reinit_decoder(p);

    p->new_segment = segment;
    p->packet = packet;
}

static void decf_process(struct mp_filter *f)
{
    struct priv *p = f->priv;
    mp_assert(p->decf == f);

    if (m_config_cache_update(p->opt_cache))
        update_queue_config(p);

    if (p->native_audio && mp_filter_has_failed(p->decoder->f))
        replace_failed_decoder(p);

    feed_packet(p);
    read_frame(p);
}

static MP_THREAD_VOID dec_thread(void *ptr)
{
    struct priv *p = ptr;

    char *t_name = "dec/?";
    switch (p->header->type) {
    case STREAM_VIDEO: t_name = "dec/video"; break;
    case STREAM_AUDIO: t_name = "dec/audio"; break;
    }
    mp_thread_set_name(t_name);

    while (!p->request_terminate_dec_thread) {
        mp_filter_graph_run(p->dec_root_filter);
        update_cached_values(p);
        mp_dispatch_queue_process(p->dec_dispatch, INFINITY);
    }

    MP_THREAD_RETURN();
}

static void public_f_reset(struct mp_filter *f)
{
    struct priv *p = f->priv;
    mp_assert(p->public.f == f);

    if (p->queue) {
        mp_async_queue_reset(p->queue);
        thread_lock(p);
        mp_filter_reset(p->dec_root_filter);
        mp_dispatch_interrupt(p->dec_dispatch);
        thread_unlock(p);
        mp_async_queue_resume(p->queue);
    }
}

static void public_f_destroy(struct mp_filter *f)
{
    struct priv *p = f->priv;
    mp_assert(p->public.f == f);

    if (p->dec_thread_valid) {
        mp_assert(p->dec_dispatch);
        thread_lock(p);
        p->request_terminate_dec_thread = 1;
        mp_dispatch_interrupt(p->dec_dispatch);
        thread_unlock(p);
        mp_thread_join(p->dec_thread);
        p->dec_thread_valid = false;
    }

    mp_filter_free_children(f);

#if HAVE_TIZEN_ESPLUS
    if (p->codec && p->codec->type == STREAM_AUDIO && !p->is_group &&
        sound_for_tv(f->global))
        esplus_expect(ESPLUS_AUDIO, false);
#endif
#if HAVE_WEBOS_STARFISH
    if (p->codec && p->codec->type == STREAM_AUDIO && !p->is_group)
        starfish_expect(STARFISH_AUDIO, false);
#endif

    talloc_free(p->dec_root_filter);
    talloc_free(p->queue);
    mp_mutex_destroy(&p->cache_lock);
}

static const struct mp_filter_info decf_filter = {
    .name = "decode",
    .process = decf_process,
    .reset = decf_reset,
    .destroy = decf_destroy,
};

static const struct mp_filter_info decode_wrapper_filter = {
    .name = "decode_wrapper",
    .priv_size = sizeof(struct priv),
    .reset = public_f_reset,
    .destroy = public_f_destroy,
};

static void wakeup_dec_thread(void *ptr)
{
    struct priv *p = ptr;

    mp_dispatch_interrupt(p->dec_dispatch);
}

static void onlock_dec_thread(void *ptr)
{
    struct priv *p = ptr;

    mp_filter_graph_interrupt(p->dec_root_filter);
}

// Build the multi-decoder + libavfilter merge subgraph for a stream group
// track.
static bool init_group_decoder(struct priv *p, struct mp_filter *public_f)
{
    struct sh_stream_group *g = p->header->group;

    p->is_group = true;
    p->fps = p->header->codec->fps;

    // Currently only lavfi merge is supported, this can be extended if needed.
    if (g->num_members < 1 || !g->lavfi_graph) {
        MP_ERR(p, "Stream group is missing members or filter graph.\n");
        return false;
    }

    mp_require(!public_f->stream_info);
    struct mp_stream_info *parent_info = mp_filter_find_stream_info(public_f);
    struct mp_stream_info *group_info = talloc_zero(p, struct mp_stream_info);
    if (parent_info)
        *group_info = *parent_info;
    group_info->force_swdec = true;
    public_f->stream_info = group_info;

    enum mp_frame_type ftype;
    switch (p->header->type) {
    case STREAM_VIDEO: ftype = MP_FRAME_VIDEO; break;
    case STREAM_AUDIO: ftype = MP_FRAME_AUDIO; break;
    default:
        MP_ERR(p, "Stream group has unsupported media type.\n");
        return false;
    }

    struct mp_lavfi *lavfi = mp_lavfi_create_graph(public_f, ftype, false,
                                                   NULL, NULL, g->lavfi_graph);
    if (!lavfi) {
        MP_ERR(p, "Failed to create stream group filter graph: %s\n",
               g->lavfi_graph);
        return false;
    }

    for (int i = 0; i < g->num_members; i++) {
        struct sh_stream *m = g->members[i];
        if (!m) {
            MP_ERR(p, "Stream group member %d is NULL\n", i);
            return false;
        }
        if (m->type != p->header->type) {
            MP_ERR(p, "Stream group member %d has mismatching media type.\n", i);
            return false;
        }

        struct mp_decoder_wrapper *child = mp_decoder_wrapper_create(public_f, m);
        if (!child)
            return false;
        MP_TARRAY_APPEND(p, p->children, p->num_children, child);

        char *pad = mp_tprintf(16, "%d", i);
        struct mp_pin *in_pin = mp_filter_get_named_pin(lavfi->f, pad);
        if (!in_pin) {
            MP_ERR(p, "Stream group filter graph is missing input '%s'\n", pad);
            return false;
        }
        mp_pin_connect(in_pin, child->f->pins[0]);
    }

    struct mp_pin *out_pin = mp_filter_get_named_pin(lavfi->f, "out");
    if (!out_pin) {
        MP_ERR(p, "Stream group filter graph is missing output 'out'\n");
        return false;
    }
    mp_pin_connect(public_f->ppins[0], out_pin);

    return true;
}

struct mp_decoder_wrapper *mp_decoder_wrapper_create(struct mp_filter *parent,
                                                     struct sh_stream *src)
{
    struct mp_filter *public_f = mp_filter_create(parent, &decode_wrapper_filter);
    if (!public_f)
        return NULL;

    struct priv *p = public_f->priv;
    p->public.f = public_f;

    mp_mutex_init(&p->cache_lock);
    p->opt_cache = m_config_cache_alloc(p, public_f->global, &dec_wrapper_conf);
    p->opts = p->opt_cache->opts;
    p->header = src;
    p->codec = p->header->codec;
    p->play_dir = 1;
    mp_filter_add_pin(public_f, MP_PIN_OUT, "out");

    if (src->group && src->group->lavfi_graph) {
        const char *tag = src->type == STREAM_AUDIO ? "!ad" : "!vd";
        p->log = mp_log_new(p, parent->global->log, tag);
        public_f->log = p->log;
        if (!init_group_decoder(p, public_f))
            goto error;
        public_f_reset(public_f);
        return &p->public;
    }

    if (p->header->type == STREAM_VIDEO) {
        p->log = mp_log_new(p, parent->global->log, "!vd");

        p->fps = src->codec->fps;

        MP_VERBOSE(p, "Container reported FPS: %f\n", p->fps);

        if (p->opts->fps_override) {
            p->fps = p->opts->fps_override;
            MP_INFO(p, "Container FPS forced to %5.3f.\n", p->fps);
            MP_INFO(p, "Use --no-correct-pts to force FPS based timing.\n");
        }

        p->queue_opts = p->opts->vdec_queue_opts;
    } else if (p->header->type == STREAM_AUDIO) {
        p->log = mp_log_new(p, parent->global->log, "!ad");
        p->queue_opts = p->opts->adec_queue_opts;
    } else {
        goto error;
    }

    if (p->queue_opts && p->queue_opts->use_queue) {
        p->queue = mp_async_queue_create();
        p->dec_dispatch = mp_dispatch_create(p);
        p->dec_root_filter = mp_filter_create_root(public_f->global);
        mp_filter_graph_set_wakeup_cb(p->dec_root_filter, wakeup_dec_thread, p);
        mp_dispatch_set_onlock_fn(p->dec_dispatch, onlock_dec_thread, p);

        struct mp_stream_info *sinfo = mp_filter_find_stream_info(parent);
        if (sinfo) {
            p->dec_root_filter->stream_info = &p->stream_info;
            p->stream_info = (struct mp_stream_info){
                .dr_vo = sinfo->dr_vo,
                .hwdec_devs = sinfo->hwdec_devs,
            };
        }

        update_queue_config(p);
    }

    p->decf = mp_filter_create(p->dec_root_filter ? p->dec_root_filter : public_f,
                               &decf_filter);
    if (!p->decf)
        goto error;
    p->decf->priv = p;
    p->decf->log = public_f->log = p->log;
    mp_filter_add_pin(p->decf, MP_PIN_OUT, "out");

    struct mp_filter *demux = mp_demux_in_create(p->decf, p->header);
    if (!demux)
        goto error;
    p->demux = demux->pins[0];

    decf_reset(p->decf);

    struct mp_pin *out_pin;
    if (p->queue) {
        struct mp_filter *f_in =
            mp_async_queue_create_filter(public_f, MP_PIN_OUT, p->queue);
        struct mp_filter *f_out =
            mp_async_queue_create_filter(p->decf, MP_PIN_IN, p->queue);
        mp_pin_connect(f_out->pins[0], p->decf->pins[0]);
        out_pin = f_in->pins[0];

        p->dec_thread_valid = true;
        if (mp_thread_create(&p->dec_thread, dec_thread, p)) {
            p->dec_thread_valid = false;
            goto error;
        }
    } else {
        out_pin = p->decf->pins[0];
    }

    mp_pin_connect(public_f->ppins[0], out_pin);

    public_f_reset(public_f);

    return &p->public;
error:
    talloc_free(public_f);
    return NULL;
}

void lavc_process(struct mp_filter *f, struct lavc_state *state,
                  int (*send)(struct mp_filter *f, struct demux_packet *pkt),
                  int (*receive)(struct mp_filter *f, struct mp_frame *res))
{
    if (!mp_pin_in_needs_data(f->ppins[1]))
        return;

    struct mp_frame frame = {0};
    int ret_recv = receive(f, &frame);
    if (frame.type) {
        state->eof_returned = false;
        mp_pin_in_write(f->ppins[1], frame);
    } else if (ret_recv == AVERROR_EOF) {
        if (!state->eof_returned)
            mp_pin_in_write(f->ppins[1], MP_EOF_FRAME);
        state->eof_returned = true;
        state->packets_sent = false;
    } else if (ret_recv == AVERROR(EAGAIN)) {
        // Need to feed a packet.
        frame = mp_pin_out_read(f->ppins[0]);
        struct demux_packet *pkt = NULL;
        if (frame.type == MP_FRAME_PACKET) {
            pkt = frame.data;
        } else if (frame.type != MP_FRAME_EOF) {
            if (frame.type) {
                MP_ERR(f, "unexpected frame type\n");
                mp_frame_unref(&frame);
                mp_filter_internal_mark_failed(f);
            }
            return;
        } else if (!state->packets_sent) {
            // EOF only; just return it, without requiring send/receive to
            // pass it through properly.
            mp_pin_in_write(f->ppins[1], MP_EOF_FRAME);
            return;
        }
        int ret_send = send(f, pkt);
        if (ret_send == AVERROR(EAGAIN)) {
            // Should never happen, but can happen with broken decoders.
            MP_WARN(f, "could not consume packet\n");
            mp_pin_out_unread(f->ppins[0], frame);
            mp_filter_wakeup(f);
            return;
        }
        state->packets_sent = true;
        demux_packet_pool_push(f->packet_pool, pkt);
        mp_filter_internal_mark_progress(f);
    } else {
        // Decoding error, or hwdec fallback recovery. Just try again.
        mp_filter_internal_mark_progress(f);
    }
}
