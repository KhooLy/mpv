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

#include <stddef.h>
#include <stdbool.h>
#include <inttypes.h>
#include <math.h>
#include <assert.h>

#include "mpv_talloc.h"

#include "common/msg.h"
#include "options/options.h"
#include "options/m_config.h"
#include "options/m_option.h"
#include "common/common.h"
#include "common/encode.h"
#include "options/m_property.h"
#include "osdep/threads.h"
#include "osdep/timer.h"

#include "audio/out/ao.h"
#include "audio/format.h"
#include "demux/demux.h"
#include "stream/stream.h"
#include "sub/dec_sub.h"
#include "sub/osd.h"
#include "common/global.h"
#include "video/dovi_stats.h"
#include "video/hwdec.h"
#include "filters/f_decoder_wrapper.h"
#include "filters/f_enhancement_pair.h"
#include "video/out/vo.h"
#if HAVE_TIZEN_ESPLUS
#include "video/out/tizen_esplus.h"
#endif
#include "video/out/tizen_steps.h"

#include "core.h"
#include "command.h"
#include "screenshot.h"

enum {
    // update_video() - code also uses: <0 error, 0 eof, >0 progress
    VD_ERROR = -1,
    VD_EOF = 0,         // end of file - no new output
    VD_PROGRESS = 1,    // progress, but no output; repeat call with no waiting
    VD_NEW_FRAME = 2,   // the call produced a new frame
    VD_WAIT = 3,        // no EOF, but no output; wait until wakeup
};

static const char av_desync_help_text[] =
"\n"
"Audio/Video desynchronisation detected! Possible reasons include too slow\n"
"hardware, temporary CPU spikes, broken drivers, and broken files. Audio\n"
"position will not match to the video (see A-V status field).\n"
"Consider trying `--profile=fast` and/or `--hwdec=auto` as they may help.\n"
"\n";

static bool recreate_video_filters(struct MPContext *mpctx)
{
    struct MPOpts *opts = mpctx->opts;
    struct vo_chain *vo_c = mpctx->vo_chain;
    mp_assert(vo_c);

    return mp_output_chain_update_filters(vo_c->filter, opts->vf_settings);
}

int reinit_video_filters(struct MPContext *mpctx)
{
    struct vo_chain *vo_c = mpctx->vo_chain;

    if (!vo_c)
        return 0;

    if (!recreate_video_filters(mpctx))
        return -1;

    mp_force_video_refresh(mpctx);

    mp_notify(mpctx, MPV_EVENT_VIDEO_RECONFIG, NULL);

    return 0;
}

static void vo_chain_reset_state(struct vo_chain *vo_c)
{
    vo_seek_reset(vo_c->vo);
    vo_c->underrun = false;
    vo_c->underrun_signaled = false;
}

void reset_video_state(struct MPContext *mpctx)
{
    if (mpctx->vo_chain) {
        vo_chain_reset_state(mpctx->vo_chain);
        struct track *t = mpctx->vo_chain->track;
        if (t && t->dec)
            mp_decoder_wrapper_set_play_dir(t->dec, mpctx->play_dir);
    }

    for (int n = 0; n < mpctx->num_next_frames; n++)
        mp_image_unrefp(&mpctx->next_frames[n]);
    mpctx->num_next_frames = 0;
    mp_image_unrefp(&mpctx->saved_frame);

    mpctx->delay = 0;
    mpctx->time_frame = 0;
    mpctx->video_pts = MP_NOPTS_VALUE;
    mpctx->last_frame_duration = 0;
    mpctx->num_past_frames = 0;
    mpctx->total_avsync_change = 0;
    mpctx->last_av_difference = 0;
    mpctx->mistimed_frames_total = 0;
    mpctx->drop_message_shown = 0;
    mpctx->audio_drift_compensation = 0;
    mpctx->avd_filtered = 0;
    mpctx->display_sync_error = 0;
    mpctx->display_sync_active = 0;

    mpctx->video_status = mpctx->vo_chain ? STATUS_SYNCING : STATUS_EOF;
}

void uninit_video_out(struct MPContext *mpctx)
{
    uninit_video_chain(mpctx);
    if (mpctx->video_out) {
        vo_destroy(mpctx->video_out);
        mpctx->video_out = NULL;
        mp_notify(mpctx, MPV_EVENT_VIDEO_RECONFIG, NULL);
    }
}

static void vo_chain_uninit(struct vo_chain *vo_c)
{
    struct track *track = vo_c->track;
    if (track) {
        mp_assert(track->vo_c == vo_c);
        track->vo_c = NULL;
        if (vo_c->dec_src)
            mp_assert(track->dec->f->pins[0] == vo_c->dec_src);
        // This is NULL if a sh_stream_group's filter fails.
        if (track->dec) {
            talloc_free(track->dec->f);
            track->dec = NULL;
        }
    }

    if (vo_c->filter_src)
        mp_pin_disconnect(vo_c->filter_src);

    talloc_free(vo_c->filter->f);
    talloc_free(vo_c);
    // this does not free the VO
}

void uninit_video_chain(struct MPContext *mpctx)
{
    if (mpctx->vo_chain) {
        struct mp_dovi_stats *dovi = mpctx->global->dovi;
        struct mp_decoder_wrapper *dec = mpctx->vo_chain->track
            ? mpctx->vo_chain->track->dec : NULL;
        mp_mutex_lock(&dovi->lock);
        dovi->dropped_dec = dec ? mp_decoder_wrapper_get_frames_dropped(dec) : 0;
        dovi->dropped_vo = vo_get_drop_count(mpctx->video_out);
        mp_mutex_unlock(&dovi->lock);
        reset_video_state(mpctx);
        vo_chain_uninit(mpctx->vo_chain);
        mpctx->vo_chain = NULL;

        mpctx->video_status = STATUS_EOF;

        mp_notify(mpctx, MPV_EVENT_VIDEO_RECONFIG, NULL);
    }
}

int init_video_decoder(struct MPContext *mpctx, struct track *track)
{
    mp_assert(!track->dec);
    if (!track->stream)
        goto err_out;

    struct mp_filter *parent = mpctx->filter_root;

    // If possible, set this as parent so the decoder gets the hwdec and DR
    // interfaces.
    // Note: We rely on being able to get rid of all references to the VO by
    //       destroying the VO chain. Thus, decoders not linked to vo_chain
    //       must not use the hwdec context.
    if (track->vo_c)
        parent = track->vo_c->filter->f;

    track->dec = mp_decoder_wrapper_create(parent, track->stream);
    if (!track->dec)
        goto err_out;

    if (sh_stream_dependent_sibling(track->stream))
        mp_decoder_wrapper_set_extra_hw_frames(track->dec, MP_ENHANCEMENT_PAIR_QUEUE_MAX);

    if (!mp_decoder_wrapper_reinit(track->dec))
        goto err_out;

    return 1;

err_out:
    if (track->sink)
        mp_pin_disconnect(track->sink);
    track->sink = NULL;
    track->dec_failed = true;
    return 0;
}

void reinit_video_chain(struct MPContext *mpctx)
{
    struct track *track = mpctx->current_track[0][STREAM_VIDEO];
    if (!track || !track->stream) {
        error_on_track(mpctx, track);
        return;
    }
    reinit_video_chain_src(mpctx, track);
}

static void filter_update_subtitles(void *ctx, double pts)
{
    struct MPContext *mpctx = ctx;

    if (osd_get_render_subs_in_filter(mpctx->osd))
        update_subtitles(mpctx, pts);
}

// Create the track's decoder and connect it to the filter chain.
static bool vo_chain_init_decoder(struct MPContext *mpctx, struct vo_chain *vo_c)
{
    struct track *track = vo_c->track;
    if (!init_video_decoder(mpctx, track))
        return false;
    vo_c->dec_src = track->dec->f->pins[0];
    vo_c->filter->container_fps =
        mp_decoder_wrapper_get_container_fps(track->dec);
    if (vo_c->is_coverart)
        mp_decoder_wrapper_set_coverart_flag(track->dec, true);
    mp_pin_connect(vo_c->filter->f->pins[0], vo_c->dec_src);
    return true;
}

// Destroy the track's decoder, keeping the filter chain, the VO and the
// displayed frame. The chain stays at EOF until reinit_video_decoder().
void uninit_video_decoder(struct MPContext *mpctx)
{
    struct vo_chain *vo_c = mpctx->vo_chain;
    struct track *track = vo_c->track;
    mp_assert(track && track->dec);
    talloc_free(track->dec->f);
    track->dec = NULL;
    vo_c->dec_src = NULL;
}

// Create a new decoder for the track and restart the chain with it.
void reinit_video_decoder(struct MPContext *mpctx)
{
    struct vo_chain *vo_c = mpctx->vo_chain;
    mp_assert(vo_c->track && !vo_c->track->dec);
    // init_video_decoder() deselects the track and destroys the chain on failure.
    if (!vo_chain_init_decoder(mpctx, vo_c))
        return;
    // The filter chain still holds the old decoder's EOF.
    mp_filter_reset(vo_c->filter->f);
    reset_video_state(mpctx);
}

// (track=NULL creates a blank chain, used for lavfi-complex)
void reinit_video_chain_src(struct MPContext *mpctx, struct track *track)
{
    mp_assert(!mpctx->vo_chain);

    if (!mpctx->video_out) {
        struct vo_extra ex = {
            .input_ctx = mpctx->input,
            .osd = mpctx->osd,
            .encode_lavc_ctx = mpctx->encode_lavc_ctx,
            .wakeup_cb = mp_wakeup_core_cb,
            .wakeup_ctx = mpctx,
        };
        mpctx->video_out = init_best_video_out(mpctx->global, &ex);
        if (!mpctx->video_out) {
            MP_FATAL(mpctx, "Error opening/initializing "
                    "the selected video_out (--vo) device.\n");
            mpctx->error_playing = MPV_ERROR_VO_INIT_FAILED;
            goto err_out;
        }
        mpctx->mouse_cursor_visible = true;
    }

    update_window_title(mpctx, true);

    struct vo_chain *vo_c = talloc_zero(NULL, struct vo_chain);
    mpctx->vo_chain = vo_c;
    vo_c->log = mpctx->log;
    vo_c->vo = mpctx->video_out;
    vo_c->filter =
        mp_output_chain_create(mpctx->filter_root, MP_OUTPUT_CHAIN_VIDEO);
    mp_output_chain_set_vo(vo_c->filter, vo_c->vo);
    vo_c->filter->update_subtitles = filter_update_subtitles;
    vo_c->filter->update_subtitles_ctx = mpctx;

    if (track) {
        vo_c->track = track;
        track->vo_c = vo_c;
        vo_c->is_coverart = !!track->attached_picture;
        vo_c->is_sparse = track->stream->still_image || vo_c->is_coverart;
        if (!vo_chain_init_decoder(mpctx, vo_c)) {
#if HAVE_TIZEN_ESPLUS
            if (esplus_refused()) { // say so, instead of sound with a black screen
                mpctx->error_playing = MPV_ERROR_UNSUPPORTED;
                mpctx->stop_play = PT_ERROR;
            }
#endif
            goto err_out;
        }
    }

    update_vo_chain_el_pair(mpctx);

    if (!recreate_video_filters(mpctx))
        goto err_out;

    update_content_type(mpctx, track);
    update_screensaver_state(mpctx);

    vo_set_paused(vo_c->vo, get_internal_paused(mpctx));

    reset_video_state(mpctx);
    term_osd_clear_subs(mpctx);

    return;

err_out:
    uninit_video_chain(mpctx);
    error_on_track(mpctx, track);
    handle_force_window(mpctx, true);
}

// Try to refresh the video by doing a precise seek to the currently displayed
// frame. This can go wrong in all sorts of ways, so use sparingly.
void mp_force_video_refresh(struct MPContext *mpctx)
{
    struct MPOpts *opts = mpctx->opts;
    struct vo_chain *vo_c = mpctx->vo_chain;

    if (!vo_c)
        return;

    // If not paused, the next frame should come soon enough.
    if (opts->pause || mpctx->time_frame >= 0.5 ||
        (vo_c->track && vo_c->track->image) ||
        mpctx->video_status == STATUS_EOF)
    {
        issue_refresh_seek(mpctx, MPSEEK_VERY_EXACT);
    }
}

// What a file says about its picture rate can be rounded or wrong. A display that is set
// to it then keeps a picture too long again and again, so ask the pictures' times. The
// first ones are there before a picture is shown; a slow source is not waited for.
// Returns whether the video output may go on. Its setup can block the player until the
// host has drawn, and the host needs the rate before that: so it is told first.
bool update_film_rate(struct MPContext *mpctx)
{
    struct vo_chain *vo_c = mpctx->vo_chain;
    if (!vo_c || vo_c->film_rate || vo_c->is_coverart || !vo_c->track ||
        !vo_c->track->stream || !vo_c->track->dec)
        return true;

    int num;
    bool measured;
    double told = vo_c->track->stream->codec->fps;
    double rate = demux_stream_film_rate(vo_c->track->stream, &num, &measured);
    if (!num)
        return true;
    double now = mp_time_sec();
    if (!vo_c->film_rate_since)
        vo_c->film_rate_since = now;
    // 48 tell 23.976 from 24.
    if (num < 48 && now - vo_c->film_rate_since < 0.15) {
        mp_set_timeout(mpctx, 0.01);
        return false;
    }

    vo_c->film_rate = rate > 0 ? rate : -1;
    MP_INFO(mpctx, "Picture rate: %.3f, the file says %.3f (%s, %d pictures)\n", rate, told,
            measured ? "measured" : "not measured", num);
    if (rate > 0 && !mp_decoder_wrapper_is_fps_forced(vo_c->track->dec) && rate != told) {
        mp_decoder_wrapper_set_container_fps(vo_c->track->dec, rate);
        vo_c->filter->container_fps = rate;
        mp_notify_property(mpctx, "container-fps");
        mp_notify_property(mpctx, "display-mode-hint");
    }
    mp_notify_property(mpctx, "film-fps");
    mp_wakeup_core(mpctx);
    return false;
}

static void check_framedrop(struct MPContext *mpctx, struct vo_chain *vo_c)
{
    struct MPOpts *opts = mpctx->opts;
    // check for frame-drop:
    if (mpctx->video_status == STATUS_PLAYING && !mpctx->paused &&
        mpctx->audio_status == STATUS_PLAYING && !ao_untimed(mpctx->ao) &&
        vo_c->track && vo_c->track->dec && (opts->frame_dropping & 2))
    {
        float fps = vo_c->filter->container_fps;
        // it's a crappy heuristic; avoid getting upset by incorrect fps
        if (fps <= 20 || fps >= 500)
            return;
        double frame_time =  1.0 / fps;
        // try to drop as many frames as we appear to be behind
        mp_decoder_wrapper_set_frame_drops(vo_c->track->dec,
            MPCLAMP((mpctx->last_av_difference - 0.010) / frame_time, 0, 100));
    }
}

/* Modify video timing to match the audio timeline. There are two main
 * reasons this is needed. First, video and audio can start from different
 * positions at beginning of file or after a seek (MPlayer starts both
 * immediately even if they have different pts). Second, the file can have
 * audio timestamps that are inconsistent with the duration of the audio
 * packets, for example two consecutive timestamp values differing by
 * one second but only a packet with enough samples for half a second
 * of playback between them.
 */
static void adjust_sync(struct MPContext *mpctx, double v_pts, double frame_time)
{
    struct MPOpts *opts = mpctx->opts;

    if (mpctx->audio_status != STATUS_PLAYING)
        return;

    double a_pts = written_audio_pts(mpctx) + opts->audio_delay - mpctx->delay;
    double av_delay = a_pts - v_pts;

    double change = av_delay * 0.1;
    double factor = fabs(av_delay) < 0.3 ? 0.1 : 0.4;
    double max_change = opts->default_max_pts_correction >= 0 ?
                        opts->default_max_pts_correction : frame_time * factor;
    if (change < -max_change)
        change = -max_change;
    else if (change > max_change)
        change = max_change;
    mpctx->delay += change;
    mpctx->total_avsync_change += change;

    if (mpctx->display_sync_active)
        mpctx->total_avsync_change = 0;
}

// Make the frame at position 0 "known" to the playback logic. This must happen
// only once for each frame, so this function has to be called carefully.
// Generally, if position 0 gets a new frame, this must be called.
static void handle_new_frame(struct MPContext *mpctx)
{
    mp_assert(mpctx->num_next_frames >= 1);

    double frame_time = 0;
    double pts = mpctx->next_frames[0]->pts;
    bool is_sparse = mpctx->vo_chain && mpctx->vo_chain->is_sparse;

    mpctx->next_pts_unrounded = pts;
    if (mpctx->video_pts != MP_NOPTS_VALUE) {
        frame_time = pts - mpctx->video_pts;
        double tolerance = mpctx->demuxer->ts_resets_possible &&
                           !is_sparse ? 5 : 1e4;
        if (frame_time <= 0 || frame_time >= tolerance) {
            // Assume a discontinuity.
            MP_WARN(mpctx, "Invalid video timestamp: %f -> %f\n",
                    mpctx->video_pts, pts);
            frame_time = 0;
        } else {
            // The frame is paced by its un-rounded time. The pts itself stays
            // what the file says, seeks, frame steps and subtitles go by it.
            mp_pts_unround(mpctx->video_pts_unrounded, mpctx->past_frames[0].approx_duration,
                           &mpctx->next_pts_unrounded);
            frame_time = mpctx->next_pts_unrounded - mpctx->video_pts_unrounded;
        }
    }
    mpctx->time_frame += frame_time / mpctx->video_speed;
    if (mpctx->ao_chain)
        mpctx->delay -= frame_time;
    if (mpctx->video_status >= STATUS_PLAYING)
        adjust_sync(mpctx, mpctx->next_pts_unrounded, frame_time);
    MP_TRACE(mpctx, "frametime=%5.3f\n", frame_time);
}

// Remove the first frame in mpctx->next_frames
static void shift_frames(struct MPContext *mpctx)
{
    if (mpctx->num_next_frames < 1)
        return;
    talloc_free(mpctx->next_frames[0]);
    for (int n = 0; n < mpctx->num_next_frames - 1; n++)
        mpctx->next_frames[n] = mpctx->next_frames[n + 1];
    mpctx->num_next_frames -= 1;
}

static bool use_video_lookahead(struct MPContext *mpctx)
{
    return mpctx->video_out &&
           !(mpctx->video_out->driver->caps & VO_CAP_NORETAIN) &&
           !(mpctx->opts->untimed || (mpctx->video_out->driver->caps & VO_CAP_UNTIMED)) &&
           !mpctx->opts->video_latency_hacks;
}

static int get_req_frames(struct MPContext *mpctx, bool eof)
{
    // On EOF, drain all frames.
    if (eof)
        return 1;

    if (!use_video_lookahead(mpctx))
        return 1;

    if (mpctx->vo_chain && mpctx->vo_chain->is_sparse)
        return 1;

    // Normally require at least 2 frames, so we can compute a frame duration.
    int min = 2;

    // On the first frame, output a new frame as quickly as possible.
    if (mpctx->video_pts == MP_NOPTS_VALUE)
        return min;

    int req = vo_get_num_req_frames(mpctx->video_out);
    return MPCLAMP(req, min, MP_ARRAY_SIZE(mpctx->next_frames) - 1);
}

// Whether it's fine to call add_new_frame() now.
static bool needs_new_frame(struct MPContext *mpctx)
{
    return mpctx->num_next_frames < get_req_frames(mpctx, false);
}

// Queue a frame to mpctx->next_frames[]. Call only if needs_new_frame() signals ok.
static void add_new_frame(struct MPContext *mpctx, struct mp_image *frame)
{
    mp_assert(mpctx->num_next_frames < MP_ARRAY_SIZE(mpctx->next_frames));
    mp_assert(frame);
    mpctx->next_frames[mpctx->num_next_frames++] = frame;
    if (mpctx->num_next_frames == 1)
        handle_new_frame(mpctx);
}

// Enough video filtered already to push one frame to the VO?
// Set eof to true if no new frames are to be expected.
static bool have_new_frame(struct MPContext *mpctx, bool eof)
{
    return mpctx->num_next_frames >= get_req_frames(mpctx, eof);
}

// Fill mpctx->next_frames[] with a newly filtered or decoded image.
// logical_eof: is set to true if there is EOF after currently queued frames
// returns VD_* code
static int video_output_image(struct MPContext *mpctx, bool *logical_eof)
{
    struct vo_chain *vo_c = mpctx->vo_chain;
    bool hrseek = false;
    double hrseek_pts = mpctx->hrseek_pts;
    double tolerance = mpctx->hrseek_backstep ? 0 : .005;
    if (mpctx->video_status == STATUS_SYNCING) {
        hrseek = mpctx->hrseek_active;
        // playback_pts is normally only set when audio and video have started
        // playing normally. If video is in syncing mode, then this must mean
        // video was just enabled via track switching - skip to current time.
        if (!hrseek && mpctx->playback_pts != MP_NOPTS_VALUE) {
            hrseek = true;
            hrseek_pts = mpctx->playback_pts;
        }
    }

    if (vo_c->is_coverart) {
        *logical_eof = true;
        if (vo_has_frame(mpctx->video_out))
            return VD_EOF;
    }

    // Sparse streams usually have no frame at the seek target, or rather we
    // don't want to jump to next keyframe, when there is a lot of other stream
    // data in between.
    if (vo_c->is_sparse)
        hrseek = false;

    if (have_new_frame(mpctx, false))
        return VD_NEW_FRAME;

    // Get a new frame if we need one.
    int r = VD_PROGRESS;
    if (needs_new_frame(mpctx)) {
        // Filter a new frame.
        struct mp_image *img = NULL;
        struct mp_frame frame = mp_pin_out_read(vo_c->filter->f->pins[1]);
        if (frame.type == MP_FRAME_NONE) {
            r = vo_c->filter->got_output_eof ? VD_EOF : VD_WAIT;
        } else if (frame.type == MP_FRAME_EOF) {
            r = VD_EOF;
        } else if (frame.type == MP_FRAME_VIDEO) {
            img = frame.data;
        } else {
            MP_ERR(mpctx, "unexpected frame type %s\n",
                   mp_frame_type_str(frame.type));
            mp_frame_unref(&frame);
            return VD_ERROR;
        }
        if (img) {
            double endpts = get_play_end_pts(mpctx);
            if (endpts != MP_NOPTS_VALUE)
                endpts *= mpctx->play_dir;
            if ((endpts != MP_NOPTS_VALUE && img->pts >= endpts) ||
                mpctx->max_frames == 0)
            {
                mp_pin_out_unread(vo_c->filter->f->pins[1], frame);
                img = NULL;
                r = VD_EOF;
            } else if (hrseek && (img->pts < hrseek_pts - tolerance ||
                                  mpctx->hrseek_lastframe))
            {
                /* just skip - but save in case it was the last frame */
                mp_image_setrefp(&mpctx->saved_frame, img);
            } else {
                if (hrseek && mpctx->hrseek_backstep) {
                    if (mpctx->saved_frame) {
                        add_new_frame(mpctx, mpctx->saved_frame);
                        mpctx->saved_frame = NULL;
                    } else {
                        MP_WARN(mpctx, "Backstep failed.\n");
                    }
                    mpctx->hrseek_backstep = false;
                }
                mp_image_unrefp(&mpctx->saved_frame);
                add_new_frame(mpctx, img);
                img = NULL;
            }
            talloc_free(img);
        }
    }

    if (!hrseek)
        mp_image_unrefp(&mpctx->saved_frame);

    if (r == VD_EOF) {
        // If hr-seek went past EOF, use the last frame.
        if (mpctx->saved_frame)
            add_new_frame(mpctx, mpctx->saved_frame);
        mpctx->saved_frame = NULL;
        *logical_eof = true;
    }

    return have_new_frame(mpctx, r <= 0) ? VD_NEW_FRAME : r;
}

static bool check_for_hwdec_fallback(struct MPContext *mpctx)
{
    struct vo_chain *vo_c = mpctx->vo_chain;

    if (!vo_c->filter->failed_output_conversion || !vo_c->track || !vo_c->track->dec)
        return false;

    if (mp_decoder_wrapper_control(vo_c->track->dec,
                            VDCTRL_FORCE_HWDEC_FALLBACK, NULL) != CONTROL_OK)
        return false;

    mp_output_chain_reset_harder(vo_c->filter);
    return true;
}

static bool check_for_forced_eof(struct MPContext *mpctx)
{
    struct vo_chain *vo_c = mpctx->vo_chain;

    if (!vo_c->track || !vo_c->track->dec)
        return false;

    struct mp_decoder_wrapper *dec = vo_c->track->dec;
    bool forced_eof = false;

    mp_decoder_wrapper_control(dec, VDCTRL_CHECK_FORCED_EOF, &forced_eof);
    return forced_eof;
}

#if HAVE_TIZEN_ESPLUS
// After a start or a jump the TV's sound clock stands still for a moment after the first
// picture is out. Timed by it, the next pictures were 100 to 130 ms off, and the smoothing
// below took that back over a second: the picture crawled and stumbled. So the second
// picture waits until the clock runs and is timed by it alone. The same with pictures
// from the TV's decoder: until its player had started, mpv asked for up to ten that
// could not be there, and was behind when they came. One for each player's thread.
static thread_local struct {
    bool wait, snap;
    double since, at, tv;
    double settled; // until then a slow start of the clock is let be
    double lean;    // how far the pictures stay ahead of the clock because of it
} start_clock;

// The clock often runs up to 28 ms slow in its first half second. Followed, it cost one
// uneven picture; that far apart, picture and sound still seem together.
#define SETTLING_TIME 1.5
#define MAX_LEAN 0.035

static bool sound_clock_runs(struct MPContext *mpctx)
{
    double now = mp_time_sec(), tv = esplus_session_time();
    if (!start_clock.since)
        start_clock.since = now;
    double waited = now - start_clock.since, step = now - start_clock.at;
    bool pictures = mpctx->next_frames[0]->imgfmt == IMGFMT_ESPLUS;
    // A jump lands on a keyframe, and the sound often begins some ms after it: then it is
    // held back for that gap. That is not "no sound": without the wait the next pictures
    // were timed by a clock that did not run yet, and stumbled for up to a second.
    struct ao_chain *ao_c = mpctx->ao_chain;
    bool soon = !pictures && mpctx->audio_status == STATUS_READY && ao_c &&
                ao_c->delaying_audio_start && ao_c->delayed_start_gap < 0.15;
    if (mpctx->paused || waited > (pictures ? 2.0 : 1.0) ||
        (!pictures && mpctx->audio_status != STATUS_PLAYING && !soon))
    {
        MP_INFO(mpctx, "sound clock not awaited, %.0f ms after the first picture (sound: state %d%s)\n",
                waited * 1e3, mpctx->audio_status, mpctx->paused ? ", paused" : "");
        start_clock.wait = false;
        return true;
    }
    if (soon)
        return false;
    if (!pictures && start_clock.at && step < 0.004)
        return false;
    bool runs = pictures ? esplus_picture_due(mpctx->next_frames[0]->pts) != 0 :
                tv != MP_NOPTS_VALUE && fabs(tv - mpctx->video_pts) < 1.0 &&
                start_clock.at && start_clock.tv != MP_NOPTS_VALUE &&
                fabs(tv - start_clock.tv - step) < 0.003;
    start_clock.at = now;
    start_clock.tv = tv;
    if (!runs)
        return false;
    start_clock.wait = false;
    start_clock.snap = true;
    MP_INFO(mpctx, "sound clock runs %.0f ms after the first picture\n", waited * 1e3);
    return true;
}

#endif

/* Update avsync before a new video frame is displayed. Actually, this can be
 * called arbitrarily often before the actual display.
 * This adjusts the time of the next video frame */
static void update_avsync_before_frame(struct MPContext *mpctx)
{
    struct MPOpts *opts = mpctx->opts;
    struct vo *vo = mpctx->video_out;

    // First frame after a reset while audio is already playing: the chain was
    // started mid-playback (track switch, disc stream delivering again), or a
    // sparse stream's frame was held through the restart. delay is zero from
    // the reset and the frame would be shown right away. Set it to the audio
    // written past the frame's pts, so the audio sync below shows the frame
    // at its time like any later one.
    bool first_frame = mpctx->video_pts == MP_NOPTS_VALUE;
#if HAVE_TIZEN_ESPLUS
    if (first_frame) {
        memset(&start_clock, 0, sizeof(start_clock));
        start_clock.wait = esplus_owned_by(mpctx->global) &&
                           (esplus_sound_only() || esplus_pictures());
    }
#endif
    if (first_frame && mpctx->audio_status == STATUS_PLAYING) {
        double apts = written_audio_pts(mpctx);
        double pts = mpctx->next_frames[0]->pts;
        if (apts != MP_NOPTS_VALUE && pts != MP_NOPTS_VALUE)
            mpctx->delay = apts + opts->audio_delay - pts;
    }

    if (mpctx->video_status < STATUS_READY && mpctx->audio_status != STATUS_PLAYING) {
        mpctx->time_frame = 0;
    } else if (mpctx->display_sync_active || vo->opts->video_sync == VS_NONE) {
        // don't touch the timing
    } else if (mpctx->audio_status == STATUS_PLAYING && !ao_untimed(mpctx->ao)) {
        double buffered_audio = 0;
        int64_t least = INT64_MAX;
        // Asked again if this thread was off its core meanwhile.
        for (int n = 0; n < 5 && least > MP_TIME_MS_TO_NS(1) / 2; n++) {
            int64_t from = mp_time_ns();
            double delay = ao_get_delay(mpctx->ao);
            int64_t took = mp_time_ns() - from;
            if (took < least) {
                least = took;
                buffered_audio = delay;
                mpctx->time_frame_at = from + took / 2;
            }
        }
        // time_frame is true at that moment from here on.
        mpctx->time_frame -= (mpctx->time_frame_at - mpctx->last_time) / 1e9;
        mpctx->last_time = mpctx->time_frame_at;
#if HAVE_TIZEN_ESPLUS
        first_frame |= start_clock.snap;
        if (start_clock.snap && mpctx->next_frames[0]->imgfmt != IMGFMT_ESPLUS)
            start_clock.settled = mp_time_sec() + SETTLING_TIME;
        buffered_audio -= start_clock.lean;
#endif

        double predicted = mpctx->delay / mpctx->video_speed +
                           mpctx->time_frame;
        double difference = buffered_audio - predicted;
        MP_STATS(mpctx, "value %f audio-diff", difference);
#if HAVE_TIZEN_ESPLUS
        if (start_clock.settled && !first_frame) {
            double lean = start_clock.lean + difference;
            if (fabs(lean) <= MAX_LEAN) {
                start_clock.lean = lean;
                buffered_audio = predicted;
                difference = 0;
            }
            if (mp_time_sec() > start_clock.settled) {
                start_clock.settled = 0;
                MP_INFO(mpctx, "sound clock moved %.0f ms while it started, left so\n",
                        start_clock.lean * 1e3);
            }
        }
#endif

        if (opts->autosync && !first_frame) {
            /* Smooth reported playback position from AO by averaging
             * it with the value expected based on previous value and
             * time elapsed since then. May help smooth video timing
             * with audio output that have inaccurate position reporting.
             * This is badly implemented; the behavior of the smoothing
             * now undesirably depends on how often this code runs
             * (mainly depends on video frame rate). */
            buffered_audio = predicted + difference / opts->autosync;
        }

        mpctx->time_frame = buffered_audio - mpctx->delay / mpctx->video_speed;
    } else {
        /* If we're more than 200 ms behind the right playback
         * position, don't try to speed up display of following
         * frames to catch up; continue with default speed from
         * the current frame instead.
         * If untimed is set always output frames immediately
         * without sleeping.
         */
        if (mpctx->time_frame < -0.2 || opts->untimed ||
            (vo->driver->caps & VO_CAP_UNTIMED))
            mpctx->time_frame = 0;
    }
}

// Update the A/V sync difference when a new video frame is being shown.
static void update_av_diff(struct MPContext *mpctx, double offset)
{
    struct MPOpts *opts = mpctx->opts;

    mpctx->last_av_difference = 0;

    if (mpctx->audio_status != STATUS_PLAYING ||
        mpctx->video_status != STATUS_PLAYING)
        return;

    if (mpctx->vo_chain && mpctx->vo_chain->is_sparse)
        return;

    double a_pos = playing_audio_pts(mpctx);
    if (a_pos != MP_NOPTS_VALUE && mpctx->video_pts != MP_NOPTS_VALUE) {
        mpctx->last_av_difference = a_pos - mpctx->video_pts_unrounded
                                  + opts->audio_delay + offset;
    }

    if (fabs(mpctx->last_av_difference) > 0.5 && !mpctx->drop_message_shown) {
        MP_WARN(mpctx, "%s", av_desync_help_text);
        mpctx->drop_message_shown = true;
    }
}

double calc_average_frame_duration(struct MPContext *mpctx)
{
    double total = 0;
    int num = 0;
    for (int n = 0; n < mpctx->num_past_frames; n++) {
        double dur = mpctx->past_frames[n].approx_duration;
        if (dur <= 0)
            continue;
        total += dur;
        num += 1;
    }
    return num > 0 ? total / num : 0;
}

// Find a speed factor such that the display FPS is an integer multiple of the
// effective video FPS. If this is not possible, try to do it for multiples,
// which still leads to an improved end result.
// Both parameters are durations in seconds.
static double calc_best_speed(double vsync, double frame,
                              double max_change, int max_factor)
{
    double ratio = frame / vsync;
    for (int factor = 1; factor <= max_factor; factor++) {
        double scale = ratio * factor / rint(ratio * factor);
        if (fabs(scale - 1) <= max_change)
            return scale;
    }
    return -1;
}

static double find_best_speed(struct MPContext *mpctx, double vsync)
{
    double total = 0;
    int num = 0;
    for (int n = 0; n < mpctx->num_past_frames; n++) {
        double dur = mpctx->past_frames[n].approx_duration;
        if (dur <= 0)
            continue;
        double best = calc_best_speed(vsync, dur / get_playback_speed(mpctx),
                                 mpctx->opts->sync_max_video_change / 100,
                                 mpctx->opts->sync_max_factor);
        if (best <= 0)
            continue;
        total += best;
        num++;
    }
    // If it doesn't work, play at normal speed.
    return num > 0 ? total / num : 1;
}

static bool using_spdif_passthrough(struct MPContext *mpctx)
{
    if (mpctx->ao_chain && mpctx->ao_chain->ao) {
        int samplerate;
        int format;
        struct mp_chmap channels;
        ao_get_format(mpctx->ao_chain->ao, &samplerate, &format, &channels);
        return !af_fmt_is_pcm(format);
    }
    return false;
}

// Audio drift compensation for display-sync. Tunes the audio-speed scale
// factor (speed_factor_a) relative to video so that A/V difference decays
// exponentially toward zero.
//
// The raw per-frame av_diff is dominated by vsync-rounding jitter
// (±1 vsync). Acting on it directly would modulate audio pitch at the
// jitter frequency. A low-pass filter on av_diff removes the jitter, so
// comp converges to the value that cancels the true underlying drift and
// then stops moving.
//
// From d(av_diff)/dt = other * (comp - 1) with other = playback_speed *
// speed_factor_v, the comp that makes av_diff_lp decay with time
// constant AVD_RECOVERY_TIME is (1 - av_diff_lp / (τ · other)).
static void adjust_audio_drift_compensation(struct MPContext *mpctx, double duration)
{
    struct MPOpts *opts = mpctx->opts;
    int mode = mpctx->video_out->opts->video_sync;

    if ((mode != VS_DISP_RESAMPLE && mode != VS_DISP_TEMPO) ||
        mpctx->audio_status != STATUS_PLAYING)
    {
        mpctx->speed_factor_a = mpctx->speed_factor_v;
        mpctx->audio_drift_compensation = 0;
        mpctx->avd_filtered = 0;
        return;
    }

    // Low-pass time constant on av_diff. Long enough to suppress
    // per-frame vsync-rounding jitter, short enough not to lag the
    // recovery loop noticeably.
    const double AVD_FILTER_TIME = 1.0;
    // Target exponential decay time of av_diff_lp toward zero.
    const double AVD_RECOVERY_TIME = 10.0;
    // Per-frame ceiling on comp motion, expressed as a fraction of the
    // full compensation budget. Adaptive slew (|p_delta|) normally
    // governs; this cap only bites for large post-seek kicks, spreading
    // the ramp to full correction over ~SLEW_RAMP_FRAMES frames so the
    // audio pipeline can absorb it without artifacts.
    const double SLEW_RAMP_FRAMES = 10.0;

    double max_correct = opts->sync_max_audio_change / 100;
    double other = get_playback_speed(mpctx) * mpctx->speed_factor_v;
    double comp = 1.0 + mpctx->audio_drift_compensation;

    double alpha = duration / (AVD_FILTER_TIME + duration);
    mpctx->avd_filtered += alpha * (mpctx->last_av_difference -
                                    mpctx->avd_filtered);
    double avd_lp = mpctx->avd_filtered;

    double p_delta = MPCLAMP(-avd_lp / (AVD_RECOVERY_TIME * other),
                             -max_correct, max_correct);
    // Adaptive slew: fast response for large excursions, gentle motion
    // near equilibrium.
    double slew = MPMIN(fabs(p_delta), max_correct / SLEW_RAMP_FRAMES);

    double target_comp = MPCLAMP(1.0 + p_delta,
                                 1 - max_correct, 1 + max_correct);
    double new_comp = comp + MPCLAMP(target_comp - comp, -slew, +slew);

    mpctx->audio_drift_compensation = new_comp - 1.0;
    mpctx->speed_factor_a = new_comp * mpctx->speed_factor_v;

    MP_STATS(mpctx, "value %f adrift", avd_lp);
}

// Manipulate frame timing for display sync, or do nothing for normal timing.
static void handle_display_sync_frame(struct MPContext *mpctx,
                                      struct vo_frame *frame)
{
    struct vo *vo = mpctx->video_out;
    int mode = vo->opts->video_sync;

    bool sync_start = !mpctx->display_sync_active;
    if (sync_start) {
        mpctx->display_sync_error = 0.0;
        mpctx->audio_drift_compensation = 0.0;
        mpctx->avd_filtered = 0;
    }

    mpctx->display_sync_active = false;

    if (!VS_IS_DISP(mode) || !vo_is_visible(vo) || mpctx->vo_chain->is_sparse ||
        mpctx->video_status < STATUS_PLAYING)
        return;

    if (get_playback_speed(mpctx) != mpctx->display_sync_speed) {
        mpctx->display_sync_error = 0.0;
        mpctx->display_sync_speed = get_playback_speed(mpctx);
    }

    bool resample = mode == VS_DISP_RESAMPLE || mode == VS_DISP_RESAMPLE_VDROP ||
                    mode == VS_DISP_RESAMPLE_NONE;
    bool drop = mode == VS_DISP_VDROP || mode == VS_DISP_RESAMPLE ||
                mode == VS_DISP_ADROP || mode == VS_DISP_RESAMPLE_VDROP ||
                mode == VS_DISP_TEMPO;
    drop &= frame->can_drop;

    if (resample && using_spdif_passthrough(mpctx))
        return;

    double vsync = vo_get_vsync_interval(vo) / 1e9;
    if (vsync <= 0)
        return;

    double approx_duration = MPMAX(0, mpctx->past_frames[0].approx_duration);
    double adjusted_duration = approx_duration / get_playback_speed(mpctx);
    if (adjusted_duration > 0.5)
        return;

    mpctx->speed_factor_v = 1.0;
    if (mode != VS_DISP_VDROP)
        mpctx->speed_factor_v = find_best_speed(mpctx, vsync);

    // Determine for how many vsyncs a frame should be displayed. This can be
    // e.g. 2 for 30hz on a 60hz display. It can also be 0 if the video
    // framerate is higher than the display framerate.
    // We use the speed-adjusted (i.e. real) frame duration for this.
    double frame_duration = adjusted_duration / mpctx->speed_factor_v;
    double ratio = (frame_duration + mpctx->display_sync_error) / vsync;
    int num_vsyncs = MPMAX(lrint(ratio), 0);
    double prev_error = mpctx->display_sync_error;
    mpctx->display_sync_error += frame_duration - num_vsyncs * vsync;

    MP_TRACE(mpctx, "s=%f vsyncs=%d dur=%f ratio=%f err=%.20f (%f/%f)\n",
            mpctx->speed_factor_v, num_vsyncs, adjusted_duration, ratio,
            mpctx->display_sync_error, mpctx->display_sync_error / vsync,
            mpctx->display_sync_error / frame_duration);

    double av_diff = mpctx->last_av_difference;
    MP_STATS(mpctx, "value %f avdiff", av_diff);

    // Estimate the video position, so we can calculate a good A/V difference
    // value below. This is used to estimate A/V drift. The first display
    // synced frame is shown at its target time, time_frame from now.
    double time_left = sync_start ? MPMAX(mpctx->time_frame, 0) : vo_get_delay(vo);

    // Intended number of additional display frames to drop (<0) or repeat (>0)
    int drop_repeat = 0;

    // If we are too far ahead/behind, attempt to drop/repeat frames.
    // Tolerate some desync to avoid frame dropping due to jitter. Without
    // display timing the difference is stale, and only a shown frame brings
    // the timing back.
    av_diff /= get_playback_speed(mpctx);
    if (drop && !isnan(time_left) && fabs(av_diff) >= 0.020 &&
        fabs(av_diff) / vsync >= 1)
        drop_repeat = -av_diff / vsync; // round towards 0

    // We can only drop all frames at most. We can repeat much more frames,
    // but we still limit it to 10 times the original frames to avoid that
    // corner cases or exceptional situations cause too much havoc.
    drop_repeat = MPCLAMP(drop_repeat, -num_vsyncs, num_vsyncs * 10);
    num_vsyncs += drop_repeat;

    // Always show the first frame.
    if (mpctx->num_past_frames <= 1 && num_vsyncs < 1)
        num_vsyncs = 1;

    // We also know that the timing is (necessarily) off, because we have to
    // align frame timings on the vsync boundaries. This is unavoidable, and
    // for the sake of the A/V sync calculations we pretend it's perfect.
    time_left += prev_error;
    // Likewise, we know sync is off, but is going to be compensated.
    time_left += drop_repeat * vsync;

    if (drop_repeat) {
        mpctx->mistimed_frames_total += 1;
        MP_STATS(mpctx, "mistimed");
    }

    mpctx->total_avsync_change = 0;
    // Without display timing it is unknown when the frame will be displayed,
    // keep the last A/V difference.
    if (!isnan(time_left))
        update_av_diff(mpctx, time_left * get_playback_speed(mpctx));

    mpctx->past_frames[0].num_vsyncs = num_vsyncs;

    if (resample || mode == VS_DISP_ADROP || mode == VS_DISP_TEMPO) {
        adjust_audio_drift_compensation(mpctx, num_vsyncs * vsync);
    } else {
        mpctx->speed_factor_a = 1.0;
    }

    // A bad guess, only needed when reverting to audio sync.
    mpctx->time_frame = isnan(time_left) ? 0 : time_left;

    frame->vsync_interval = vsync;
    frame->vsync_offset = -prev_error;
    frame->ideal_frame_duration = frame_duration;
    frame->ideal_frame_vsync = (-prev_error / frame_duration) * approx_duration;
    frame->ideal_frame_vsync_duration = (vsync / frame_duration) * approx_duration;
    frame->num_vsyncs = num_vsyncs;
    frame->display_synced = true;
    frame->approx_duration = approx_duration;

    // Spread the frame over its dropped or repeated vsyncs.
    if (drop_repeat && num_vsyncs > 0) {
        double spread = (double)(num_vsyncs - drop_repeat) / num_vsyncs;
        frame->vsync_interval *= spread;
        frame->ideal_frame_vsync_duration *= spread;
    }

    mpctx->display_sync_active = true;
    // Try to avoid audio underruns that may occur if we update
    // the playback speed while in the STATUS_SYNCING state.
    if (mpctx->video_status != STATUS_SYNCING)
        update_playback_speed(mpctx);

    MP_STATS(mpctx, "value %f aspeed", mpctx->speed_factor_a - 1);
    MP_STATS(mpctx, "value %f vspeed", mpctx->speed_factor_v - 1);
}

static void schedule_frame(struct MPContext *mpctx, struct vo_frame *frame)
{
    handle_display_sync_frame(mpctx, frame);

    if (mpctx->num_past_frames > 1 &&
        ((mpctx->past_frames[1].num_vsyncs >= 0) != mpctx->display_sync_active))
    {
        MP_VERBOSE(mpctx, "Video sync mode %s.\n",
                   mpctx->display_sync_active ? "enabled" : "disabled");
    }

    if (!mpctx->display_sync_active) {
        if (mpctx->num_past_frames > 1 && mpctx->past_frames[1].num_vsyncs >= 0) {
            mpctx->speed_factor_a = 1.0;
            mpctx->speed_factor_v = 1.0;
            update_playback_speed(mpctx);
        }

        update_av_diff(mpctx, mpctx->time_frame > 0 ?
            mpctx->time_frame * mpctx->video_speed : 0);
    }
}

// Determine the mpctx->past_frames[0] frame duration.
static void calculate_frame_duration(struct MPContext *mpctx)
{
    struct vo_chain *vo_c = mpctx->vo_chain;
    mp_assert(mpctx->num_past_frames >= 1 && mpctx->num_next_frames >= 1);

    double demux_duration = vo_c->filter->container_fps > 0
                            ? 1.0 / vo_c->filter->container_fps : -1;
    double duration = demux_duration;

    if (mpctx->num_next_frames >= 2) {
        double pts0 = mpctx->next_frames[0]->pts;
        double pts1 = mpctx->next_frames[1]->pts;
        if (pts0 != MP_NOPTS_VALUE && pts1 != MP_NOPTS_VALUE && pts1 >= pts0)
            duration = pts1 - pts0;
    }

    // The following code tries to compensate for rounded Matroska timestamps
    // by "unrounding" frame durations, or if not possible, approximating them.
    double tolerance = MP_PTS_ROUNDING_TOLERANCE;

    double total = 0;
    int num_dur = 0;
    for (int n = 1; n < mpctx->num_past_frames; n++) {
        // Eliminate likely outliers using a really dumb heuristic.
        double dur = mpctx->past_frames[n].duration;
        if (dur <= 0 || fabs(dur - duration) >= tolerance)
            break;
        total += dur;
        num_dur += 1;
    }
    double approx_duration = num_dur > 0 ? total / num_dur : duration;

    // Try if the demuxer frame rate fits - if so, just take it.
    if (demux_duration > 0) {
        // Note that even if each timestamp is within rounding tolerance, it
        // could literally not add up (e.g. if demuxer FPS is rounded itself).
        if (fabs(duration - demux_duration) < tolerance &&
            fabs(total - demux_duration * num_dur) < tolerance &&
            (num_dur >= 16 || num_dur >= mpctx->num_past_frames - 4))
        {
            approx_duration = demux_duration;
        }
    }

    mpctx->past_frames[0].duration = duration;
    mpctx->past_frames[0].approx_duration = approx_duration;

    MP_STATS(mpctx, "value %f frame-duration", MPMAX(0, duration));
    MP_STATS(mpctx, "value %f frame-duration-approx", MPMAX(0, approx_duration));
}

static void apply_video_crop(struct MPContext *mpctx, struct vo *vo)
{
    for (int n = 0; n < mpctx->num_next_frames; n++) {
        struct m_geometry *gm = &vo->opts->video_crop;
        struct mp_image_params p = mpctx->next_frames[n]->params;
        if (gm->xy_valid || (gm->wh_valid && (gm->w > 0 || gm->h > 0)))
        {
            m_rect_apply(&p.crop, p.w, p.h, gm);
        }

        if (p.crop.x1 == 0 && p.crop.y1 == 0)
            return;

        if (!mp_image_crop_valid(&p)) {
            char *str = m_option_type_rect.print(NULL, gm);
            MP_WARN(vo, "Ignoring invalid --video-crop=%s for %dx%d image\n",
                    str, p.w, p.h);
            talloc_free(str);
            *gm = (struct m_geometry){0};
            mp_property_do("video-crop", M_PROPERTY_SET, gm, mpctx);
            return;
        }
        mpctx->next_frames[n]->params.crop = p.crop;
    }
}

// What the core did since it gave the VO the last picture. Each player has a core
// thread of its own, and several can run at once (a trailer beside the video).
static thread_local struct {
    int pictures;           // since playback started or was reset
    int64_t last;           // when the last picture was handed over
    int no_picture, no_subs, early;
    int64_t early_at;       // when the VO last did not want it yet, and
    double early_ms;        // how long it still had to wait then
    int loops;
    struct { const char *name; int64_t ns; } longest[3];
    int64_t asleep, overslept;
} trace;

static void trace_note(const char *name, int64_t ns)
{
    for (int n = 0; n < 3; n++) {
        if (ns <= trace.longest[n].ns)
            continue;
        // A step seen before moves up instead of being listed twice.
        int from = 2;
        for (int i = n; i < 3; i++) {
            if (trace.longest[i].name == name) {
                from = i;
                break;
            }
        }
        for (int i = from; i > n; i--)
            trace.longest[i] = trace.longest[i - 1];
        trace.longest[n].name = name;
        trace.longest[n].ns = ns;
        return;
    }
}

void trace_core_step(struct MPContext *mpctx, const char *name, int64_t start)
{
    trace_note(name, mp_time_ns() - start);
}

void trace_core_sleep(struct MPContext *mpctx, double planned, int64_t start)
{
    int64_t slept = mp_time_ns() - start;
    trace.loops++;
    trace.asleep += slept;
    if (planned < 10) {
        int64_t over = slept - (int64_t)(MPMAX(planned, 0) * 1e9);
        trace.overslept = MPMAX(trace.overslept, over);
    }
}

static void trace_picture(struct MPContext *mpctx, int64_t due)
{
    int64_t now = mp_time_ns();
    double before = (due - now) / 1e6;
    if (mpctx->video_status != STATUS_PLAYING)
        trace.pictures = 0;
    if (trace.pictures++ > 48 && before < 28) {
        struct track *track = mpctx->vo_chain->track;
        int queued = track && track->dec ?
                     mp_decoder_wrapper_get_queued_frames(track->dec) : -1;
        MP_MSG(mpctx, MSGL_TV, "late hand-over: %.0f ms before due, %.0f ms after the "
                "last | no decoded picture x%d, subtitles not ready x%d, too "
                "early x%d (last %.0f ms ago with %.0f ms to go) | %d pictures "
                "decoded ahead | %d loops, asleep %.0f ms, overslept %.0f ms | "
                "longest: %s %.0f, %s %.0f, %s %.0f ms\n",
                before, (now - trace.last) / 1e6, trace.no_picture,
                trace.no_subs, trace.early,
                trace.early ? (now - trace.early_at) / 1e6 : 0, trace.early_ms,
                queued, trace.loops, trace.asleep / 1e6, trace.overslept / 1e6,
                trace.longest[0].name ? trace.longest[0].name : "-",
                trace.longest[0].ns / 1e6,
                trace.longest[1].name ? trace.longest[1].name : "-",
                trace.longest[1].ns / 1e6,
                trace.longest[2].name ? trace.longest[2].name : "-",
                trace.longest[2].ns / 1e6);
    }
    int pictures = trace.pictures;
    memset(&trace, 0, sizeof(trace));
    trace.pictures = pictures;
    trace.last = now;
}

#if HAVE_TIZEN_ESPLUS
// How far mpv's own time for a picture was from the TV's, every 10 s.
static void trace_tv_clock(struct MPContext *mpctx, int64_t due, int64_t own)
{
    static int64_t since;
    static double least, most;
    static int num, unknown, far_off;
    int64_t now = mp_time_ns();
    double off = (own - due) / 1e6;
    if (!since)
        since = now;
    if (!due) {
        unknown++;
    } else if (fabs(off) >= 150) {
        far_off++;
    } else {
        least = num ? MPMIN(least, off) : off;
        most = num ? MPMAX(most, off) : off;
        num++;
    }
    if (now - since > MP_TIME_S_TO_NS(10)) {
        MP_INFO(mpctx, "TV clock 10s: mpv would have been %.0f to %.0f ms off it | not "
                "known %d times, too far off %d times\n", least, most, unknown, far_off);
        since = now;
        num = unknown = far_off = 0;
    }
}
#endif

#if HAVE_TIZEN_ESPLUS
// The first picture after a jump waits until its subtitles are made, 0.25 s at most (then
// the drawing thread makes them). More pictures are decoded meanwhile, and playback
// does not begin before those either.
static bool first_subtitles_ready(struct MPContext *mpctx, double pts)
{
    static int64_t since;
    static double asked = MP_NOPTS_VALUE;
    if (!(atomic_load(&esplus_fix) & ESPLUS_FIX_JUMP_SUBS))
        return true;
    if (asked != pts) {
        asked = pts;
        since = mp_time_ns();
    }
    bool ready = true;
    for (int n = 0; n < num_ptracks[STREAM_SUB]; n++) {
        struct track *track = mpctx->current_track[n][STREAM_SUB];
        if (track && track->d_sub)
            ready &= sub_control(track->d_sub, SD_CTRL_PREPARE, &pts) != CONTROL_FALSE;
    }
    double waited = (mp_time_ns() - since) / 1e6;
    if (!ready && waited < (esplus_sound_only() ? 900 : 250)) {
        mp_set_timeout(mpctx, 0.004);
        return false;
    }
    if (waited > 1)
        MP_MSG(mpctx, MSGL_TV, "subtitles of the first picture: %s after %.0f ms\n",
                ready ? "ready" : "not ready", waited);
    asked = MP_NOPTS_VALUE;
    return true;
}
#endif

void write_video(struct MPContext *mpctx)
{
    struct MPOpts *opts = mpctx->opts;

    if (!mpctx->vo_chain)
        return;
    struct track *track = mpctx->vo_chain->track;
    struct vo_chain *vo_c = mpctx->vo_chain;
    struct vo *vo = vo_c->vo;

    if (vo_c->filter->reconfig_happened) {
        mp_notify(mpctx, MPV_EVENT_VIDEO_RECONFIG, NULL);
        vo_c->filter->reconfig_happened = false;
    }

    // Actual playback starts when both audio and video are ready.
    if (mpctx->video_status == STATUS_READY)
        return;

    if (mpctx->paused && mpctx->video_status >= STATUS_READY)
        return;

    // Once the chain reached EOF nothing is read from it again.
    bool logical_eof = false;
    int r = VD_EOF;
    if (mpctx->video_status < STATUS_DRAINING)
        r = video_output_image(mpctx, &logical_eof);
    MP_TRACE(mpctx, "video_output_image: r=%d/eof=%d/st=%s\n", r, logical_eof,
             mp_status_str(mpctx->video_status));

    if (r < 0)
        goto error;

    if (r == VD_WAIT) {
        trace.no_picture++;
        // Heuristic to detect underruns.
        if (mpctx->video_status == STATUS_PLAYING && !vo_still_displaying(vo) &&
            !vo_c->underrun_signaled)
        {
            vo_c->underrun = true;
            vo_c->underrun_signaled = true;
        }
        // Demuxer will wake us up for more packets to decode.
        return;
    }

    if (r == VD_EOF) {
        if (check_for_hwdec_fallback(mpctx))
            return;
        if (check_for_forced_eof(mpctx)) {
            uninit_video_chain(mpctx);
            handle_force_window(mpctx, true);
            return;
        }
        if (vo_c->filter->failed_output_conversion)
            goto error;

        mpctx->delay = 0;
        mpctx->last_av_difference = 0;

        if (mpctx->video_status <= STATUS_PLAYING) {
            mpctx->video_status = STATUS_DRAINING;
            get_relative_time(mpctx);
            if (vo_c->is_sparse && !mpctx->ao_chain) {
                MP_VERBOSE(mpctx, "assuming this is an image\n");
                mpctx->time_frame += opts->image_display_duration / get_playback_speed(mpctx);
            } else if (mpctx->last_frame_duration > 0 && !opts->untimed &&
                       !(vo->driver->caps & VO_CAP_UNTIMED))
            {
                MP_VERBOSE(mpctx, "using demuxer frame duration for last frame\n");
                mpctx->time_frame += mpctx->last_frame_duration;
            } else {
                mpctx->time_frame = 0;
            }
            // Encode mode can't honor this; it'll only delay finishing.
            if (mpctx->encode_lavc_ctx)
                mpctx->time_frame = 0;
        }

        // Wait for the VO to signal actual EOF, then exit if the frame timer
        // has expired.
        bool has_frame = vo_has_frame(vo); // maybe not configured
        if (mpctx->video_status == STATUS_DRAINING &&
            (vo_is_ready_for_frame(vo, -1) || !has_frame))
        {
            mpctx->time_frame -= get_relative_time(mpctx);
            mp_set_timeout(mpctx, mpctx->time_frame);
            if (mpctx->time_frame <= 0 || !has_frame) {
                MP_VERBOSE(mpctx, "video EOF reached\n");
                mpctx->video_status = STATUS_EOF;
            }
        }

        // Avoid pointlessly spamming the logs every frame.
        if (!vo_c->is_sparse || !vo_c->sparse_eof_signalled) {
            MP_DBG(mpctx, "video EOF (status=%d)\n", mpctx->video_status);
            vo_c->sparse_eof_signalled = vo_c->is_sparse;
        }
        return;
    }

    if (r != VD_NEW_FRAME) {
        mp_wakeup_core(mpctx); // Decode more in next iteration.
        return;
    }

    // A sparse still-image stream may have no frame at the seek target.
    // Complete the restart without showing it.
    if (vo_c->is_sparse && mpctx->video_status < STATUS_READY) {
        double ref = mpctx->playback_pts != MP_NOPTS_VALUE
                        ? mpctx->playback_pts : mpctx->last_seek_pts;
        if (ref != MP_NOPTS_VALUE && mpctx->next_frames[0]->pts > ref + 1.0) {
            MP_VERBOSE(mpctx, "sparse video: frame %f is ahead of %f, not "
                       "showing it for the restart\n",
                       mpctx->next_frames[0]->pts, ref);
            mpctx->video_status = STATUS_READY;
            return;
        }
    }

    if (logical_eof && !mpctx->num_past_frames && mpctx->num_next_frames == 1 &&
        use_video_lookahead(mpctx) && !vo_c->is_sparse)
    {
        // Too much danger to accidentally mark video as sparse when e.g.
        // seeking exactly to the last frame, so as a heuristic, do this only
        // if it looks like the "first" video frame (unreliable, but often
        // works out well). Helps with seeking with single-image video tracks,
        // as well as detecting whether as video track is really an image.
        if (mpctx->next_frames[0]->pts == 0) {
            MP_VERBOSE(mpctx, "assuming single-image video stream\n");
            vo_c->is_sparse = true;
        }
    }

    // Inject vo crop to notify and reconfig if needed
    apply_video_crop(mpctx, vo);

    // Filter output is different from VO input?
    struct mp_image_params *p = &mpctx->next_frames[0]->params;
    if (!vo->params || !mp_image_params_static_equal(p, vo->params)) {
        // Changing config deletes the current frame; wait until it's finished.
        if (vo_still_displaying(vo)) {
            vo_request_wakeup_on_done(vo);
            return;
        }

        const struct vo_driver *info = mpctx->video_out->driver;
        char extra[20] = {0};
        if (p->p_w != p->p_h) {
            int d_w, d_h;
            mp_image_params_get_dsize(p, &d_w, &d_h);
            snprintf(extra, sizeof(extra), " => %dx%d", d_w, d_h);
        }
        char sfmt[20] = {0};
        if (p->hw_subfmt)
            snprintf(sfmt, sizeof(sfmt), "[%s]", mp_imgfmt_to_name(p->hw_subfmt));
        MP_INFO(mpctx, "VO: [%s] %dx%d%s %s%s\n",
                info->name, p->w, p->h, extra, mp_imgfmt_to_name(p->imgfmt), sfmt);
        MP_VERBOSE(mpctx, "VO: Description: %s\n", info->description);

        int vo_r = vo_reconfig2(vo, mpctx->next_frames[0]);
        if (vo_r < 0) {
            mpctx->error_playing = MPV_ERROR_VO_INIT_FAILED;
            goto error;
        }
        mp_notify(mpctx, MPV_EVENT_VIDEO_RECONFIG, NULL);
    } else {
        // Update parameters that don't require reconfiguring the VO.
        mp_mutex_lock(&vo->params_mutex);
        mp_image_params_update_dynamic(vo->params, p, vo->has_peak_detect_values);
        mp_mutex_unlock(&vo->params_mutex);
    }

#if HAVE_TIZEN_ESPLUS
    if (start_clock.wait && mpctx->video_pts != MP_NOPTS_VALUE && mpctx->next_frames[0] &&
        !sound_clock_runs(mpctx))
    {
        mp_set_timeout(mpctx, 0.005);
        return;
    }
#endif
    mpctx->time_frame -= get_relative_time(mpctx);
    mpctx->time_frame_at = mpctx->last_time;
    update_avsync_before_frame(mpctx);

    // Enforce timing subtitles to video frames.
    osd_set_force_video_pts(mpctx->osd, MP_NOPTS_VALUE);

    int64_t subs_start = mp_time_ns();
    bool subs_ready = update_subtitles(mpctx, mpctx->next_frames[0]->pts);
    trace_core_step(mpctx, "subtitles for the picture", subs_start);
    if (!subs_ready) {
        trace.no_subs++;
        MP_VERBOSE(mpctx, "Video frame delayed due to waiting on subtitles.\n");
        return;
    }
#if HAVE_TIZEN_ESPLUS
    if (mpctx->video_pts == MP_NOPTS_VALUE &&
        !first_subtitles_ready(mpctx, mpctx->next_frames[0]->pts))
        return;
#endif

    double time_frame = MPMAX(mpctx->time_frame, -1);
    // Not from now: getting the subtitles took up to 48 ms where thousands of lines begin, or
    // the thread had no core. The picture was then planned as much too late.
    int64_t pts = mpctx->time_frame_at + (int64_t)(time_frame * 1e9);
    static int told;
    int64_t since = mp_time_ns() - mpctx->time_frame_at;
    if (since > MP_TIME_MS_TO_NS(10) && told < 100) {
        told++;
        MP_MSG(mpctx, MSGL_TV, "%.0f ms between a picture's time and its plan\n", since / 1e6);
    }
#if HAVE_TIZEN_ESPLUS
    // Pictures the TV decodes for us are timed by its own clock.
    if (mpctx->next_frames[0]->imgfmt == IMGFMT_ESPLUS && esplus_pictures() &&
        mpctx->video_speed == 1)
    {
        int64_t due = esplus_picture_due(mpctx->next_frames[0]->pts);
        trace_tv_clock(mpctx, due, pts);
        if (due && llabs(due - pts) < MP_TIME_MS_TO_NS(150)) {
            time_frame = MPMAX((due - mp_time_ns()) / 1e9, -1);
            pts = due;
        }
    }
#endif

    // wait until VO wakes us up to get more frames
    // (NB: in theory, the 1st frame after display sync mode change uses the
    //      wrong waiting mode)
    if (!vo_is_ready_for_frame(vo, mpctx->display_sync_active ? -1 : pts)) {
        trace.early++;
        trace.early_at = mp_time_ns();
        trace.early_ms = (pts - trace.early_at) / 1e6;
        return;
    }
    trace_picture(mpctx, pts);
#if HAVE_TIZEN_ESPLUS
    start_clock.snap = false;
    if (mpctx->restart_lead_check > 0 && mpctx->video_pts != MP_NOPTS_VALUE &&
        !--mpctx->restart_lead_check && mpctx->vo_chain->track && mpctx->vo_chain->track->dec)
        MP_MSG(mpctx, MSGL_TV, "%d decoded frames left when the fourth picture went out\n",
                mp_decoder_wrapper_get_queued_frames(mpctx->vo_chain->track->dec));
#endif

    // In encoding mode, wait for the ao to finish initializing.
    if (mpctx->encode_lavc_ctx && mpctx->current_track[0][STREAM_AUDIO] && !mpctx->ao)
        return;

    mp_assert(mpctx->num_next_frames >= 1);

    if (mpctx->num_past_frames >= MAX_NUM_VO_PTS)
        mpctx->num_past_frames--;
    MP_TARRAY_INSERT_AT(mpctx, mpctx->past_frames, mpctx->num_past_frames, 0,
                        (struct frame_info){0});
    mpctx->past_frames[0] = (struct frame_info){
        .pts = mpctx->next_frames[0]->pts,
        .num_vsyncs = -1,
    };
    calculate_frame_duration(mpctx);

    int req = vo_get_num_req_frames(mpctx->video_out);
    mp_assert(req >= 1 && req <= VO_MAX_REQ_FRAMES);
    struct vo_frame dummy = {
        .pts = pts,
        .duration = -1,
        .still = mpctx->step_frames > 0,
        .can_drop = opts->frame_dropping & 1,
        .num_frames = MPMIN(mpctx->num_next_frames, req),
        .num_vsyncs = 1,
    };
    for (int n = 0; n < dummy.num_frames; n++)
        dummy.frames[n] = mpctx->next_frames[n];
    struct vo_frame *frame = vo_frame_ref(&dummy);

    double diff = mpctx->past_frames[0].approx_duration;
    if (opts->untimed || (vo->driver->caps & VO_CAP_UNTIMED))
        diff = -1; // disable frame dropping and aspects of frame timing
    if (diff >= 0) {
        diff /= mpctx->video_speed;
        frame->duration = MP_TIME_S_TO_NS(MPCLAMP(diff, 0, 10));
    }

    mpctx->video_pts = mpctx->next_frames[0]->pts;
    mpctx->video_pts_unrounded = mpctx->next_pts_unrounded;
    mpctx->last_frame_duration =
        mpctx->next_frames[0]->pkt_duration / mpctx->video_speed;

    shift_frames(mpctx);

    schedule_frame(mpctx, frame);

    mpctx->osd_force_update = true;
    update_osd_msg(mpctx);

    vo_queue_frame(vo, frame);

    check_framedrop(mpctx, vo_c);

    // The frames were shifted down; "initialize" the new first entry.
    if (mpctx->num_next_frames >= 1)
        handle_new_frame(mpctx);

    mpctx->shown_vframes++;
    if (mpctx->video_status < STATUS_PLAYING) {
        mpctx->video_status = STATUS_READY;
        // After a seek, make sure to wait until the first frame is visible.
        if (!opts->video_latency_hacks) {
            vo_wait_frame(vo);
            MP_VERBOSE(mpctx, "first video frame after restart shown\n");
        }
    }

    mp_notify(mpctx, MPV_EVENT_TICK, NULL);

    // hr-seek past EOF -> returns last frame, but terminates playback. The
    // early EOF is needed to trigger the exit before the next seek is executed.
    // Always using early EOF breaks other cases, like images.
    if (logical_eof && !mpctx->num_next_frames && mpctx->ao_chain)
        mpctx->video_status = STATUS_EOF;

    if (mpctx->video_status != STATUS_EOF) {
        if (mpctx->step_frames > 0) {
            mpctx->step_frames--;
            if (!mpctx->step_frames) {
                set_pause_state(mpctx, true);
                step_frame_mute(mpctx, false);
            }
        }
        if (mpctx->max_frames == 0 && !mpctx->stop_play)
            mpctx->stop_play = AT_END_OF_FILE;
        if (mpctx->max_frames > 0)
            mpctx->max_frames--;
    }

    vo_c->underrun_signaled = false;

    if (mpctx->video_status == STATUS_EOF || mpctx->stop_play)
        mp_wakeup_core(mpctx);
    return;

error:
    MP_FATAL(mpctx, "Could not initialize video chain.\n");
    uninit_video_chain(mpctx);
    error_on_track(mpctx, track);
    handle_force_window(mpctx, true);
    mp_wakeup_core(mpctx);
}
