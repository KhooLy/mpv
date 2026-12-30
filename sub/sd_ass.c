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

#include <stdlib.h>
#include <assert.h>
#include <string.h>
#include <math.h>
#include <limits.h>

#include <libavutil/common.h>
#include <ass/ass.h>

#include "mpv_talloc.h"

#include "config.h"
#if HAVE_POSIX
#include <unistd.h>
#endif
#include "options/m_config.h"
#include "options/options.h"
#include "options/path.h"
#include "common/common.h"
#include "common/msg.h"
#include "demux/demux.h"
#include "demux/packet_pool.h"
#include "video/csputils.h"
#include "video/mp_image.h"
#include "osdep/threads.h"
#include "osdep/timer.h"
#include "dec_sub.h"
#include "ass_mp.h"
#include "packer.h"
#include "nv_engine.h"
#include "sd.h"
#ifdef __linux__
#include <sys/resource.h>
#endif
#include "video/out/tizen_steps.h"
#if HAVE_TIZEN_ESPLUS
#include "video/out/tizen_esplus.h"
#endif
#include "tune.h"

#define MAX_QUEUE 60
#define MAX_WORKERS 4
// How far ahead of the picture the workers go, seconds. The first frames of a heavy
// scene meet cold caches and take several times as long as the rest: with 0.27 s
// they were not done in time, and the drawing thread had to render them itself.
#define RENDER_AHEAD_SEC 0.7
// Further while the finished frames are small: a sign can take three times as long
// to draw as it is on screen, and the quiet seconds before it have time to spare.
#define RENDER_AHEAD_MAX_SEC 2.0
#define RENDER_AHEAD_BYTES esplus_memory_for(80 << 20)
// One worker alone while there is more time than the first, two down to the second.
// All of them started at once when a heavy sign came in reach, 2 s before it was due,
// and for 0.1 s the picture, the GPU and the TV's decoder got nothing done.
#define ONE_WORKER_SEC 1.2
#define TWO_WORKERS_SEC 0.6
// With this much ready, no more workers than the frames take. After a jump nothing is
// ready: filling it all up at full speed kept the GPU from its first pictures.
#define NEEDED_WORKERS_SEC 0.3
#define CALM_READY_SEC 0.35
#define CALM_SEC 6.0
// When the subtitles only move up or down, frames that are ready stay good this long,
// and later until their replacement is there.
#define MOVED_SEC 0.25
// Below this the render scale goes down, if frames take too long.
#define RENDER_AHEAD_LOW_SEC 0.25
#define ASYNC_ENABLE_SEC 0.020
#define LATE_AUTO_SYNC_SEC 0.060
#define LATE_AUTO_SEC 0.25
#define MAX_PENDING 32768
#define PENDING_URGENT_MS 100
// More than frames are made ahead, or the last ones have to be made again.
#define FIRST_FRAMES 6          // that have to be there when playback starts
#define PENDING_DUE_MS 2800
// Lines that start up to this much later are taken along.
#define PENDING_BATCH_MS 250
#define PACKED_AHEAD_SEC 1.5

struct render_entry {
    double pts;
    long long ts;
    uint64_t serial;
    unsigned gen; // of the settings it was made with
    bool dep;
    struct sub_bitmaps *bm;
};

struct async_cfg {
    struct mp_osd_res dim;
    int format;
    double scale;
    int storage_w, storage_h;
    bool converted;
    double render_scale;
    unsigned gen;
    bool split;         // Nuvio split: the workers render the soft pass too
    bool nv_on;         // Nuvio engine (sub/nv_engine.c)
    unsigned nv_gen;    // styles/fonts configured anew
    unsigned nv_events; // the track's events flushed
};

#ifdef ASS_PLACEMENTS_API
// Where a frame has its lines that must not overlap, for each renderer of a split.
struct placements {
    double pts;
    unsigned gen;
    bool valid, dep;
    int num[2];
    ASS_Placement *list[2];
};
#endif

struct sub_worker {
    struct sd *sd;
    mp_thread thread;
    ASS_Renderer *renderer;
    ASS_Renderer *renderer_b;   // Nuvio split: the soft pass
    bool split_on;
#ifdef HAVE_NV_ENGINE
    struct nv_engine *nv;
    struct nv_frame nv_frame;
#endif
    struct mp_sub_packer *packer;
    struct sub_bitmap_copy_cache *cache;
    struct async_cfg cfg;
    bool cfg_valid;
    double making;              // the frame it works on, while is_making
    int64_t making_since;
    bool is_making;
#ifdef ASS_PLACEMENTS_API
    struct placements places;   // its own copy
#endif
};

struct pending_chunk {
    char *data;
    int len;
    long long start, duration;
};

struct sd_ass_priv {
    struct ass_library *ass_library;
    struct ass_renderer *ass_renderer;
    struct ass_track *ass_track;
    struct ass_track *shadow_track; // for --sub-ass=no rendering
    bool ass_configured;
    bool moved; // only the vertical position is new
    bool is_converted;
    struct lavc_conv *converter;
    struct sd_filter **filters;
    int num_filters;
    bool clear_once;
    struct mp_sub_packer *packer;
    struct sub_bitmap_copy_cache *copy_cache;
    bstr last_text;
    struct mp_image_params video_params;
    struct mp_image_params last_params;
    struct mp_osd_res osd;
    struct seen_packet *seen_packets;
    int num_seen_packets;
    int *seen_table;
    int seen_table_size;
    bool check_animated;
    bool has_pictures, had_pictures;
    bool had_scene;
    struct sub_bitmap *scene_parts;
    double packed_pts;

    mp_mutex mu;
    mp_cond cv;
    struct sub_worker *workers;
    int num_workers;
    int planned_workers;    // how many workers start: they share the cores
    bool stop;
    int busy;
    int paused;
    bool draining;
    struct pending_chunk *pending;
    int num_pending;
    long long pending_start;
    struct pending_chunk *todo; // lines that a worker adds, while no frame is made
    int num_todo;
    long long todo_start;
    int64_t resume_at;
    size_t stat_queue_bytes;    // most the finished frames took, since the last log
    double stat_user, stat_sys;     // processor time of the workers, and what else their
    long stat_faults, stat_major, stat_frames;  // frames cost, since the last log
    long stat_lost;                 // frames that lost their subtitles in the packer
    struct sub_bitmaps *trash[2 * MAX_QUEUE]; // dropped frames, freed by the workers
    int num_trash;
    unsigned epoch;
    struct async_cfg cfg;
    bool cfg_valid;
    double req_pts;
    int64_t req_time;
    // Only for the thread that draws: the next frames, taken ahead of time. A worker that
    // holds `mu` may be without a core for 40 ms, as everything else goes before it.
    struct render_entry own[2];
    bool todo_open;             // handed to a worker, and not known to be done
    int stat_own;
    struct render_entry still[8]; // of the pictures from before a jump that are still drawn
    int num_still;
#ifdef ASS_PLACEMENTS_API
    struct placements places[8]; // of the frames made last
#endif
    bool prepared;              // req_pts is the first picture after a jump, not drawn yet
    double step;
    double sync_ema;
    double async_ema;
    double async_peak; // the slowest of the last frames, fading
    double sched;
    int64_t calm_next; // when the next frame may be begun while the threads are not to hurry
    double render_scale;
    double applied_scale;
    int64_t scale_changed;
    int stat_hits, stat_misses;
    // hits split by kind: the frame for this time, an older one, the last
    // frame drawn now (held); and the slowest frame drawn now.
    int stat_exact, stat_late, stat_held;
    int asked;                  // pictures since a jump
    int stat_near;              // on time, but made for the picture before or after
    double stat_sync_max;
    int64_t stat_time;
    uint64_t serial;
    struct render_entry queue[MAX_QUEUE];
    int num_queue;
    int last_kind;
    uint64_t last_val;
    struct sub_bitmaps *hold;
    bool hold_valid;
    double hold_pts;
#ifdef ASS_NV_SPLIT
    // Nuvio "Optimized" subtitles (MPV_NV_ASS_SPLIT=0 turns it off): the sharp
    // pass on ass_renderer at the OSD size, the soft pass (blurred borders,
    // glows, drawings) on ass_renderer_b at half size, drawn 2x. Off: one
    // renderer, as stock.
    struct ass_renderer *ass_renderer_b;
    bool nv_split;
    bool nv_split_off; // BGRA output asked: back to one pass on ass_renderer
#endif
#ifdef HAVE_NV_ENGINE
    // Nuvio's engine (sub/nv_engine.c): the snapshot of the lines on screen
    // and the moving-sign cache, shared with the render-ahead workers.
    // MPV_NV_ENGINE=0 turns it off; MPV_NV_PHASES: sub-pixel steps of a
    // moving sign (8 = libass's own, exact); MPV_NV_SIGN_CACHE_MB.
    bool nv_engine_on;
    int nv_phases;
    struct nv_rigid_cache *nv_cache;
    struct nv_engine *nv_main;
    struct nv_frame nv_frame;
    bool nv_last;
    int64_t nv_stat_time;
#endif
    unsigned nv_gen, nv_events;
};

#ifdef ASS_NV_SPLIT
#define NV_SPLIT_K 2
#endif

#ifdef HAVE_NV_ENGINE
// sdim: the OSD size the renderers were configured with (render scale in).
static struct nv_layout nv_layout_for(int phases, const struct mp_osd_res *sdim,
                                      bool split, double par, int storage_w,
                                      int storage_h, unsigned gen, unsigned events)
{
    uint64_t k = UINT64_C(1469598103934665603);
    uint64_t parts[] = {(uint64_t)llrint(par * 1e6), storage_w, storage_h, gen};
    for (int i = 0; i < MP_ARRAY_SIZE(parts); i++)
        k = (k ^ parts[i]) * UINT64_C(1099511628211);
    return (struct nv_layout){
        .w = sdim->w, .h = sdim->h,
        .ml = sdim->ml, .mt = sdim->mt, .mr = sdim->mr, .mb = sdim->mb,
        .k = split ? NV_SPLIT_K : 1,
        .phases = phases,
        .key = k,
        .events_gen = events,
    };
}
#endif

struct seen_packet {
    int64_t sig;
    double pts;
    int animated; // -1 is unknown
};

#undef OPT_BASE_STRUCT
#define OPT_BASE_STRUCT struct mp_sub_filter_opts

const struct m_sub_options mp_sub_filter_opts = {
    .opts = (const struct m_option[]){
        {"sdh", OPT_BOOL(sub_filter_SDH)},
        {"sdh-harder", OPT_BOOL(sub_filter_SDH_harder)},
        {"sdh-enclosures", OPT_STRINGLIST(sub_filter_SDH_enclosures)},
        {"regex-enable", OPT_BOOL(rf_enable)},
        {"regex-plain", OPT_BOOL(rf_plain)},
        {"regex", OPT_STRINGLIST(rf_items)},
        {"jsre", OPT_STRINGLIST(jsre_items)},
        {"regex-warn", OPT_BOOL(rf_warn)},
        {0}
    },
    .size = sizeof(OPT_BASE_STRUCT),
    .defaults = &(OPT_BASE_STRUCT){
        .sub_filter_SDH_enclosures = (char *[]) {
            "()",
            "[]",
            "\uFF08\uFF09",
            NULL
        },
        .rf_enable = true,
    },
    .change_flags = UPDATE_SUB_FILT,
};

static void mangle_colors(struct sd *sd, struct sub_bitmaps *parts);
static void tune_colors(struct sd *sd, struct sub_bitmaps *parts);
static void async_pause(struct sd *sd);
static void async_resume(struct sd *sd);
static void sync_events(struct sd *sd, long long until);
static void workers_stop(struct sd *sd);
static void fill_plaintext(struct sd *sd, double pts);

static const struct sd_filter_functions *const filters[] = {
    // Note: list order defines filter order.
    &sd_filter_sdh,
#if HAVE_POSIX
    &sd_filter_regex,
#endif
#if HAVE_JAVASCRIPT
    &sd_filter_jsre,
#endif
    NULL,
};

// Add default styles, if the track does not have any styles yet.
// Apply style overrides if the user provides any.
static void mp_ass_add_default_styles(struct sd *sd, ASS_Track *track, struct mp_subtitle_opts *opts,
                                      struct mp_subtitle_shared_opts *shared_opts)
{
    if (opts->ass_styles_file && shared_opts->ass_style_override[sd->order]) {
        char *file = mp_get_user_path(NULL, sd->global, opts->ass_styles_file);
        ass_read_styles(track, file, NULL);
        talloc_free(file);
    }

    if (track->n_styles == 0) {
        if (!track->PlayResY) {
            track->PlayResX = MP_ASS_FONT_PLAYRESX;
            track->PlayResY = MP_ASS_FONT_PLAYRESY;
        }
        track->Kerning = true;
        int sid = ass_alloc_style(track);
        track->default_style = sid;
        ASS_Style *style = track->styles + sid;
        style->Name = strdup("Default");
        mp_ass_set_style(style, track->PlayResY, opts->sub_style);
    }

    if (shared_opts->ass_style_override[sd->order])
        ass_process_force_style(track);
}

static const char *const font_mimetypes[] = {
    "application/x-truetype-font",
    "application/vnd.ms-opentype",
    "application/x-font-otf",
    "application/x-font-ttf",
    "application/x-font", // probably incorrect
    "application/font-sfnt",
    "font/collection",
    "font/otf",
    "font/sfnt",
    "font/ttf",
    NULL
};

static const char *const font_exts[] = {".ttf", ".ttc", ".otf", ".otc", NULL};

static bool attachment_is_font(struct mp_log *log, struct demux_attachment *f)
{
    if (!f->name || !f->type || !f->data || !f->data_size)
        return false;
    for (int n = 0; font_mimetypes[n]; n++) {
        if (strcmp(font_mimetypes[n], f->type) == 0)
            return true;
    }
    // fallback: match against file extension
    char *ext = strlen(f->name) > 4 ? f->name + strlen(f->name) - 4 : "";
    for (int n = 0; font_exts[n]; n++) {
        if (strcasecmp(ext, font_exts[n]) == 0) {
            mp_warn(log, "Loading font attachment '%s' with MIME type %s. "
                    "Assuming this is a broken Matroska file, which was "
                    "muxed without setting a correct font MIME type.\n",
                    f->name, f->type);
            return true;
        }
    }
    return false;
}

static void add_subtitle_fonts(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;
    struct mp_subtitle_opts *opts = sd->opts;
    if (!opts->ass_enabled || !opts->use_embedded_fonts || !sd->attachments)
        return;
    for (int i = 0; i < sd->attachments->num_entries; i++) {
        struct demux_attachment *f = &sd->attachments->entries[i];
        if (!attachment_is_font(sd->log, f))
            continue;
#ifdef ASS_NV_API_FONT_BORROWED
        // sd->attachments goes after this decoder.
        ass_add_font_borrowed(ctx->ass_library, f->name, f->data, f->data_size);
#else
        ass_add_font(ctx->ass_library, f->name, f->data, f->data_size);
#endif
    }
}

static void filters_destroy(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;

    for (int n = 0; n < ctx->num_filters; n++) {
        struct sd_filter *ft = ctx->filters[n];
        if (ft->driver->uninit)
            ft->driver->uninit(ft);
        talloc_free(ft);
    }
    ctx->num_filters = 0;
}

static void filters_init(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;

    filters_destroy(sd);

    for (int n = 0; filters[n]; n++) {
        struct sd_filter *ft = talloc_ptrtype(ctx, ft);
        *ft = (struct sd_filter){
            .global = sd->global,
            .log = sd->log,
            .packet_pool = demux_packet_pool_get(sd->global),
            .opts = mp_get_config_group(ft, sd->global, &mp_sub_filter_opts),
            .driver = filters[n],
            .codec = "ass",
            .event_format = talloc_strdup(ft, ctx->ass_track->event_format),
        };
        if (ft->driver->init(ft)) {
            MP_TARRAY_APPEND(ctx, ctx->filters, ctx->num_filters, ft);
        } else {
            talloc_free(ft);
        }
    }
}

static void set_frame_threads(ASS_Renderer *renderer, struct sd *sd, bool main)
{
#if HAVE_ASS_THREADS
    struct sd_ass_priv *ctx = sd->priv;
    int n = sd->opts->ass_frame_threads;
    if (n < 0) {
        int cpus = 1;
#if HAVE_POSIX && defined(_SC_NPROCESSORS_ONLN)
        cpus = sysconf(_SC_NPROCESSORS_ONLN);
#endif
        // The render-ahead workers share the cores: one gets them all (as
        // libass's own automatic pool), three get one thread each.
        n = main ? MPCLAMP(cpus, 1, 4)
                 : MPCLAMP(cpus / MPMAX(ctx->planned_workers, 1), 1, 4);
    }
    ass_set_threads(renderer, n);
#endif
}

static const double render_scales[] = {1.0, 0.75, 0.5, 0.35};

static struct mp_osd_res scale_dim(struct mp_osd_res dim, double s)
{
    if (s >= 1.0)
        return dim;
    dim.w = MPMAX(1, lrint(dim.w * s));
    dim.h = MPMAX(1, lrint(dim.h * s));
    dim.mt = lrint(dim.mt * s);
    dim.mb = lrint(dim.mb * s);
    dim.ml = lrint(dim.ml * s);
    dim.mr = lrint(dim.mr * s);
    return dim;
}

static void upscale_parts(struct sub_bitmaps *bm, double s)
{
    if (!bm || s >= 1.0)
        return;
    for (int n = 0; n < bm->num_parts; n++) {
        struct sub_bitmap *b = &bm->parts[n];
        // dw/dh, not w/h: the Nuvio split's soft parts are already drawn
        // NV_SPLIT_K times their bitmap size.
        // Rounded the same way on both sides, so the blocks of a sparse image
        // still meet: no gap, and no line that is drawn twice.
        int x0 = lrint(b->x / s);
        int y0 = lrint(b->y / s);
        int x1 = MPMAX(lrint((b->x + b->dw) / s), x0 + 1);
        int y1 = MPMAX(lrint((b->y + b->dh) / s), y0 + 1);
        b->x = x0;
        b->y = y0;
        b->dw = x1 - x0;
        b->dh = y1 - y0;
    }
}

static void adapt_render_scale(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;
    double floor_scale = sd->opts->ass_min_render_scale;
    int64_t now = mp_time_ns();

    mp_mutex_lock(&ctx->mu);
    double cost = ctx->num_workers && ctx->async_ema > 0
                  ? ctx->async_ema / ctx->num_workers : ctx->sync_ema;
    int cur = 0;
    while (cur < MP_ARRAY_SIZE(render_scales) - 1 && render_scales[cur] > ctx->render_scale + 1e-6)
        cur++;
    int next = cur;
    double dwell = (now - ctx->scale_changed) / 1e9;
    // Expensive frames do no harm while enough of them are ready.
    double ahead = 0;
    for (int n = 0; n < ctx->num_queue; n++)
        ahead = MPMAX(ahead, ctx->queue[n].pts - ctx->req_pts);
    if (cost > 0.85 * ctx->step && dwell > 0.7 && ahead < RENDER_AHEAD_LOW_SEC) {
        if (cur + 1 < MP_ARRAY_SIZE(render_scales) && render_scales[cur + 1] >= floor_scale - 1e-6)
            next = cur + 1;
    } else if (cur > 0 && dwell > 1.5) {
        double r = render_scales[cur - 1] / render_scales[cur];
        if (cost * r * r < 0.55 * ctx->step)
            next = cur - 1;
    }
    if (next != cur) {
        double r = render_scales[next] / render_scales[cur];
        ctx->render_scale = render_scales[next];
        ctx->scale_changed = now;
        ctx->sync_ema *= r * r;
        ctx->async_ema *= r * r;
        MP_INFO(sd, "subtitle render scale %.2f (cost %.1f ms, frame %.1f ms, %.2f s ahead)\n",
                ctx->render_scale, cost * 1000, ctx->step * 1000, ahead);
    }
    mp_mutex_unlock(&ctx->mu);
}

static void enable_output(struct sd *sd, bool enable)
{
    struct sd_ass_priv *ctx = sd->priv;
    if (enable == !!ctx->ass_renderer)
        return;
    if (ctx->ass_renderer) {
        workers_stop(sd);
        ass_renderer_done(ctx->ass_renderer);
        ctx->ass_renderer = NULL;
#ifdef ASS_NV_SPLIT
        if (ctx->ass_renderer_b) {
            ass_renderer_done(ctx->ass_renderer_b);
            ctx->ass_renderer_b = NULL;
        }
#endif
    } else {
        ctx->ass_renderer = ass_renderer_init(ctx->ass_library);
        set_frame_threads(ctx->ass_renderer, sd, true);
#if HAVE_ASS_PICTURES
        ass_set_pictures(ctx->ass_renderer, 1);
#endif

        mp_ass_configure_fonts(ctx->ass_renderer, sd->opts->sub_style,
                               sd->global, sd->log);
#ifdef ASS_NV_SPLIT
        if (ctx->nv_split) {
            ctx->ass_renderer_b = ass_renderer_init(ctx->ass_library);
            if (ctx->ass_renderer_b) {
                mp_ass_configure_fonts(ctx->ass_renderer_b, sd->opts->sub_style,
                                       sd->global, sd->log);
                ass_nv_set_split(ctx->ass_renderer, 1, 0);
                ass_nv_set_split(ctx->ass_renderer_b, 2, 1);
                ctx->nv_split_off = false;
#ifdef ASS_NV_API_OUTLINE_LOD
                // Nuvio's own engine, fixed since its logs 5-6: outlines
                // simplified to 1/8 px (rough fonts were rasterized from
                // ~2000 sub-pixel points per glyph every animated frame).
                // Optimized only: Full stays libass as mpvNova runs it.
                ass_nv_set_outline_lod(ctx->ass_renderer, 8);
                ass_nv_set_outline_lod(ctx->ass_renderer_b, 8);
#endif
                MP_INFO(sd, "libass split render: sharp pass 100%%, soft pass %d%%, "
                        "outlines 1/8 px\n", 100 / NV_SPLIT_K);
            }
        }
#endif
    }
}

static void assobjects_init(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;
    struct mp_subtitle_opts *opts = sd->opts;
    struct mp_subtitle_shared_opts *shared_opts = sd->shared_opts;

    ctx->ass_library = mp_ass_init(sd->global, sd->opts->sub_style, sd->log);
    ass_set_extract_fonts(ctx->ass_library, opts->use_embedded_fonts);

    add_subtitle_fonts(sd);

    if (shared_opts->ass_style_override[sd->order])
        ass_set_style_overrides(ctx->ass_library, opts->ass_style_override_list);

    ctx->ass_track = ass_new_track(ctx->ass_library);
    ctx->ass_track->track_type = TRACK_TYPE_ASS;

    ctx->shadow_track = ass_new_track(ctx->ass_library);
    ctx->shadow_track->PlayResX = MP_ASS_FONT_PLAYRESX;
    ctx->shadow_track->PlayResY = MP_ASS_FONT_PLAYRESY;
    mp_ass_add_default_styles(sd, ctx->shadow_track, opts, shared_opts);

    char *extradata = sd->codec->extradata;
    int extradata_size = sd->codec->extradata_size;
    if (ctx->converter) {
        extradata = lavc_conv_get_extradata(ctx->converter);
        extradata_size = extradata ? strlen(extradata) : 0;
    }
    if (extradata)
        ass_process_codec_private(ctx->ass_track, extradata, extradata_size);

    mp_ass_add_default_styles(sd, ctx->ass_track, opts, shared_opts);

#if LIBASS_VERSION >= 0x01302000
    ass_set_check_readorder(ctx->ass_track, sd->opts->sub_clear_on_seek ? 0 : 1);
#endif

#if LIBASS_VERSION >= 0x01703010
    ass_configure_prune(ctx->ass_track, sd->opts->ass_prune_delay * 1000.0);
#endif

#ifdef ASS_NV_SPLIT
    // On by default, with mpvNova's edge mode 1, as in the Nuvio Tizen app;
    // MPV_NV_ASS_SPLIT=0 and LIBASS_EXPERIMENTAL_EDGES=0 turn them off.
    const char *split = getenv("MPV_NV_ASS_SPLIT");
    ctx->nv_split = !split || strcmp(split, "0");
    setenv("LIBASS_EXPERIMENTAL_EDGES", "1", 0);
#endif
#ifdef HAVE_NV_ENGINE
    const char *eng = getenv("MPV_NV_ENGINE");
    const char *phases = getenv("MPV_NV_PHASES");
    const char *cache_mb = getenv("MPV_NV_SIGN_CACHE_MB");
    ctx->nv_engine_on = !eng || strcmp(eng, "0");
    ctx->nv_phases = phases ? MPCLAMP(atoi(phases), 1, 8) : 8;
    int sign_mb = cache_mb ? MPCLAMP(atoi(cache_mb), 8, 512) : 64;
    if (ctx->nv_engine_on)
        ctx->nv_cache = nv_rigid_cache_create((size_t)sign_mb << 20);
    ctx->nv_engine_on = !!ctx->nv_cache;
    MP_INFO(sd, "Nuvio subtitle engine: %s (moving signs in 1/%d px steps, "
            "sign cache %d MB)\n", ctx->nv_engine_on ? "on" : "off",
            ctx->nv_phases, sign_mb);
#endif
    enable_output(sd, true);
    ass_set_cache_limits(ctx->ass_renderer, sd->opts->sub_glyph_limit, sd->opts->sub_bitmap_max_size);
#ifdef ASS_NV_SPLIT
    if (ctx->ass_renderer_b) {
        // Optimized: Nuvio's own engine's bitmap caches, 96 MB sharp + 64 MB
        // soft, unless set by hand (libass's default is larger, per renderer:
        // a busy sign scene took mpv from 500 to 620 MB on a 1.7 GB TV).
        int mb = sd->opts->sub_bitmap_max_size;
        ass_set_cache_limits(ctx->ass_renderer, sd->opts->sub_glyph_limit, mb ? mb : 96);
        ass_set_cache_limits(ctx->ass_renderer_b, sd->opts->sub_glyph_limit, mb ? mb : 64);
    }
#endif
}

static void assobjects_destroy(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;

    workers_stop(sd);
#ifdef HAVE_NV_ENGINE
    nv_frame_free(&ctx->nv_frame);
    nv_engine_destroy(ctx->nv_main);
    ctx->nv_main = NULL;
    nv_rigid_cache_destroy(ctx->nv_cache);
    ctx->nv_cache = NULL;
#endif
    ass_free_track(ctx->ass_track);
    ass_free_track(ctx->shadow_track);
    enable_output(sd, false);
    ass_library_done(ctx->ass_library);
}

static int init(struct sd *sd)
{
    struct sd_ass_priv *ctx = talloc_zero(sd, struct sd_ass_priv);
    sd->priv = ctx;
    mp_mutex_init(&ctx->mu);
    mp_cond_init(&ctx->cv);
    ctx->step = 1.0 / 24;
    ctx->packed_pts = MP_NOPTS_VALUE;
    ctx->render_scale = 1.0;

    // Note: accept "null" as alias for "ass", so EDL delay_open subtitle
    //       streams work.
    if (strcmp(sd->codec->codec, "ass") != 0 &&
        strcmp(sd->codec->codec, "null") != 0)
    {
        ctx->is_converted = true;
        ctx->converter = lavc_conv_create(sd);
        if (!ctx->converter)
            return -1;
    }

    assobjects_init(sd);
    filters_init(sd);

    ctx->packer = mp_sub_packer_alloc(ctx);

    // Subtitles does not have any profile value, so put the converted type as a profile.
    const char *_Atomic *desc = ctx->converter ? &sd->codec->codec_profile : &sd->codec->codec_desc;
    switch (ctx->ass_track->track_type) {
    case TRACK_TYPE_ASS:
        *desc = "Advanced Sub Station Alpha";
        break;
    case TRACK_TYPE_SSA:
        *desc = "Sub Station Alpha";
        break;
    }

    return 0;
}

// Check if subtitle has events that would cause it to be animated inside {}
static bool is_animated(const char *str)
{
    const char *begin = str;
    while ((str = strchr(str, '{'))) {
        if (str++ > begin && str[-2] == '\\')
            continue;

        const char *end = strchr(str, '}');
        if (!end)
            return false;

        while ((str = memchr(str, '\\', end - str))) {
            while (str[0] == '\\')
                ++str;
            while (str[0] == ' ' || str[0] == '\t')
                ++str;
            if (str[0] == 'k' || str[0] == 'K' || str[0] == 't' ||
                (str[0] == 'f' && str[1] == 'a' && str[2] == 'd') ||
                (str[0] == 'm' && str[1] == 'o' && str[2] == 'v' && str[3] == 'e'))
            {
                return true;
            }
        }

        str = end + 1;
    }

    return false;
}

static bool can_defer(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;
    return ctx->num_workers && !ctx->converter && !ctx->check_animated;
}

static void defer_chunk(struct sd *sd, struct demux_packet *pkt)
{
    struct sd_ass_priv *ctx = sd->priv;
    struct pending_chunk chunk = {
        .data = talloc_memdup(NULL, pkt->buffer, pkt->len), // a worker may free it
        .len = pkt->len,
        .start = floor(pkt->pts * 1000 + 1e-6),
        .duration = floor(pkt->duration * 1000 + 1e-6),
    };
    if (!ctx->num_pending || chunk.start < ctx->pending_start)
        ctx->pending_start = chunk.start;
    MP_TARRAY_APPEND(ctx, ctx->pending, ctx->num_pending, chunk);
}

// Lines that start after `until` keep waiting: they are read as far ahead as the
// demuxer has them, and thousands at once hold up the picture they are added for.
static void apply_todo(struct sd_ass_priv *ctx)
{
    for (int n = 0; n < ctx->num_todo; n++) {
        struct pending_chunk *c = &ctx->todo[n];
        ass_process_chunk(ctx->ass_track, c->data, c->len, c->start, c->duration);
        talloc_free(c->data);
    }
}

static void apply_pending(struct sd *sd, long long until)
{
    struct sd_ass_priv *ctx = sd->priv;
    int left = 0;
    apply_todo(ctx);
    ctx->num_todo = 0;
    for (int n = 0; n < ctx->num_pending; n++) {
        struct pending_chunk *c = &ctx->pending[n];
        if (c->start > until) {
            if (!left || c->start < ctx->pending_start)
                ctx->pending_start = c->start;
            ctx->pending[left++] = *c;
            continue;
        }
        ass_process_chunk(ctx->ass_track, c->data, c->len, c->start, c->duration);
        talloc_free(c->data);
    }
    ctx->num_pending = left;
    ctx->draining = false;
}

static bool has_effect(bstr chunk)
{
    for (int n = 0; n < 7; n++) {
        int comma = bstrchr(chunk, ',');
        if (comma < 0)
            return false;
        chunk = bstr_cut(chunk, comma + 1);
    }
    return chunk.len && chunk.start[0] != ',';
}

// Note: pkt is not necessarily a fully valid refcounted packet.
static void filter_and_add(struct sd *sd, struct demux_packet *pkt)
{
    struct sd_ass_priv *ctx = sd->priv;
    struct demux_packet *orig_pkt = pkt;
    ASS_Track *track = ctx->ass_track;
    int old_n_events = track->n_events;

    for (int n = 0; n < ctx->num_filters; n++) {
        struct sd_filter *ft = ctx->filters[n];
        struct demux_packet *npkt = ft->driver->filter(ft, pkt);
        if (pkt != npkt && pkt != orig_pkt)
            talloc_free(pkt);
        pkt = npkt;
        if (!pkt)
            return;
    }

    bool deferred = can_defer(sd);
    bool effect = false;
    if (deferred) {
        effect = has_effect((bstr){pkt->buffer, pkt->len});
        defer_chunk(sd, pkt);
    } else {
        ass_process_chunk(ctx->ass_track, pkt->buffer, pkt->len,
                          floor(pkt->pts * 1000 + 1e-6),
                          floor(pkt->duration * 1000 + 1e-6));
    }
    if (pkt != orig_pkt)
        talloc_free(pkt);
    // the seen and animated state is kept on the original packet
    pkt = orig_pkt;

    // This bookkeeping only has any practical use for ASS subs
    // over a VO with no video.
    if (deferred) {
        if (!pkt->seen) {
            pkt->animated = effect ? 1 : -1;
            ctx->seen_packets[pkt->seen_pos].animated = pkt->animated;
        } else {
            pkt->animated = ctx->seen_packets[pkt->seen_pos].animated;
        }
    } else if (!ctx->is_converted) {
        if (!pkt->seen) {
            for (int n = track->n_events - 1; n >= 0; n--) {
                if (n + 1 == old_n_events || pkt->animated == 1)
                    break;
                ASS_Event *event = &track->events[n];
                // Might as well mark pkt->animated here with effects if we can.
                pkt->animated = (event->Effect && event->Effect[0]) ? 1 : -1;
                if (ctx->check_animated && pkt->animated != 1)
                    pkt->animated = is_animated(event->Text);
            }
            ctx->seen_packets[pkt->seen_pos].animated = pkt->animated;
        } else {
            if (ctx->check_animated && ctx->seen_packets[pkt->seen_pos].animated == -1) {
                for (int n = track->n_events - 1; n >= 0; n--) {
                    if (n + 1 == old_n_events || pkt->animated == 1)
                        break;
                    ASS_Event *event = &track->events[n];
                    ctx->seen_packets[pkt->seen_pos].animated = is_animated(event->Text);
                    pkt->animated = ctx->seen_packets[pkt->seen_pos].animated;
                }
            } else {
                pkt->animated = ctx->seen_packets[pkt->seen_pos].animated;
            }
        }
    }
}

// 64-bit FNV-1a
static inline uint64_t hash_data(const unsigned char *data, size_t len)
{
    uint64_t hash = 0xcbf29ce484222325; // offset basis
    for (size_t n = 0; n < len; n++)
        hash = (hash ^ data[n]) * 0x100000001b3; // FNV prime
    return hash;
}

// Test if the packet with the given file position and pts was already consumed.
// Return false if the packet is new (and add it to the internal list), and
// return true if it was already seen. Packets without a file position are
// identified by a hash of their contents instead.
static uint32_t seen_hash(int64_t sig, double pts)
{
    uint64_t pts_bits;
    memcpy(&pts_bits, &pts, sizeof(pts_bits));
    uint64_t h = (uint64_t)sig * 0x9E3779B97F4A7C15ull ^
                 pts_bits * 0xC2B2AE3D27D4EB4Full;
    return h >> 32;
}

static void seen_table_grow(struct sd_ass_priv *priv)
{
    int size = priv->seen_table_size ? priv->seen_table_size * 2 : 1024;
    int *table = talloc_zero_array(priv, int, size);
    for (int n = 0; n < priv->num_seen_packets; n++) {
        struct seen_packet *sp = &priv->seen_packets[n];
        uint32_t i = seen_hash(sp->sig, sp->pts) & (size - 1);
        while (table[i])
            i = (i + 1) & (size - 1);
        table[i] = n + 1;
    }
    talloc_free(priv->seen_table);
    priv->seen_table = table;
    priv->seen_table_size = size;
}

static bool check_packet_seen(struct sd *sd, struct demux_packet *packet)
{
    struct sd_ass_priv *priv = sd->priv;
    if ((priv->num_seen_packets + 1) * 2 > priv->seen_table_size)
        seen_table_grow(priv);
    int64_t sig = packet->pos >= 0 ? packet->pos
                                   : hash_data(packet->buffer, packet->len);
    uint32_t mask = priv->seen_table_size - 1;
    uint32_t i = seen_hash(sig, packet->pts) & mask;
    while (priv->seen_table[i]) {
        struct seen_packet *sp = &priv->seen_packets[priv->seen_table[i] - 1];
        if (sp->sig == sig && sp->pts == packet->pts) {
            packet->seen_pos = priv->seen_table[i] - 1;
            return true;
        }
        i = (i + 1) & mask;
    }
    packet->seen_pos = priv->num_seen_packets;
    MP_TARRAY_APPEND(priv, priv->seen_packets, priv->num_seen_packets,
                     (struct seen_packet){sig, packet->pts, -1});
    priv->seen_table[i] = priv->num_seen_packets;
    return false;
}

#define UNKNOWN_DURATION (INT_MAX / 1000)

static bool decode_packed(struct sd *sd, struct demux_packet *packet)
{
#if HAVE_ASS_PICTURES
    struct sd_ass_priv *ctx = sd->priv;
    if (ctx->converter || ctx->num_filters)
        return false;
    if (!ctx->has_pictures) {
        workers_stop(sd);
        ctx->has_pictures = true;
    }
    if (!ass_process_packed_chunk(ctx->ass_track, packet->buffer, packet->len,
                                  floor(packet->pts * 1000 + 1e-6),
                                  floor(packet->duration * 1000 + 1e-6)))
        return false;
    ctx->packed_pts = packet->pts;
    packet->animated = -1;
    return true;
#else
    return false;
#endif
}

static void decode_inner(struct sd *sd, struct demux_packet *packet)
{
    struct sd_ass_priv *ctx = sd->priv;
    ASS_Track *track = ctx->ass_track;

    packet->sub_duration = packet->duration;

    if (packet->is_packed) {
        if (decode_packed(sd, packet))
            return;
        bstr data = demux_packet_inflate(NULL, packet);
        struct demux_packet full = {
            .pts = packet->pts, .duration = packet->duration, .pos = packet->pos,
            .buffer = data.start, .len = data.len,
        };
        full.seen = check_packet_seen(sd, &full);
        if (data.len)
            filter_and_add(sd, &full);
        packet->animated = full.animated;
        packet->seen = full.seen;
        packet->seen_pos = full.seen_pos;
        talloc_free(data.start);
        return;
    }

    if (ctx->converter) {
        if (!sd->opts->sub_clear_on_seek && check_packet_seen(sd, packet))
            return;

        double sub_pts = 0;
        double sub_duration = 0;
        char **r = lavc_conv_decode(ctx->converter, packet, &sub_pts,
                                    &sub_duration);
        if (sd->opts->sub_stretch_durations ||
            packet->duration < 0 || sub_duration == UINT32_MAX) {
            MP_VERBOSE(sd, "Subtitle with unknown duration.\n");
            sub_duration = UNKNOWN_DURATION;
        }

        for (int n = 0; r && r[n]; n++) {
            struct demux_packet pkt2 = {
                .pts = sub_pts,
                .duration = sub_duration,
                .buffer = r[n],
                .len = strlen(r[n]),
            };
            filter_and_add(sd, &pkt2);
        }
        for (int n = track->n_events - 1; n >= 0; n--) {
            if (track->events[track->n_events - 1].Start == track->events[n].Start)
                continue;
            if (track->events[n].Duration == UNKNOWN_DURATION * 1000) {
                if (track->events[n].Start < track->events[n + 1].Start) {
                    track->events[n].Duration = track->events[n + 1].Start -
                                                track->events[n].Start;
                } else if (track->events[n].Start == track->events[n + 1].Start) {
                    track->events[n].Duration = track->events[n + 1].Duration;
                }
            }
            if (n > 0 && track->events[n].Start != track->events[n - 1].Start)
                break;
        }
    } else {
        // Note that for this packet format, libass has an internal mechanism
        // for discarding duplicate (already seen) packets but we check this
        // anyways for our purposes for ASS subtitles.
        packet->seen = check_packet_seen(sd, packet);
        filter_and_add(sd, packet);
    }
}

static void decode(struct sd *sd, struct demux_packet *packet)
{
    struct sd_ass_priv *ctx = sd->priv;
    if (can_defer(sd)) {
        decode_inner(sd, packet);
        if (ctx->num_pending >= MAX_PENDING)
            sync_events(sd, LLONG_MAX);
        return;
    }
    async_pause(sd);
    decode_inner(sd, packet);
    async_resume(sd);
}

// Calculate the height used for scaling subtitle text size so --sub-scale-with-window
// can undo this scale and use frame size instead. The algorithm used is the following:
// - If use_margins is disabled, the text is scaled with the visual size of the video.
// - If use_margins is enabled, the text is scaled with the size of the video
//   as if the video is resized to "fit" the size of the frame.
static float get_libass_scale_height(struct mp_osd_res *dim, bool use_margins)
{
    float vidw = dim->w - (dim->ml + dim->mr);
    float vidh = dim->h - (dim->mt + dim->mb);
    if (!use_margins || vidw < 1.0)
        return vidh;
    else
        return MPMIN(dim->h, dim->w / vidw * vidh);
}

// k: frame size of `priv` relative to `dim` (1, or 1/NV_SPLIT_K for the Nuvio
// soft pass). Only the main renderer changes the track itself.
static void configure_ass(struct sd *sd, struct mp_osd_res *dim,
                          bool converted, ASS_Track *track, ASS_Renderer *priv,
                          double k)
{
    struct mp_subtitle_opts *opts = sd->opts;
    struct mp_subtitle_shared_opts *shared_opts = sd->shared_opts;
    struct sd_ass_priv *ctx = sd->priv;
    bool main = priv == ctx->ass_renderer;

    if (k == 1) {
        ass_set_frame_size(priv, dim->w, dim->h);
        ass_set_margins(priv, dim->mt, dim->mb, dim->ml, dim->mr);
    } else {
        ass_set_frame_size(priv, lrint(dim->w * k), lrint(dim->h * k));
        ass_set_margins(priv, lrint(dim->mt * k), lrint(dim->mb * k),
                        lrint(dim->ml * k), lrint(dim->mr * k));
    }

    bool set_use_margins = false;
    float set_sub_pos = 0.0f;
    float set_line_spacing = 0;
    float set_font_scale = 1;
    int set_hinting = 0;
    bool set_scale_with_window = false;
    bool set_scale_by_window = true;
    bool total_override = false;

    // With forced overrides, apply the --sub-* specific options
    if (converted || shared_opts->ass_style_override[sd->order] == ASS_STYLE_OVERRIDE_FORCE) {
        set_scale_with_window = opts->sub_scale_with_window;
        set_use_margins = opts->sub_use_margins;
        set_scale_by_window = opts->sub_scale_by_window;
        total_override = true;
    } else {
        set_scale_with_window = opts->ass_scale_with_window;
        set_use_margins = opts->ass_use_margins;
    }
    if (converted || shared_opts->ass_style_override[sd->order]) {
        set_sub_pos = 100.0f - shared_opts->sub_pos[sd->order];
        set_line_spacing = opts->sub_line_spacing;
        set_hinting = opts->sub_hinting;
    }
    if (total_override || shared_opts->ass_style_override[sd->order] == ASS_STYLE_OVERRIDE_SCALE) {
        set_font_scale = shared_opts->sub_scale[sd->order];
    }
    if (set_scale_with_window) {
        set_font_scale *= dim->h / MPMAX(get_libass_scale_height(dim, set_use_margins), 1);
    }
    if (!set_scale_by_window) {
        double factor = dim->h / 720.0;
        if (factor != 0.0)
            set_font_scale /= factor;
    }
    ass_set_use_margins(priv, set_use_margins);
    ass_set_line_position(priv, set_sub_pos);
    ass_set_shaper(priv, opts->sub_shaper);
#if HAVE_ASS_FAST
    ass_set_fast(priv, opts->ass_fast);
#endif
    int set_force_flags = 0;
    if (total_override) {
        set_force_flags |= ASS_OVERRIDE_BIT_FONT_NAME
                            | ASS_OVERRIDE_BIT_FONT_SIZE_FIELDS
                            | ASS_OVERRIDE_BIT_COLORS
                            | ASS_OVERRIDE_BIT_BORDER;
        if (!opts->sub_scale_signs)
            set_force_flags |= ASS_OVERRIDE_BIT_SELECTIVE_FONT_SCALE;
#if LIBASS_VERSION >= 0x01703020
        set_force_flags |= ASS_OVERRIDE_BIT_BLUR;
#endif
    }
    if (shared_opts->ass_style_override[sd->order] == ASS_STYLE_OVERRIDE_SCALE &&
        !opts->sub_scale_signs)
        set_force_flags |= ASS_OVERRIDE_BIT_SELECTIVE_FONT_SCALE;
    if (converted)
        set_force_flags |= ASS_OVERRIDE_BIT_ALIGNMENT;
#if LIBASS_VERSION >= 0x01306000
    if ((converted || shared_opts->ass_style_override[sd->order]) && opts->ass_justify)
        set_force_flags |= ASS_OVERRIDE_BIT_JUSTIFY;
#endif
    ass_set_selective_style_override_enabled(priv, set_force_flags);
    ASS_Style style = {0};
    mp_ass_set_style(&style, MP_ASS_FONT_PLAYRESY, opts->sub_style);
    ass_set_selective_style_override(priv, &style);
    free(style.FontName);
    if (main && converted && track->default_style < track->n_styles) {
        mp_ass_set_style(track->styles + track->default_style,
                         track->PlayResY, opts->sub_style);
    }
    ass_set_font_scale(priv, set_font_scale);
    ass_set_hinting(priv, set_hinting);
    ass_set_line_spacing(priv, set_line_spacing * k);
#if LIBASS_VERSION >= 0x01600010
    if (main && converted) {
        ass_track_set_feature(track, ASS_FEATURE_WRAP_UNICODE, 1);
        if (!opts->sub_vsfilter_bidi_compat) {
            for (int n = 0; n < track->n_styles; n++) {
                track->styles[n].Encoding = -1;
            }
            ass_track_set_feature(track, ASS_FEATURE_BIDI_BRACKETS, 1);
            ass_track_set_feature(track, ASS_FEATURE_WHOLE_TEXT_LAYOUT, 1);
        }
    }
#endif
    if (main && converted) {
        bool override_playres = true;
        char **ass_style_override_list = opts->ass_style_override_list;
        for (int i = 0; ass_style_override_list && ass_style_override_list[i]; i++) {
            if (bstr_find0(bstr0(ass_style_override_list[i]), "PlayResX") >= 0)
                override_playres = false;
        }

        // srt to ass conversion from ffmpeg has fixed PlayResX of 384 with an
        // aspect of 4:3. Starting with libass f08f8ea5 (pre 0.17) PlayResX
        // affects shadow and border widths, among others, so to render borders
        // and shadows correctly, we adjust PlayResX according to the DAR.
        // But PlayResX also affects margins, so we adjust those too.
        // This should ensure basic srt-to-ass ffmpeg conversion has correct
        // borders, but there could be other issues with some srt extensions
        // and/or different source formats which would be exposed over time.
        // Make these adjustments only if the user didn't set PlayResX.
        if (override_playres) {
            int vidw = dim->w - (dim->ml + dim->mr);
            int vidh = dim->h - (dim->mt + dim->mb);
            track->PlayResX = track->PlayResY * (double)vidw / MPMAX(vidh, 1);
            // ffmpeg and mpv use a default PlayResX of 384 when it is not known,
            // this comes from VSFilter.
            double fix_margins = track->PlayResX / (double)MP_ASS_FONT_PLAYRESX;
            for (int n = 0; n < track->n_styles; n++) {
                track->styles[n].MarginL = lrint(track->styles[n].MarginL * fix_margins);
                track->styles[n].MarginR = lrint(track->styles[n].MarginR * fix_margins);
                track->styles[n].MarginV = lrint(track->styles[n].MarginV * set_font_scale);
            }
        }
    }
}

static bool has_overrides(char *s)
{
    if (!s)
        return false;
    return strstr(s, "\\pos") || strstr(s, "\\move") || strstr(s, "\\clip") ||
           strstr(s, "\\iclip") || strstr(s, "\\org") || strstr(s, "\\p");
}

#define END(ev) ((ev)->Start + (ev)->Duration)

static long long find_timestamp(struct sd *sd, double pts)
{
    struct sd_ass_priv *priv = sd->priv;
    if (pts == MP_NOPTS_VALUE)
        return 0;

    long long ts = floor(pts * 1000 + 1e-6);

    if (!sd->opts->sub_fix_timing ||
        sd->shared_opts->ass_style_override[sd->order] == ASS_STYLE_OVERRIDE_NONE)
        return ts;

    // Try to fix small gaps and overlaps.
    ASS_Track *track = priv->ass_track;
    int threshold = sd->opts->sub_fix_timing_threshold;
    int keep = sd->opts->sub_fix_timing_keep;

    // Find the "current" event.
    ASS_Event *ev[2] = {0};
    int n_ev = 0;
    for (int n = 0; n < track->n_events; n++) {
        ASS_Event *event = &track->events[n];
        if (ts >= event->Start - threshold && ts <= END(event) + threshold) {
            if (n_ev >= MP_ARRAY_SIZE(ev))
                return ts; // multiple overlaps - give up (probably complex subs)
            ev[n_ev++] = event;
        }
    }

    if (n_ev != 2)
        return ts;

    // Simple/minor heuristic against destroying typesetting.
    if (ev[0]->Style != ev[1]->Style || has_overrides(ev[0]->Text) ||
        has_overrides(ev[1]->Text))
        return ts;

    // Sort by start timestamps.
    if (ev[0]->Start > ev[1]->Start)
        MPSWAP(ASS_Event*, ev[0], ev[1]);

    // We want to fix partial overlaps only.
    if (END(ev[0]) >= END(ev[1]))
        return ts;

    if (ev[0]->Duration < keep || ev[1]->Duration < keep)
        return ts;

    // Gap between the events -> move ts to show the end of the first event.
    if (ts >= END(ev[0]) && ts < ev[1]->Start && END(ev[0]) < ev[1]->Start &&
        END(ev[0]) + threshold >= ev[1]->Start)
        return END(ev[0]) - 1;

    // Overlap -> move ts to the (exclusive) end of the first event.
    // Relies on the fact that the ASS_Renderer has no overlap registered, even
    // if there is one. This happens to work because we never render the
    // overlapped state, and libass never resolves a collision.
    if (ts >= ev[1]->Start && ts <= END(ev[0]) && END(ev[0]) > ev[1]->Start &&
        END(ev[0]) <= ev[1]->Start + threshold)
        return END(ev[0]);

    return ts;
}

#undef END

// Freeing a large picture can take long, so not with the lock and not on the drawing
// thread, if there is room.
static void entry_free(struct sd_ass_priv *ctx, struct render_entry *e)
{
    if (e->bm && ctx->num_workers && ctx->num_trash < MP_ARRAY_SIZE(ctx->trash))
        ctx->trash[ctx->num_trash++] = e->bm;
    else
        talloc_free(e->bm);
    *e = (struct render_entry){0};
}

static size_t queue_bytes(struct sd_ass_priv *ctx)
{
    size_t sum = 0;
    for (int n = 0; n < ctx->num_queue; n++) {
        struct sub_bitmaps *bm = ctx->queue[n].bm;
        bool shared = false;    // the same picture as another frame
        for (int k = 0; k < n && bm; k++) {
            struct sub_bitmaps *o = ctx->queue[k].bm;
            shared |= o && o->packed_id == bm->packed_id;
        }
        if (bm && bm->packed && !shared)
            sum += (size_t)abs(bm->packed->stride[0]) * bm->packed->h;
    }
    return sum;
}

static void queue_drop(struct sd_ass_priv *ctx, int n)
{
    entry_free(ctx, &ctx->queue[n]);
    ctx->queue[n] = ctx->queue[--ctx->num_queue];
    ctx->queue[ctx->num_queue] = (struct render_entry){0};
}

static void own_drop(struct sd_ass_priv *ctx, long long from)
{
    for (int n = 0; n < MP_ARRAY_SIZE(ctx->own); n++) {
        if (ctx->own[n].bm && ctx->own[n].ts >= from) {
            talloc_free(ctx->own[n].bm);
            ctx->own[n] = (struct render_entry){0};
        }
    }
}

static struct render_entry *own_find(struct sd_ass_priv *ctx, double pts)
{
    for (int n = 0; n < MP_ARRAY_SIZE(ctx->own); n++) {
        struct render_entry *e = &ctx->own[n];
        if (e->bm && fabs(e->pts - pts) < ctx->step / 4 && e->gen == ctx->cfg.gen)
            return e;
    }
    return NULL;
}

// Copies of the frames for the next pictures; those of pictures that are over go.
static void own_fill(struct sd_ass_priv *ctx, double pts)
{
    for (int n = 0; n < MP_ARRAY_SIZE(ctx->own); n++) {
        struct render_entry *e = &ctx->own[n];
        if (e->bm && (e->pts < pts + ctx->step / 2 || e->pts > pts + ctx->step * 2.5 ||
                      e->gen != ctx->cfg.gen))
        {
            talloc_free(e->bm);
            *e = (struct render_entry){0};
        }
    }
    for (int i = 0; i < ctx->num_queue; i++) {
        struct render_entry *e = &ctx->queue[i];
        if (!e->bm || e->dep || e->gen != ctx->cfg.gen || e->pts < pts + ctx->step / 2 ||
            e->pts > pts + ctx->step * 2.5 || own_find(ctx, e->pts))
            continue;
        for (int n = 0; n < MP_ARRAY_SIZE(ctx->own); n++) {
            if (!ctx->own[n].bm) {
                ctx->own[n] = *e;
                ctx->own[n].bm = sub_bitmaps_copy(&ctx->copy_cache, e->bm);
                break;
            }
        }
    }
}

static struct sub_bitmaps *own_take(struct sd_ass_priv *ctx, struct render_entry *e)
{
    struct sub_bitmaps *res = e->bm;
    res->change_id = ctx->last_kind != 1 || ctx->last_val != e->serial;
    ctx->last_kind = 1;
    ctx->last_val = e->serial;
    ctx->stat_exact++;
    *e = (struct render_entry){0};
    return res;
}

static bool same_cfg(const struct async_cfg *a, const struct async_cfg *b)
{
    return a->format == b->format && osd_res_equals(a->dim, b->dim) && a->scale == b->scale &&
           a->converted == b->converted && a->storage_w == b->storage_w &&
           a->storage_h == b->storage_h && a->split == b->split && a->nv_on == b->nv_on &&
           a->nv_gen == b->nv_gen && a->nv_events == b->nv_events;
}

static void queue_clear(struct sd_ass_priv *ctx)
{
    own_drop(ctx, LLONG_MIN);
    while (ctx->num_queue)
        queue_drop(ctx, ctx->num_queue - 1);
    ctx->sched = 0; // nothing is ready: begin at the picture again
#ifdef ASS_PLACEMENTS_API
    for (int n = 0; n < MP_ARRAY_SIZE(ctx->places); n++)
        ctx->places[n].valid = false;
#endif
    talloc_free(ctx->hold);
    ctx->hold = NULL;
    ctx->hold_valid = false;
}

static void still_drop(struct sd_ass_priv *ctx)
{
    while (ctx->num_still)
        entry_free(ctx, &ctx->still[--ctx->num_still]);
}

static double late_window(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;
    double late = sd->opts->ass_late_frames;
    if (late < 0)
        late = ctx->sync_ema > LATE_AUTO_SYNC_SEC ? LATE_AUTO_SEC : 0;
    return late;
}

static void worker_configure(struct sd *sd, struct sub_worker *w,
                             const struct async_cfg *cfg, ASS_Track *track)
{
    bool split = cfg->split && w->renderer_b;
#ifdef ASS_NV_SPLIT
    if (split != w->split_on) {
        ass_nv_set_split(w->renderer, split ? 1 : 0, 0);
        w->split_on = split;
        w->cfg_valid = false;
    }
#endif
    if (!w->cfg_valid || w->cfg.gen != cfg->gen ||
        !osd_res_equals(w->cfg.dim, cfg->dim) ||
        w->cfg.render_scale != cfg->render_scale)
    {
        struct mp_osd_res dim = scale_dim(cfg->dim, cfg->render_scale);
        configure_ass(sd, &dim, cfg->converted, track, w->renderer, 1);
#ifdef ASS_NV_SPLIT
        if (split)
            configure_ass(sd, &dim, cfg->converted, track, w->renderer_b,
                          1.0 / NV_SPLIT_K);
#endif
    }
    ass_set_pixel_aspect(w->renderer, cfg->scale);
    ass_set_storage_size(w->renderer, cfg->storage_w, cfg->storage_h);
    if (split) {
        ass_set_pixel_aspect(w->renderer_b, cfg->scale);
        ass_set_storage_size(w->renderer_b, cfg->storage_w, cfg->storage_h);
    }
    w->cfg = *cfg;
    w->cfg_valid = true;
}

// The workers render ahead of time. When all of them start at once with a heavy
// scene, the threads that draw and hand over the pictures have to go first. The GPU's driver too:
// it was up to 200 ms late when they took three of the four cores. Not
// while the processor decodes the video: that would leave them too little.
static bool worker_yield(void)
{
#if HAVE_TIZEN_ESPLUS
    return esplus_pictures_playing() &&
           !setpriority(PRIO_PROCESS, 0, 15);
#else
    return false;
#endif
}

static double thread_sec(struct timeval t)
{
    return t.tv_sec + t.tv_usec / 1e6;
}

#ifdef ASS_PLACEMENTS_API
static void copy_places(struct placements *to, const struct placements *from)
{
    struct placements old = *to;
    *to = *from;
    for (int i = 0; i < 2; i++) {
        to->list[i] = old.list[i];
        MP_TARRAY_GROW(NULL, to->list[i], from->num[i]);
        if (from->num[i])
            memcpy(to->list[i], from->list[i], from->num[i] * sizeof(ASS_Placement));
    }
}

// The frame before this one, as far as it is made. ctx->mu is held.
static struct placements *places_before(struct sd_ass_priv *ctx, double pts, unsigned gen)
{
    struct placements *best = NULL;
    for (int n = 0; n < MP_ARRAY_SIZE(ctx->places); n++) {
        struct placements *p = &ctx->places[n];
        if (p->valid && p->gen == gen && p->pts < pts - ctx->step / 2 &&
            p->pts > pts - 0.5 && (!best || p->pts > best->pts))
            best = p;
    }
    return best;
}

// Lines that share the screen are placed in the order in which they came, so such a
// frame needs to know where the one before had them. Waits until all earlier ones are
// made, and gives their places to the renderers. Returns false if nobody wants the
// frame any more; *given: whether there were any.
static bool take_turn(struct sd_ass_priv *ctx, struct sub_worker *w, double pts,
                      unsigned gen, unsigned epoch, ASS_Renderer *rb, bool *given)
{
    *given = false;
    mp_mutex_lock(&ctx->mu);
    while (1) {
        bool wait = false;
        for (int n = 0; n < ctx->num_workers; n++) {
            struct sub_worker *o = &ctx->workers[n];
            wait |= o != w && o->is_making && o->making < pts - ctx->step / 2;
        }
        if (!wait || ctx->epoch != epoch || ctx->paused || ctx->stop)
            break;
        mp_cond_wait(&ctx->cv, &ctx->mu);
    }
    bool wanted = ctx->epoch == epoch && !ctx->paused && !ctx->stop;
    struct placements *p = places_before(ctx, pts, gen);
    if (wanted && p) {
        copy_places(&w->places, p);
        *given = p->num[0] || p->num[1];
    }
    mp_mutex_unlock(&ctx->mu);
    if (*given) {
        ass_set_placements(w->renderer, w->places.list[0], w->places.num[0]);
        if (rb)
            ass_set_placements(rb, w->places.list[1], w->places.num[1]);
    }
    return wanted;
}

static void read_places(struct sub_worker *w, double pts, unsigned gen, bool dep,
                        ASS_Renderer *rb)
{
    struct placements *p = &w->places;
    p->pts = pts;
    p->gen = gen;
    p->dep = dep;
    p->valid = true;
    for (int i = 0; i < 2; i++) {
        ASS_Renderer *r = i ? rb : w->renderer;
        p->num[i] = r ? ass_get_placements(r, NULL, 0) : 0;
        MP_TARRAY_GROW(NULL, p->list[i], p->num[i]);
        if (p->num[i])
            ass_get_placements(r, p->list[i], p->num[i]);
    }
}

// ctx->mu is held.
static void keep_places(struct sd_ass_priv *ctx, struct sub_worker *w)
{
    struct placements *to = &ctx->places[0];
    for (int n = 0; n < MP_ARRAY_SIZE(ctx->places); n++) {
        struct placements *p = &ctx->places[n];
        if (!p->valid || p->gen != w->places.gen ||
            fabs(p->pts - w->places.pts) < ctx->step / 2)
        {
            to = p;
            break;
        }
        if (p->pts < to->pts)
            to = p;
    }
    copy_places(to, &w->places);
}
#endif

static void drop_from(struct sd *sd, long long start);

static MP_THREAD_VOID worker_main(void *arg)
{
    struct sub_worker *w = arg;
    struct sd *sd = w->sd;
    struct sd_ass_priv *ctx = sd->priv;
    mp_thread_set_name("sub/ass");

    w->renderer = ass_renderer_init(ctx->ass_library);
    set_frame_threads(w->renderer, sd, false);
    mp_ass_configure_fonts(w->renderer, sd->opts->sub_style, sd->global, sd->log);
    int bitmaps = sd->opts->sub_bitmap_max_size;
    ass_set_cache_limits(w->renderer, sd->opts->sub_glyph_limit,
                         bitmaps > 0 ? MPMAX(bitmaps / 4, 16) : 16);
#if HAVE_ASS_RENDER_AHEAD
    ass_set_stateless(w->renderer, 1);
#endif
#ifdef ASS_NV_SPLIT
    // The Optimized split here too: a soft-pass renderer of its own (set up
    // as the main one in enable_output). The main thread made ass_renderer_b
    // before the workers started and keeps it until they stop.
    if (ctx->ass_renderer_b && !ctx->nv_split_off) {
        w->renderer_b = ass_renderer_init(ctx->ass_library);
        if (w->renderer_b) {
            mp_ass_configure_fonts(w->renderer_b, sd->opts->sub_style, sd->global, sd->log);
            ass_set_cache_limits(w->renderer_b, sd->opts->sub_glyph_limit,
                                 bitmaps > 0 ? MPMAX(bitmaps / 4, 16) : 24);
#if HAVE_ASS_RENDER_AHEAD
            ass_set_stateless(w->renderer_b, 1);
#endif
            ass_nv_set_split(w->renderer, 1, 0);
            ass_nv_set_split(w->renderer_b, 2, 1);
            w->split_on = true;
#ifdef ASS_NV_API_OUTLINE_LOD
            ass_nv_set_outline_lod(w->renderer, 8);
            ass_nv_set_outline_lod(w->renderer_b, 8);
#endif
        }
    }
#endif
#ifdef HAVE_NV_ENGINE
    if (ctx->nv_cache)
        w->nv = nv_engine_create(ctx->ass_library, ctx->nv_cache);
#endif
    w->packer = mp_sub_packer_alloc(NULL);

    bool yields = false;
    mp_mutex_lock(&ctx->mu);
    while (!ctx->stop) {
        if (ctx->num_trash) {
            struct sub_bitmaps *old = ctx->trash[--ctx->num_trash];
            mp_mutex_unlock(&ctx->mu);
            talloc_free(old);
            mp_mutex_lock(&ctx->mu);
            continue;
        }
        if (ctx->num_todo && !ctx->busy) {
            // New lines: adding thousands took the thread that draws the picture up to 35 ms.
            // The others wait, as nobody may read the track meanwhile, but not for the lock.
            drop_from(sd, ctx->todo_start);
            ctx->busy++;
            mp_mutex_unlock(&ctx->mu);
            apply_todo(ctx);
            mp_mutex_lock(&ctx->mu);
            ctx->num_todo = 0;
            ctx->draining = false;
            ctx->busy--;
            mp_cond_broadcast(&ctx->cv);
            continue;
        }
        int64_t now = mp_time_ns();
        if (!ctx->cfg_valid || ctx->paused || ctx->draining || now < ctx->resume_at ||
            now - ctx->req_time > 1500000000LL || ctx->num_queue >= MAX_QUEUE - 2)
        {
            mp_cond_timedwait(&ctx->cv, &ctx->mu, 20000000LL);
            continue;
        }

        double r = ctx->async_ema > 0 ? ctx->async_ema : ctx->sync_ema;
        int needed = MPMIN(1 + (int)(ctx->async_peak * 1.25 / ctx->step), MAX_WORKERS);
        // The first picture after a jump waits for its subtitles: from exactly there on.
        bool first = ctx->prepared;
        // The next few are drawn, and then playback waits for the sound and for more pictures.
        // As if it ran already, the threads went on 0.5 s later, and those in between were missing.
        bool stands = first || ctx->asked < 12;
        double base = ctx->req_pts + (stands ? 0 : MPMIN((now - ctx->req_time) / 1e9, 0.5));
        double lo = base + (stands ? 0 : r);
        size_t bytes = queue_bytes(ctx);
        double hi = lo + (bytes < RENDER_AHEAD_BYTES ? RENDER_AHEAD_MAX_SEC :
                          bytes < RENDER_AHEAD_BYTES * 3 / 2 ? RENDER_AHEAD_SEC : 0.4);
        ctx->stat_queue_bytes = MPMAX(ctx->stat_queue_bytes, bytes);
        // Beyond what is ever made ahead: the video jumped back. Not measured from hi,
        // which comes closer when the frames get large: everything that was ready was
        // then made a second time, in the heaviest scenes.
        if (ctx->sched < lo - ctx->step || ctx->sched > lo + RENDER_AHEAD_MAX_SEC + 1.0)
            ctx->sched = lo;
        if (ctx->sched > hi) {
            mp_cond_timedwait(&ctx->cv, &ctx->mu, 10000000LL);
            continue;
        }
        // The same one each time: each has shapes of its own that the next frame needs again.
        int wanted = ctx->sched - base > ONE_WORKER_SEC ? 1 :
                     ctx->sched - base > TWO_WORKERS_SEC ? 2 : MAX_WORKERS;
        bool covered = false; // by one that will do until this one is made
        for (int n = 0; n < ctx->num_queue; n++)
            covered |= fabs(ctx->queue[n].pts - ctx->sched) < ctx->step / 2;
        if (covered || ctx->sched - base > NEEDED_WORKERS_SEC)
            wanted = MPMIN(wanted, needed);
#if HAVE_TIZEN_ESPLUS
        // The decoder needs the cores as well, and drawing one of them.
        if (ctx->sched - base > NEEDED_WORKERS_SEC &&
            (atomic_load(&esplus_fix) & ESPLUS_FIX_FEW_SUBS) && esplus_sound_only())
            wanted = MPMIN(wanted, 2);
#endif
        // After a start one alone, a little faster than they are shown, once some are ready.
        // Then up to twice as fast: the lead comes back bit by bit, not at once.
        double runs = esplus_runs_for(ESPLUS_FIX_CALM_SUBS);
        bool calm = runs >= 0 && runs < CALM_SEC && ctx->sched - base > CALM_READY_SEC;
        if (calm && (w != ctx->workers || now < ctx->calm_next)) {
            mp_cond_timedwait(&ctx->cv, &ctx->mu, 5000000LL);
            continue;
        }
        if (w - ctx->workers >= wanted) {
            mp_cond_timedwait(&ctx->cv, &ctx->mu, 10000000LL);
            continue;
        }
        double pts = ctx->req_pts + round((ctx->sched - ctx->req_pts) / ctx->step) * ctx->step;
        ctx->sched = pts + ctx->step;
        // Never what is ready, whatever moved `sched` back.
        bool ready = false;
        for (int n = 0; n < ctx->num_queue; n++)
            ready |= fabs(ctx->queue[n].pts - pts) < ctx->step / 2 &&
                     ctx->queue[n].gen == ctx->cfg.gen;
        if (ready)
            continue;
        if (calm && !ctx->calm_next)
            MP_INFO(sd, "calm start: threads in no hurry\n");
        if (calm)
            ctx->calm_next = now + (int64_t)(ctx->step * (runs < 2 ? 0.8e9 : 0.5e9));

        struct async_cfg cfg = ctx->cfg;
        ASS_Track *track = ctx->ass_track;
        unsigned epoch = ctx->epoch;
        bool converted = cfg.converted;
        ctx->busy++;
        w->making = pts;
        w->is_making = true;
        w->making_since = mp_time_ns();
#ifdef ASS_PLACEMENTS_API
        // Then the next one is likely the same: in turn from the start, not made twice.
        struct placements *prev = places_before(ctx, pts, cfg.gen);
        bool in_order = prev && prev->dep;
        w->places.valid = false;
#endif
        mp_mutex_unlock(&ctx->mu);

#if HAVE_TIZEN_ESPLUS
        // Only while it draws. Behind the decoder's threads on the other cores it kept the
        // lock for up to 60 ms, and the picture on its way to the screen waited for that.
        bool aside = atomic_load(&esplus_core_free) && esplus_sound_only() &&
                     esplus_leave_core(0, true);
#endif
        if (!yields) {
            yields = worker_yield();
            bool store = yields;
#if HAVE_TIZEN_ESPLUS
            // Where mpv decodes too: its own memory was up to 100 new pages a frame, and the
            // GPU's driver waited for the process's memory map.
            store |= esplus_sound_only();
#endif
            mp_sub_packer_set_store(w->packer, store);
            if (yields)
                MP_INFO(sd, "render-ahead: this thread lets everything else go first\n");
        }
        int64_t t0 = mp_time_ns();
        struct rusage before = {0}, after = {0};
        getrusage(RUSAGE_THREAD, &before);
        worker_configure(sd, w, &cfg, track);
        int changed;
        long long ts = find_timestamp(sd, pts + 5e-5);
        ASS_Renderer *rb = w->split_on ? w->renderer_b : NULL;
        struct sub_bitmaps *bm = NULL;
        bool dep = true, done = false;
#ifdef HAVE_NV_ENGINE
        if (w->nv && cfg.nv_on) {
#ifdef ASS_NV_API_FLAT_UNWRITTEN
            ass_nv_set_flat_unwritten(w->renderer, 0);      // copies whole images
#endif
            struct mp_osd_res sdim = scale_dim(cfg.dim, cfg.render_scale);
            struct nv_layout lay = nv_layout_for(ctx->nv_phases, &sdim, !!rb, cfg.scale,
                                                 cfg.storage_w, cfg.storage_h,
                                                 cfg.nv_gen, cfg.nv_events);
            if (nv_engine_render(w->nv, track, ts, w->renderer, rb, &lay, &w->nv_frame)) {
#if HAVE_ASS_RENDER_AHEAD
                dep = ass_frame_history_dependent(w->renderer) ||
                      (rb && ass_frame_history_dependent(rb));
#endif
                if (!dep) {
                    struct sub_bitmaps res = {0};
                    mp_sub_packer_pack_nv(w->packer, w->nv_frame.parts,
                                          w->nv_frame.num_parts, true, !converted, &res);
                    bm = sub_bitmaps_copy(&w->cache, &res);
                    upscale_parts(bm, cfg.render_scale);
                }
                nv_frame_release(&w->nv_frame);
                done = true;
            }
        }
#endif
        if (!done) {
#ifdef ASS_NV_API_FLAT_UNWRITTEN
            // Signs are flat almost everywhere: the renderer need not write what the
            // packer takes from the map.
            mp_sub_packer_set_sparse(w->packer, true);
            bool uses_map = !rb && mp_sub_packer_uses_map(w->packer, cfg.format);
#ifdef ASS_NV_SMALL
            ass_nv_set_flat_unwritten(w->renderer, uses_map ? ASS_NV_SMALL : 0);
#else
            ass_nv_set_flat_unwritten(w->renderer, uses_map);
#endif
#endif
#ifdef ASS_PLACEMENTS_API
            bool ordered = true, given = false;
#if HAVE_TIZEN_ESPLUS
            ordered = atomic_load(&esplus_fix) & ESPLUS_FIX_ORDER;
#endif
            in_order &= ordered;
            if (in_order)
                take_turn(ctx, w, pts, cfg.gen, epoch, rb, &given);
#endif
            ASS_Image *imgs = ass_render_frame(w->renderer, track, ts, &changed);
            ASS_Image *imgs_b = rb ? ass_render_frame(rb, track, ts, &changed) : NULL;
#if HAVE_ASS_RENDER_AHEAD
            dep = ass_frame_history_dependent(w->renderer) ||
                  (rb && ass_frame_history_dependent(rb));
#endif
#ifdef ASS_PLACEMENTS_API
            if (ordered) {
                bool was_dep = dep;
                if (dep && !in_order &&
                    take_turn(ctx, w, pts, cfg.gen, epoch, rb, &given) && given)
                {
                    imgs = ass_render_frame(w->renderer, track, ts, &changed);
                    imgs_b = rb ? ass_render_frame(rb, track, ts, &changed) : NULL;
                }
                read_places(w, pts, cfg.gen, was_dep, rb);
                dep = false;
            }
#endif
            if (!dep) {
                struct sub_bitmaps res = {0};
                mp_sub_packer_set_sparse(w->packer, true);
#ifdef ASS_NV_SPLIT
                if (rb)
                    mp_sub_packer_pack_ass_split(w->packer, imgs, imgs_b, NV_SPLIT_K,
                                                 true, !converted, &res);
                else
#endif
                mp_sub_packer_pack_ass(w->packer, &imgs, 1, 2, !converted, cfg.format, &res);
                bm = sub_bitmaps_copy(&w->cache, &res);
                upscale_parts(bm, cfg.render_scale);
            }
        }
        double took = (mp_time_ns() - t0) / 1e9;
        getrusage(RUSAGE_THREAD, &after);

#if HAVE_TIZEN_ESPLUS
        if (aside)
            esplus_leave_core(0, false);
#endif
        mp_mutex_lock(&ctx->mu);
        ctx->busy--;
        w->is_making = false;
        ctx->stat_user += thread_sec(after.ru_utime) - thread_sec(before.ru_utime);
        ctx->stat_sys += thread_sec(after.ru_stime) - thread_sec(before.ru_stime);
        ctx->stat_faults += after.ru_minflt - before.ru_minflt;
        ctx->stat_major += after.ru_majflt - before.ru_majflt;
        ctx->stat_frames++;
        ctx->stat_lost += mp_sub_packer_take_lost(w->packer);
        if (ctx->epoch == epoch && !ctx->paused) {
#ifdef ASS_PLACEMENTS_API
            if (w->places.valid)
                keep_places(ctx, w);
#endif
            ctx->async_ema = ctx->async_ema > 0 ? ctx->async_ema * 0.9 + took * 0.1 : took;
            ctx->async_peak = MPMAX(took, ctx->async_peak * 0.9);
            for (int n = ctx->num_queue - 1; n >= 0; n--) {
                if (fabs(ctx->queue[n].pts - pts) < ctx->step / 2)
                    queue_drop(ctx, n); // made before the subtitles moved
            }
            if (ctx->num_queue == MAX_QUEUE)
                queue_drop(ctx, 0);
            ctx->queue[ctx->num_queue++] = (struct render_entry){
                .pts = pts, .ts = ts, .serial = ++ctx->serial, .gen = cfg.gen, .dep = dep, .bm = bm,
            };
        } else {
            talloc_free(bm);
        }
        mp_cond_broadcast(&ctx->cv);
    }
    mp_mutex_unlock(&ctx->mu);

#ifdef ASS_PLACEMENTS_API
    talloc_free(w->places.list[0]);
    talloc_free(w->places.list[1]);
#endif
    talloc_free(w->cache);
    talloc_free(w->packer);
#ifdef HAVE_NV_ENGINE
    nv_frame_free(&w->nv_frame);
    nv_engine_destroy(w->nv);
#endif
    if (w->renderer_b)
        ass_renderer_done(w->renderer_b);
    ass_renderer_done(w->renderer);
    MP_THREAD_RETURN();
}

static void workers_stop(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;
    if (!ctx->num_workers)
        return;
    mp_mutex_lock(&ctx->mu);
    ctx->stop = true;
    mp_cond_broadcast(&ctx->cv);
    mp_mutex_unlock(&ctx->mu);
    for (int n = 0; n < ctx->num_workers; n++)
        mp_thread_join(ctx->workers[n].thread);
    while (ctx->num_trash)
        talloc_free(ctx->trash[--ctx->num_trash]);
    talloc_free(ctx->workers);
    ctx->workers = NULL;
    ctx->num_workers = 0;
    ctx->stop = false;
    ctx->paused = 0;
    apply_pending(sd, LLONG_MAX);
    queue_clear(ctx);
    still_drop(ctx);
#ifdef ASS_PLACEMENTS_API
    for (int n = 0; n < MP_ARRAY_SIZE(ctx->places); n++) {
        TA_FREEP(&ctx->places[n].list[0]);
        TA_FREEP(&ctx->places[n].list[1]);
    }
#endif
    ctx->async_ema = 0;
    ctx->cfg_valid = false;
}

static void workers_start(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;
#if !HAVE_ASS_RENDER_AHEAD
    return;
#endif
    int want = sd->opts->ass_render_threads;
    if (want < 0) {
        int cpus = 1;
#if HAVE_POSIX && defined(_SC_NPROCESSORS_ONLN)
        cpus = sysconf(_SC_NPROCESSORS_ONLN);
#endif
        want = MPMIN(3, cpus - 1);
#ifdef HAVE_NV_ENGINE
        // Nuvio's engine: one render-ahead thread. Each thread has its own
        // libass renderers and caches; with three, every frame met a cold
        // cache (libass 22 ms per frame on the S95C, the 4 cores at 90-97%,
        // 85 video frames dropped in a busy scene), where one thread renders
        // the frames in order on warm caches, as Nuvio's own renderer does.
        // MPV_NV_WORKERS=1..3 overrides it (tests).
        if (ctx->nv_engine_on) {
            const char *nw = getenv("MPV_NV_WORKERS");
            want = nw && atoi(nw) > 0 ? atoi(nw) : 1;
        }
#endif
    }
    want = MPMIN(want, MAX_WORKERS);
    if (want <= 0)
        return;
    ctx->planned_workers = want;
    ctx->workers = talloc_zero_array(ctx, struct sub_worker, want);
    for (int n = 0; n < want; n++) {
        ctx->workers[n].sd = sd;
        if (mp_thread_create(&ctx->workers[n].thread, worker_main, &ctx->workers[n]))
            break;
        ctx->num_workers++;
    }
}

static void async_pause(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;
    if (!ctx->num_workers)
        return;
    mp_mutex_lock(&ctx->mu);
    ctx->paused++;
    ctx->epoch++;
    queue_clear(ctx);
    ctx->prepared = false;
    ctx->req_time = 0; // idle until the next picture: after a jump it is elsewhere
    while (ctx->busy)
        mp_cond_wait(&ctx->cv, &ctx->mu);
    apply_pending(sd, LLONG_MAX);
    mp_mutex_unlock(&ctx->mu);
}

static void async_resume(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;
    if (!ctx->num_workers)
        return;
    mp_mutex_lock(&ctx->mu);
    ctx->paused--;
    ctx->resume_at = mp_time_ns() + 30000000LL;
    ctx->cfg.gen++;
    mp_cond_broadcast(&ctx->cv);
    mp_mutex_unlock(&ctx->mu);
}

// Frames that were made without lines that start at `start`.
static void drop_from(struct sd *sd, long long start)
{
    struct sd_ass_priv *ctx = sd->priv;
    long long from = start -
        (sd->opts->sub_fix_timing ? sd->opts->sub_fix_timing_threshold : 0);
    for (int n = ctx->num_queue - 1; n >= 0; n--) {
        if (ctx->queue[n].ts >= from) {
            ctx->sched = MPMIN(ctx->sched, ctx->queue[n].pts); // make it again
            queue_drop(ctx, n);
        }
    }
}

// The lines until then become a worker's work. Only the thread that reads the subtitles
// touches `pending`, only this makes a `todo`, and nobody changes that one until it is done.
static void hand_to_worker(struct sd_ass_priv *ctx, long long until)
{
    if (ctx->num_todo)
        return;
    int left = 0, num = 0;
    ctx->todo_start = ctx->pending_start;
    for (int n = 0; n < ctx->num_pending; n++) {
        struct pending_chunk c = ctx->pending[n];
        if (c.start > until) {
            if (!left || c.start < ctx->pending_start)
                ctx->pending_start = c.start;
            ctx->pending[left++] = c;
        } else {
            MP_TARRAY_APPEND(ctx, ctx->todo, num, c);
        }
    }
    ctx->num_pending = left;
    ctx->num_todo = num;
    ctx->draining = ctx->todo_open = num > 0;
    if (num)
        own_drop(ctx, ctx->todo_start);
}

static void merge_pending(struct sd *sd, bool wait, long long until)
{
    struct sd_ass_priv *ctx = sd->priv;
    if (wait || sd->opts->sub_fix_timing) {
        mp_mutex_lock(&ctx->mu);
    } else if (mp_mutex_trylock(&ctx->mu)) {
        return; // with the next picture: there are seconds left
    }
    // With that option this thread reads the track for each picture.
    if (!wait && !sd->opts->sub_fix_timing) {
        hand_to_worker(ctx, until);
        mp_cond_broadcast(&ctx->cv);
        mp_mutex_unlock(&ctx->mu);
        return;
    }
    ctx->draining = true;
    while (wait && ctx->busy)
        mp_cond_wait(&ctx->cv, &ctx->mu);
    if (!ctx->busy) {
        if (ctx->num_todo)
            drop_from(sd, ctx->todo_start);
        if (ctx->num_pending && ctx->pending_start <= until)
            drop_from(sd, ctx->pending_start);
        own_drop(ctx, LLONG_MIN);
        ctx->todo_open = false;
        apply_pending(sd, until);
        mp_cond_broadcast(&ctx->cv);
    }
    mp_mutex_unlock(&ctx->mu);
}

// Before this thread reads the track itself: no worker is adding lines to it.
static void settle_todo(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;
    if (!ctx->num_workers || !ctx->todo_open)
        return;
    mp_mutex_lock(&ctx->mu);
    bool open = ctx->todo_open = ctx->num_todo;
    mp_mutex_unlock(&ctx->mu);
    if (open)
        merge_pending(sd, true, LLONG_MIN);
}

static void sync_events(struct sd *sd, long long until)
{
    struct sd_ass_priv *ctx = sd->priv;
    settle_todo(sd);
    if (ctx->num_pending && ctx->pending_start <= until)
        merge_pending(sd, true, until);
}

static void drain_events(struct sd *sd, double pts)
{
    struct sd_ass_priv *ctx = sd->priv;
    long long now = llrint(pts * 1000);
    if (ctx->todo_open && ctx->todo_start - now <= PENDING_URGENT_MS)
        settle_todo(sd);
    if (!ctx->num_pending)
        return;
    long long ahead = ctx->pending_start - now;
    long long until = llrint(pts * 1000) + PENDING_DUE_MS + PENDING_BATCH_MS;
    if (ahead <= PENDING_URGENT_MS)
        merge_pending(sd, true, until);
    else if (ahead <= PENDING_DUE_MS || ctx->draining)
        merge_pending(sd, false, until);
}

// Called again and again while subtitles are read. Between the first picture after a jump
// and the start of the playback nobody asks for subtitles, for up to 0.6 s: the lines
// that were due then waited for that, and all threads for the lines. They had made three
// frames when the playback began, and the next pictures showed older ones.
static bool accepts_packet(struct sd *sd, double pts)
{
    struct sd_ass_priv *ctx = sd->priv;
    if (!ctx->num_workers || !ctx->num_pending)
        return ctx->packed_pts == MP_NOPTS_VALUE || pts == MP_NOPTS_VALUE ||
               ctx->packed_pts < pts + PACKED_AHEAD_SEC; // no pictures: always
    if (mp_mutex_trylock(&ctx->mu))
        return true; // the picture may be waiting for this thread
    int64_t idle = mp_time_ns() - ctx->req_time;
    long long at = llrint(ctx->req_pts * 1000);
    bool due = ctx->req_time && !ctx->paused &&
               (ctx->draining ? !ctx->busy : idle > 60000000LL &&
                ctx->pending_start - at <= PENDING_DUE_MS);
    mp_mutex_unlock(&ctx->mu);
    if (due)
        merge_pending(sd, false, at + PENDING_DUE_MS + PENDING_BATCH_MS);
    return true;
}

static void prune_queue(struct sd_ass_priv *ctx, double pts, double late)
{
    double behind = pts - ctx->step / 2;
    double fallback = pts - late;
    for (int n = 0; n < ctx->num_queue; n++) {
        double at = ctx->queue[n].pts;
        if (at < behind && at > fallback)
            fallback = at;
    }
    for (int n = ctx->num_queue - 1; n >= 0; n--) {
        double at = ctx->queue[n].pts;
        if ((at < behind && at < fallback) || at - pts > 4.0)
            queue_drop(ctx, n);
    }
}

// After a jump nobody knew where to begin until the first picture was drawn, so the
// drawing thread made its subtitles itself. Its renderer is hardly ever used, and what
// it needs may have been pushed out of memory: up to 0.2 s. Returns whether they are
// there, or nothing can be done about it here.
static bool prepare_first(struct sd *sd, double pts)
{
    struct sd_ass_priv *ctx = sd->priv;
    if (!ctx->num_workers || !ctx->ass_configured || pts == MP_NOPTS_VALUE)
        return true;
    drain_events(sd, pts); // as get_bitmaps(): the lines have to be in the track
    mp_mutex_lock(&ctx->mu);
    bool ready = !ctx->cfg_valid || ctx->paused;
    if (!ready) {
        // Not prepared any more: the old picture was drawn once again in between.
        if (!ctx->prepared || fabs(ctx->req_pts - pts) > ctx->step / 2) {
            ctx->req_pts = ctx->sched = pts;
            ctx->asked = 0;
            ctx->resume_at = 0; // that is for lines that are still to come
        }
        ctx->prepared = true;
        ctx->req_time = mp_time_ns();
        mp_cond_broadcast(&ctx->cv);
        for (int n = 0; n < ctx->num_queue; n++)
            ready |= fabs(ctx->queue[n].pts - pts) < ctx->step / 2;
#if HAVE_TIZEN_ESPLUS
        // Where mpv decodes the video itself, every core is busy at a start, and the first
        // frames of each thread take ten times as long: nothing it needs is there yet. With
        // 86 new letters in each frame, playback started and fell behind at once.
        int have = 0;
        for (int n = 0; n < ctx->num_queue; n++) {
            double after = (ctx->queue[n].pts - pts) / ctx->step;
            have += after > -0.5 && after < FIRST_FRAMES - 0.5;
        }
        if ((atomic_load(&esplus_fix) & ESPLUS_FIX_HEAVY) && esplus_sound_only())
            ready &= have >= FIRST_FRAMES;
#endif
    }
    mp_mutex_unlock(&ctx->mu);
    return ready;
}

// After a jump the old picture can be drawn again, and the one after it, which was
// already handed over. Keep their subtitles for that. They were made again, on the drawing
// thread, and asking for them sent the other threads back to the old place.
static void still_keep(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;
    if (!ctx->num_workers)
        return;
    mp_mutex_lock(&ctx->mu);
#if HAVE_TIZEN_ESPLUS
    bool wanted = atomic_load(&esplus_fix) & ESPLUS_FIX_JUMP_SUBS;
#else
    bool wanted = true;
#endif
    // After a jump that this one interrupts: its first picture, which can come yet. What
    // was kept for that jump stays too.
    double shown = wanted && ctx->prepared ? ctx->req_pts : MP_NOPTS_VALUE;
    for (int n = 0; n < ctx->num_queue && wanted && !ctx->prepared && ctx->last_kind == 1; n++) {
        if (ctx->queue[n].serial == ctx->last_val)
            shown = ctx->queue[n].pts;
    }
    for (int n = ctx->num_queue - 1; n >= 0 && shown != MP_NOPTS_VALUE; n--) {
        double after = (ctx->queue[n].pts - shown) / ctx->step;
        if (after < -0.5 || after > 3.5 || ctx->queue[n].dep ||
            ctx->num_still == MP_ARRAY_SIZE(ctx->still))
            continue;
        ctx->still[ctx->num_still++] = ctx->queue[n];
        ctx->queue[n] = ctx->queue[--ctx->num_queue];
        ctx->queue[ctx->num_queue] = (struct render_entry){0};
    }
    mp_mutex_unlock(&ctx->mu);
}

static struct sub_bitmaps *async_lookup(struct sd *sd, const struct async_cfg *cfg,
                                        double pts, long long req_ts, bool *hit)
{
    struct sd_ass_priv *ctx = sd->priv;
    struct sub_bitmaps *res = NULL;
    *hit = false;

    // Only this thread, or another that holds the subtitle's lock, writes what is read here.
    struct render_entry *mine = own_find(ctx, pts);
    if (mp_mutex_trylock(&ctx->mu)) {
        if (mine && ctx->cfg_valid && same_cfg(&ctx->cfg, cfg) && !ctx->num_still &&
            !ctx->prepared && pts > ctx->req_pts && pts - ctx->req_pts < 0.2)
        {
            *hit = true;
            ctx->stat_own++;
            return own_take(ctx, mine);
        }
        mp_mutex_lock(&ctx->mu);
    }
    int64_t now = mp_time_ns();
    if (ctx->cfg_valid && ctx->req_time && pts > ctx->req_pts && pts - ctx->req_pts < 0.1) {
        double d = pts - ctx->req_pts;
        if (d > 0.005 && d < ctx->step * 1.3)
            ctx->step += (d - ctx->step) / 16;
    }
    if (!ctx->cfg_valid || !same_cfg(&ctx->cfg, cfg)) {
        unsigned gen = ctx->cfg.gen + 1;
        ctx->cfg = *cfg;
        ctx->cfg.gen = gen;
        ctx->cfg_valid = true;
        ctx->epoch++;
        queue_clear(ctx);
        still_drop(ctx);
    } else {
        // Finished frames are in display pixels already: only new ones change.
        // Dropping them here made the drawing thread render the heaviest
        // frames itself.
        ctx->cfg.render_scale = cfg->render_scale;
    }
    for (int n = 0; n < ctx->num_still; n++) {
        struct render_entry *e = &ctx->still[n];
        if (fabs(e->pts - pts) >= ctx->step / 2)
            continue;
        res = sub_bitmaps_copy(&ctx->copy_cache, e->bm);
        if (res)
            res->change_id = ctx->last_kind != 1 || ctx->last_val != e->serial;
        ctx->last_kind = 1;
        ctx->last_val = e->serial;
        *hit = true;
        ctx->stat_exact++;
        break;
    }
    // An old picture must not move the threads away from the new place. The new ones are
    // drawn soon after they were asked for.
    bool old = ctx->prepared && now - ctx->req_time < 1000000000LL &&
               (pts < ctx->req_pts - ctx->step / 2 || pts > ctx->req_pts + 1.0);
    if (*hit || old) {
        mp_mutex_unlock(&ctx->mu);
        return res;
    }
    still_drop(ctx);
    // Back: the frames from here on are missing, however far ahead the workers are.
    if (pts < ctx->req_pts - ctx->step / 2)
        ctx->sched = 0;
    ctx->req_pts = pts;
    ctx->req_time = now;
    ctx->prepared = false;
    ctx->asked += ctx->asked < 1000;

    double tol = 1.5 * ctx->step;
    double late = MPMAX(late_window(sd), 3 * ctx->step);
    int best = -1;
    double best_score = 0;
    prune_queue(ctx, pts, late);
    for (int n = 0; n < ctx->num_queue; n++) {
        double score = ctx->queue[n].ts == req_ts ? -1 : fabs(ctx->queue[n].pts - pts);
        if (score <= tol && (best < 0 || score < best_score)) {
            best = n;
            best_score = score;
        }
    }
    bool late_pick = false;
    if (best < 0) {
        double newest = 0;
        for (int n = 0; n < ctx->num_queue; n++) {
            double lag = pts - ctx->queue[n].pts;
            if (lag > 0 && lag <= late &&
            (best < 0 || lag < newest))
        {
                best = n;
                newest = lag;
                late_pick = true;
            }
        }
    }
    if (best >= 0 && !ctx->queue[best].dep) {
        struct render_entry *e = &ctx->queue[best];
        mine = own_find(ctx, pts);
        if (mine && mine->serial == e->serial && !late_pick) {
            res = mine->bm;
            *mine = (struct render_entry){0};
        } else {
            res = sub_bitmaps_copy(&ctx->copy_cache, e->bm);
        }
        bool same = ctx->last_kind == 1 && ctx->last_val == e->serial;
        if (res)
            res->change_id = !same;
        ctx->last_kind = 1;
        ctx->last_val = e->serial;
        *hit = true;
        if (late_pick) {
            ctx->stat_late++;
        } else if (fabs(e->pts - pts) >= ctx->step / 2) {
            ctx->stat_near++;
            MP_INFO(sd, "subtitles of another picture: %.3f got those of %.3f, %d ready, step %.3f ms\n",
                    pts, e->pts, ctx->num_queue, ctx->step * 1000);
            char near[200] = "";
            for (int n = 0; n < ctx->num_queue; n++) {
                size_t len = strlen(near);
                if (fabs(ctx->queue[n].pts - pts) < 0.2)
                    snprintf(near + len, sizeof(near) - len, " %.3f", ctx->queue[n].pts);
            }
            for (int n = 0; n < ctx->num_workers; n++) {
                size_t len = strlen(near);
                if (ctx->workers[n].is_making)
                    snprintf(near + len, sizeof(near) - len, " | thread %d makes %.3f since %.0f ms", n,
                             ctx->workers[n].making, (mp_time_ns() - ctx->workers[n].making_since) / 1e6);
            }
            MP_INFO(sd, "ready near it:%s | next %.3f\n", near, ctx->sched);
        } else {
            ctx->stat_exact++;
        }
    } else if (best < 0 && ctx->hold_valid && ctx->busy) {
        double age = pts - ctx->hold_pts;
        if (age >= 0 && age <= late_window(sd)) {
            res = sub_bitmaps_copy(&ctx->copy_cache, ctx->hold);
            if (res)
                res->change_id = ctx->last_kind != 2 && ctx->last_kind != 3;
            ctx->last_kind = 3;
            *hit = true;
            ctx->stat_held++;
        }
    }
    own_fill(ctx, pts);
    mp_cond_broadcast(&ctx->cv);
    mp_mutex_unlock(&ctx->mu);
    return res;
}

// Every 2 s (and the Nuvio engine every 10 s), also on frames the render-ahead
// workers drew, so the counts cover all frames.
static void log_stats(struct sd *sd, double rs)
{
    struct sd_ass_priv *ctx = sd->priv;
    ctx->stat_lost += mp_sub_packer_take_lost(ctx->packer);
    int64_t now = mp_time_ns();
    if (now - ctx->stat_time > 2000000000LL) {
        if (ctx->stat_time)
            MP_INFO(sd, "subtitle stats: %d on time, %d late, %d held, %d drawn now, %ld LOST "
                    "(slowest %.0f ms) | sync %.1f ms, async %.1f ms, %d threads, scale %.2f, up to %.1f MB ahead | %ld frames made, each %.1f + %.1f ms of processor, %ld new pages a frame, %ld in all from swap or disk | %d of another picture | %d without the lock\n",
                    ctx->stat_exact, ctx->stat_late, ctx->stat_held, ctx->stat_misses, ctx->stat_lost,
                    ctx->stat_sync_max * 1000, ctx->sync_ema * 1000,
                    ctx->async_ema * 1000, ctx->num_workers, rs, ctx->stat_queue_bytes / 1048576.0,
                    ctx->stat_frames, ctx->stat_user * 1000 / MPMAX(ctx->stat_frames, 1),
                    ctx->stat_sys * 1000 / MPMAX(ctx->stat_frames, 1),
                    ctx->stat_faults / MPMAX(ctx->stat_frames, 1), ctx->stat_major,
                    ctx->stat_near, ctx->stat_own);
        ctx->stat_own = 0;
        ctx->stat_lost = 0;
        ctx->stat_queue_bytes = 0;
        ctx->stat_user = ctx->stat_sys = 0;
        ctx->stat_faults = ctx->stat_major = ctx->stat_frames = 0;
        ctx->stat_hits = ctx->stat_misses = 0;
        ctx->stat_exact = ctx->stat_late = ctx->stat_held = ctx->stat_near = 0;
        ctx->stat_sync_max = 0;
        ctx->stat_time = now;
    }
#ifdef HAVE_NV_ENGINE
    if (ctx->nv_cache && now - ctx->nv_stat_time > 10000000000LL) {
        struct nv_stats st;
        nv_rigid_cache_take_stats(ctx->nv_cache, &st);
        if (ctx->nv_stat_time && st.frames)
            MP_INFO(sd, "nv engine 10s: %ld frames | lines %.1f/frame, libass got %.1f | "
                       "signs from cache %ld, stored %ld, refused %ld | libass %.1f ms/frame, "
                       "engine %.1f ms/frame | sign cache %.1f MB (peak %.1f) in %d\n",
                       st.frames, (double)st.lines / st.frames,
                       (double)st.snapshot / st.frames, st.sign_hits, st.sign_stored,
                       st.sign_refused, st.libass_ms / st.frames, st.total_ms / st.frames,
                       st.cache_bytes / 1048576.0, st.cache_peak / 1048576.0,
                       st.cache_entries);
        ctx->nv_stat_time = now;
    }
#endif
}
#if HAVE_ASS_GPU
static void fill_scene(struct sd_ass_priv *ctx, ASS_Scene *scene, int changed,
                       bool video_color_space, struct sub_bitmaps *res)
{
    const ASS_ScenePart *parts;
    int n = scene ? ass_scene_parts(scene, &parts) : 0;
    MP_TARRAY_GROW(ctx, ctx->scene_parts, n);
    for (int i = 0; i < n; i++) {
        ctx->scene_parts[i] = (struct sub_bitmap){
            .x = parts[i].dst_x, .y = parts[i].dst_y,
            .w = parts[i].w, .h = parts[i].h,
            .dw = parts[i].w, .dh = parts[i].h,
            .libass.color = parts[i].color,
        };
    }
    *res = (struct sub_bitmaps){
        .format = SUBBITMAP_ASS_GPU,
        .parts = ctx->scene_parts,
        .num_parts = n,
        .scene = scene,
        .change_id = changed,
        .video_color_space = video_color_space,
    };
}
#endif

static struct sub_bitmaps *get_bitmaps(struct sd *sd, struct mp_osd_res dim,
                                       int format, double pts)
{
    struct sd_ass_priv *ctx = sd->priv;
    struct mp_subtitle_opts *opts = sd->opts;
    struct mp_subtitle_shared_opts *shared_opts = sd->shared_opts;
    bool no_ass = !opts->ass_enabled ||
        shared_opts->ass_style_override[sd->order] == ASS_STYLE_OVERRIDE_STRIP;
    bool converted = (ctx->is_converted && !lavc_conv_is_styled(ctx->converter)) || no_ass;
    ASS_Track *track = no_ass ? ctx->shadow_track : ctx->ass_track;
    ASS_Renderer *renderer = ctx->ass_renderer;
    struct sub_bitmaps *res = &(struct sub_bitmaps){0};
    double rs = 1.0;
    bool synced = false;
#if HAVE_ASS_GPU
    ASS_Scene *scene = NULL;
#endif

    // Always update the osd_res
    struct mp_osd_res old_osd = ctx->osd;
    ctx->osd = dim;

    if (pts == MP_NOPTS_VALUE || !renderer)
        goto done;

    // Currently no supported text sub formats support a distinction between forced
    // and unforced lines, so we just assume everything's unforced and discard everything.
    // If we ever see a format that makes this distinction, we can add support here.
    if (opts->sub_forced_events_only)
        goto done;

    int64_t drain_from = mp_time_ns();
    int waiting = ctx->num_pending;
    drain_events(sd, pts);
    int64_t drained = mp_time_ns() - drain_from;
    if (drained > MP_TIME_MS_TO_NS(8))
        MP_INFO(sd, "subtitles: adding %d lines took %.0f ms\n", waiting, drained / 1e6);

    double scale = dim.display_par;
    if (!converted && (!shared_opts->ass_style_override[sd->order] ||
                       opts->ass_use_video_data >= 1))
    {
        // Let's factor in video PAR for vsfilter compatibility:
        double par = opts->ass_video_aspect > 0 ?
                opts->ass_video_aspect :
                ctx->video_params.p_w / (double)ctx->video_params.p_h;
        if (isnormal(par))
            scale *= par;
    }
    bool nv_split = false;
#ifdef ASS_NV_SPLIT
    ASS_Renderer *renderer_b = ctx->nv_split_off ? NULL : ctx->ass_renderer_b;
    if (renderer_b && format == SUBBITMAP_BGRA) {
        // The split needs scaled parts, which only the libass format has.
        ass_nv_set_split(renderer, 0, 0);
        ctx->nv_split_off = true;
        renderer_b = NULL;
        MP_INFO(sd, "libass split render off: BGRA subtitle output\n");
    }
    nv_split = renderer_b && !no_ass;
#endif
    bool nv_on = false;
#ifdef HAVE_NV_ENGINE
    nv_on = ctx->nv_engine_on && !converted && !no_ass && format != SUBBITMAP_BGRA;
#endif
    if (sd->opts->ass_adaptive_scale && !no_ass)
        adapt_render_scale(sd);
    else
        ctx->render_scale = sd->opts->ass_render_scale;
    rs = ctx->render_scale;
    if (!ctx->ass_configured || !osd_res_equals(old_osd, ctx->osd) ||
        ctx->applied_scale != rs || ctx->moved)
    {
        ctx->moved = false;
        struct mp_osd_res sdim = scale_dim(dim, rs);
        // Only the scale: that touches this thread's renderer, not the track.
        bool only_scale = ctx->ass_configured && osd_res_equals(old_osd, ctx->osd) &&
                          !converted && !nv_on;
        if (!only_scale)
            async_pause(sd);
        configure_ass(sd, &sdim, converted, track, renderer, 1);
#ifdef ASS_NV_SPLIT
        if (renderer_b)
            configure_ass(sd, &sdim, converted, track, renderer_b,
                          1.0 / NV_SPLIT_K);
#endif
        if (!only_scale) {
            async_resume(sd);
            ctx->nv_gen++;
        }
        ctx->ass_configured = true;
        ctx->applied_scale = rs;
    }
    ass_set_pixel_aspect(renderer, scale);
    int storage_w = 0, storage_h = 0;
    if (!converted && (!shared_opts->ass_style_override[sd->order] ||
                       opts->ass_use_video_data >= 2))
    {
        storage_w = ctx->video_params.w;
        storage_h = ctx->video_params.h;
    }
    ass_set_storage_size(renderer, storage_w, storage_h);
#ifdef ASS_NV_SPLIT
    if (renderer_b) {
        ass_set_pixel_aspect(renderer_b, scale);
        ass_set_storage_size(renderer_b, storage_w, storage_h);
    }
#endif

    bool gpu = format == SUBBITMAP_ASS_GPU && !ctx->has_pictures && rs >= 1.0;
    if (format == SUBBITMAP_ASS_GPU)
        format = SUBBITMAP_LIBASS;
    if (gpu)
        workers_stop(sd);

    // The render-ahead workers run the Nuvio split and engine too.
    bool async_ok = !gpu && !no_ass && !ctx->has_pictures && opts->ass_prune_delay < 0 && opts->ass_render_threads != 0 &&
                    (ctx->num_workers || opts->ass_render_threads > 0 ||
                     !converted || ctx->sync_ema > ASYNC_ENABLE_SEC);
    if (async_ok && !ctx->num_workers)
        workers_start(sd);
    if (async_ok && ctx->num_workers) {
        struct async_cfg cfg = {
            .dim = dim, .format = format, .scale = scale,
            .storage_w = storage_w, .storage_h = storage_h, .converted = converted,
            .render_scale = rs, .split = nv_split, .nv_on = nv_on,
            .nv_gen = ctx->nv_gen, .nv_events = ctx->nv_events,
        };
        bool hit;
        int64_t look_from = mp_time_ns();
        struct sub_bitmaps *r = async_lookup(sd, &cfg, pts, find_timestamp(sd, pts), &hit);
        int64_t looked = mp_time_ns() - look_from;
        if (looked > MP_TIME_MS_TO_NS(8))
            MP_INFO(sd, "subtitles: taking a finished frame took %.0f ms, %d were ready\n",
                    looked / 1e6, ctx->num_queue);
        ctx->stat_hits += hit;
        if (hit) {
            if (r && !converted)
                mangle_colors(sd, r);
            tune_colors(sd, r);
            log_stats(sd, rs);
            return r;
        }
    }

    settle_todo(sd);
    long long ts = find_timestamp(sd, pts);

    if (no_ass)
        fill_plaintext(sd, pts);

    int changed;
    int64_t t0 = mp_time_ns();
#if HAVE_ASS_GPU
    ass_set_scenes(renderer, gpu);
#endif
#ifdef HAVE_NV_ENGINE
    if (nv_on) {
        if (!ctx->nv_main)
            ctx->nv_main = nv_engine_create(ctx->ass_library, ctx->nv_cache);
        struct mp_osd_res sdim = scale_dim(dim, rs);
        struct nv_layout lay = nv_layout_for(ctx->nv_phases, &sdim, nv_split, scale,
                                             storage_w, storage_h, ctx->nv_gen,
                                             ctx->nv_events);
        if (ctx->nv_main && nv_engine_render(ctx->nv_main, track, ts, renderer,
                                             nv_split ? renderer_b : NULL, &lay,
                                             &ctx->nv_frame))
        {
            mp_sub_packer_pack_nv(ctx->packer, ctx->nv_frame.parts, ctx->nv_frame.num_parts,
                                  ctx->nv_frame.changed || !ctx->nv_last, !converted, res);
            nv_frame_release(&ctx->nv_frame);
            ctx->nv_last = true;
            goto rendered;
        }
    }
    // the packer's cached picture came from the other path
    changed = ctx->nv_last;
    ctx->nv_last = false;
    {
    int changed_plain;
    ASS_Image *imgs = ass_render_frame(renderer, track, ts, &changed_plain);
    changed |= changed_plain;
#else
    {
    ASS_Image *imgs = ass_render_frame(renderer, track, ts, &changed);
#endif
    mp_sub_packer_set_sparse(ctx->packer, true);
#ifdef ASS_NV_SPLIT
    if (renderer_b) {
        int changed_b;
        ASS_Image *imgs_b = ass_render_frame(renderer_b, track, ts, &changed_b);
        mp_sub_packer_pack_ass_split(ctx->packer, imgs, imgs_b, NV_SPLIT_K,
                                     changed || changed_b, !converted, res);
    } else
#endif
    {
#if HAVE_ASS_PICTURES
    ASS_Picture *pictures = ass_get_pictures(renderer);
#if HAVE_ASS_GPU
    if (gpu && pictures) {
        gpu = false;
        ctx->has_pictures = true;
        ass_set_scenes(renderer, 0);
        imgs = ass_render_frame(renderer, track, ts, &changed);
        pictures = ass_get_pictures(renderer);
    }
    changed |= ctx->had_scene != gpu;
    ctx->had_scene = gpu;
    scene = gpu ? ass_get_scene(renderer) : NULL;
    if (gpu) {
        fill_scene(ctx, scene, changed, !converted, res);
    } else
#endif
    if (pictures) {
        mp_sub_packer_pack_pictures(ctx->packer, pictures, imgs,
                                    changed || !ctx->had_pictures, !converted, res);
    } else {
        changed |= ctx->had_pictures;
        mp_sub_packer_pack_ass(ctx->packer, &imgs, 1, changed, !converted, format, res);
    }
    ctx->had_pictures = pictures;
#else
    mp_sub_packer_pack_ass(ctx->packer, &imgs, 1, changed, !converted, format, res);
#endif
    }
    }
#ifdef HAVE_NV_ENGINE
rendered:;
#endif
    double took = (mp_time_ns() - t0) / 1e9;
    ctx->stat_sync_max = MPMAX(ctx->stat_sync_max, took);
    ctx->stat_misses++;
    ctx->sync_ema = ctx->sync_ema > 0 ? ctx->sync_ema * 0.9 + took * 0.1 : took;
    if (ctx->last_kind != 2)
        res->change_id = 1;
    ctx->last_kind = 2;
    synced = true;

done:
    // mangle_colors() modifies the color field, so copy the thing _before_.
    res = sub_bitmaps_copy(&ctx->copy_cache, res);
#if HAVE_ASS_GPU
    ass_scene_unref(scene);
#endif
    upscale_parts(res, rs);

    if (synced && ctx->num_workers) {
        talloc_free(ctx->hold);
        ctx->hold = sub_bitmaps_copy(NULL, res);
        talloc_steal(ctx, ctx->hold);
        ctx->hold_valid = true;
        ctx->hold_pts = pts;
    }

    if (!converted && res)
        mangle_colors(sd, res);
    tune_colors(sd, res);

    log_stats(sd, rs);

    return res;
}

#define MAX_BUF_SIZE 1024 * 1024
#define MIN_EXPAND_SIZE 4096

static void append(bstr *b, char c)
{
    bstr_xappend(NULL, b, (bstr){&c, 1});
}

static void ass_to_plaintext(bstr *b, const char *in)
{
    const char *open_tag_pos = NULL;
    bool in_drawing = false;
    while (*in) {
        if (open_tag_pos) {
            if (in[0] == '}') {
                in += 1;
                open_tag_pos = NULL;
            } else if (in[0] == '\\' && in[1] == 'p' && in[2] != 'o') {
                in += 2;
                // Skip text between \pN and \p0 tags. A \p without a number
                // is the same as \p0, and leading 0s are also allowed.
                in_drawing = false;
                while (in[0] >= '0' && in[0] <= '9') {
                    if (in[0] != '0')
                        in_drawing = true;
                    in += 1;
                }
            } else {
                in += 1;
            }
        } else {
            if (in[0] == '\\' && (in[1] == 'N' || in[1] == 'n')) {
                in += 2;
                append(b, '\n');
            } else if (in[0] == '\\' && in[1] == 'h') {
                in += 2;
                append(b, ' ');
            } else if (in[0] == '{') {
                open_tag_pos = in;
                in += 1;
            } else {
                if (!in_drawing)
                    append(b, in[0]);
                in += 1;
            }
        }
    }
    // A '{' without a closing '}' is always visible.
    if (open_tag_pos) {
        bstr_xappend(NULL, b, bstr0(open_tag_pos));
    }
}

// Empty string counts as whitespace.
static bool is_whitespace_only(bstr b)
{
    for (int n = 0; n < b.len; n++) {
        if (b.start[n] != ' ' && b.start[n] != '\t')
            return false;
    }
    return true;
}

static void append_ass_full(void *ta_parent, bstr *b, ASS_Track *track,
                            ASS_Event *event)
{
    long long s = event->Start;
    long long e = s + event->Duration;

    ASS_Style *style = (event->Style < 0 || event->Style >= track->n_styles) ? NULL : &track->styles[event->Style];

    int sh = (s / 60 / 60 / 1000);
    int sm = (s / 60 / 1000) % 60;
    int ss = (s / 1000) % 60;
    int sc = (s / 10) % 100;
    int eh = (e / 60 / 60 / 1000);
    int em = (e / 60 / 1000) % 60;
    int es = (e / 1000) % 60;
    int ec = (e / 10) % 100;

    bstr_xappend_asprintf(ta_parent, b, "Dialogue: %d,%d:%02d:%02d.%02d,%d:%02d:%02d.%02d,%s,%s,%04d,%04d,%04d,%s,%s",
        event->Layer,
        sh, sm, ss, sc,
        eh, em, es, ec,
        (style && style->Name) ? style->Name : "", event->Name,
        event->MarginL, event->MarginR, event->MarginV,
        event->Effect, event->Text);
}

static bstr get_text_buf(struct sd *sd, double pts, enum sd_text_type type)
{
    struct sd_ass_priv *ctx = sd->priv;
    ASS_Track *track = ctx->ass_track;

    if (pts == MP_NOPTS_VALUE)
        return (bstr){0};
    sync_events(sd, llrint(pts * 1000));
    long long ipts = find_timestamp(sd, pts);

    bstr *b = &ctx->last_text;

    if (!b->start)
        b->start = talloc_size(ctx, 4096);

    b->len = 0;

    for (int i = 0; i < track->n_events; ++i) {
        ASS_Event *event = track->events + i;
        if (ipts >= event->Start && ipts < event->Start + event->Duration) {
            if (event->Text) {
                int start = b->len;
                if (type == SD_TEXT_TYPE_PLAIN) {
                    ass_to_plaintext(b, event->Text);
                } else if (type == SD_TEXT_TYPE_ASS_FULL) {
                    append_ass_full(NULL, b, track, event);
                } else {
                    bstr_xappend(NULL, b, bstr0(event->Text));
                }
                if (is_whitespace_only(bstr_cut(*b, start))) {
                    b->len = start;
                } else {
                    append(b, '\n');
                }
            }
        }
    }

    bstr_eatend(b, (bstr)bstr0_lit("\n"));

    return *b;
}

static char *get_text(struct sd *sd, double pts, enum sd_text_type type)
{
    return bstrto0(NULL, get_text_buf(sd, pts, type));
}

static struct sd_times get_times(struct sd *sd, double pts)
{
    struct sd_ass_priv *ctx = sd->priv;
    ASS_Track *track = ctx->ass_track;
    struct sd_times res = { .start = MP_NOPTS_VALUE, .end = MP_NOPTS_VALUE };

    if (pts == MP_NOPTS_VALUE)
        return res;

    sync_events(sd, llrint(pts * 1000));
    long long ipts = find_timestamp(sd, pts);

    for (int i = 0; i < track->n_events; ++i) {
        ASS_Event *event = track->events + i;
        if (ipts >= event->Start && ipts < event->Start + event->Duration) {
            double start = event->Start / 1000.0;
            double end = event->Duration == UNKNOWN_DURATION ?
                MP_NOPTS_VALUE : (event->Start + event->Duration) / 1000.0;

            if (res.start == MP_NOPTS_VALUE || res.start > start)
                res.start = start;

            if (res.end == MP_NOPTS_VALUE || res.end < end)
                res.end = end;
        }
    }

    return res;
}

static void fill_plaintext(struct sd *sd, double pts)
{
    struct sd_ass_priv *ctx = sd->priv;
    ASS_Track *track = ctx->shadow_track;

    ass_flush_events(track);

    bstr text = get_text_buf(sd, pts, SD_TEXT_TYPE_PLAIN);
    if (!text.len)
        return;

    bstr dst = {0};

    while (text.len) {
        if (*text.start == '{') {
            bstr_xappend(NULL, &dst, bstr0("\\{"));
            text = bstr_cut(text, 1);
        } else if (*text.start == '\\') {
            bstr_xappend(NULL, &dst, bstr0("\\"));
            // Break ASS escapes with U+2060 WORD JOINER
            mp_append_utf8_bstr(NULL, &dst, 0x2060);
            text = bstr_cut(text, 1);
        }

        int i = bstrcspn(text, "{\\");
        bstr_xappend(NULL, &dst, (bstr){text.start, i});
        text = bstr_cut(text, i);
    }

    if (!dst.start)
        return;

    int n = ass_alloc_event(track);
    ASS_Event *event = track->events + n;
    event->Start = 0;
    event->Duration = INT_MAX;
    event->Style = track->default_style;
    event->Text = strdup(dst.start);

    talloc_free(dst.start);
}

static void reset_inner(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;
    ctx->packed_pts = MP_NOPTS_VALUE;
    if (sd->opts->sub_clear_on_seek || ctx->clear_once) {
        ass_flush_events(ctx->ass_track);
        ctx->nv_events++;
        ctx->num_seen_packets = 0;
        if (ctx->seen_table_size)
            memset(ctx->seen_table, 0, ctx->seen_table_size * sizeof(int));
        sd->preload_ok = false;
        ctx->clear_once = false;
    }
    if (ctx->converter)
        lavc_conv_reset(ctx->converter);
}

static void still_keep(struct sd *sd);

static void reset(struct sd *sd)
{
    still_keep(sd);
    async_pause(sd);
    reset_inner(sd);
    async_resume(sd);
}

static void uninit(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;

    filters_destroy(sd);
    if (ctx->converter)
        lavc_conv_uninit(ctx->converter);
    assobjects_destroy(sd);
    queue_clear(ctx);
    mp_cond_destroy(&ctx->cv);
    mp_mutex_destroy(&ctx->mu);
    talloc_free(ctx->copy_cache);
}

static struct sub_lines *get_lines(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;
    ASS_Track *track = ctx->ass_track;
    struct sub_lines *res = talloc_zero(NULL, struct sub_lines);

    sync_events(sd, LLONG_MAX);
    for (int i = 0; i < track->n_events; i++) {
        ASS_Event *event = &track->events[i];
        if (!event->Text)
            continue;

        char *plain = NULL;
        bstr result = sd_ass_to_plaintext(&plain, event->Text);

        // ASS subtitle lines can have many empty lines after stripping tags,
        // but empty lines are useful in LRC.
        if (is_whitespace_only(result)) {
            talloc_free(plain);
            if (!strcmp(sd->codec->codec, "ass"))
                continue;
            plain = talloc_strdup(res, "");
        } else {
            talloc_steal(res, plain);
        }

        bstr full = {0};
        append_ass_full(res, &full, track, event);

        struct sub_line line = {
            .text  = plain,
            .ass_full = full.start,
            .start = event->Start / 1000.0,
            .end   = event->Duration == UNKNOWN_DURATION * 1000
                         ? MP_NOPTS_VALUE
                         : (event->Start + event->Duration) / 1000.0,
        };
        MP_TARRAY_APPEND(res, res->entries, res->num_entries, line);
    }

    return res;
}

static int control(struct sd *sd, enum sd_ctrl cmd, void *arg)
{
    struct sd_ass_priv *ctx = sd->priv;
    switch (cmd) {
    case SD_CTRL_SUB_STEP: {
        double *a = arg;
        long long ts = floor(a[0] * 1000.0 + 1e-6);
        sync_events(sd, LLONG_MAX);
        long long res = ass_step_sub(ctx->ass_track, ts, a[1]);
        if (!res)
            return false;
        // Try to account for overlapping durations
        a[0] += res / 1000.0 + SUB_SEEK_OFFSET;
        return true;
    }
    case SD_CTRL_PREPARE:
        return prepare_first(sd, *(double *)arg) ? CONTROL_OK : CONTROL_FALSE;
    case SD_CTRL_SET_ANIMATED_CHECK:
        ctx->check_animated = *(bool *)arg;
        return CONTROL_OK;
    case SD_CTRL_RESET_SOFT:
        ctx->clear_once = true;
        reset(sd);
        return CONTROL_OK;
    case SD_CTRL_SET_VIDEO_PARAMS:
        ctx->video_params = *(struct mp_image_params *)arg;
        return CONTROL_OK;
    case SD_CTRL_UPDATE_OPTS: {
        uint64_t flags = *(uint64_t *)arg;
        // The player's controls push the subtitles up and let them down again. Making
        // everything ahead anew for that, at once, stopped the picture.
        if (sd->only_moved && ctx->num_workers && ctx->ass_configured) {
            mp_mutex_lock(&ctx->mu);
            bool gently = ctx->cfg_valid && !ctx->cfg.converted && !ctx->cfg.nv_on;
            if (gently) {
                ctx->cfg.gen++;
                ctx->sched = MPMIN(ctx->sched, ctx->req_pts + MOVED_SEC);
                ctx->moved = true;
                mp_cond_broadcast(&ctx->cv);
            }
            mp_mutex_unlock(&ctx->mu);
            if (gently)
                return CONTROL_OK;
        }
        async_pause(sd);
        if (flags & UPDATE_SUB_FILT) {
            filters_destroy(sd);
            filters_init(sd);
            ctx->clear_once = true; // allow reloading on seeks
            reset(sd);
        }
        if (flags & UPDATE_SUB_HARD) {
            // ass_track will be recreated, so clear duplicate cache
            ctx->clear_once = true;
            reset(sd);
            assobjects_destroy(sd);
            assobjects_init(sd);
        }
        mp_mutex_lock(&ctx->mu);
        still_drop(ctx); // may look different now
        mp_mutex_unlock(&ctx->mu);
        ctx->last_kind = 0;
        ctx->ass_configured = false; // ass always needs to be reconfigured
        async_resume(sd);
        return CONTROL_OK;
    }
    default:
        return CONTROL_UNKNOWN;
    }
}

const struct sd_functions sd_ass = {
    .name = "ass",
    .accept_packets_in_advance = true,
    .init = init,
    .accepts_packet = accepts_packet,
    .decode = decode,
    .get_bitmaps = get_bitmaps,
    .get_text = get_text,
    .get_times = get_times,
    .get_lines = get_lines,
    .control = control,
    .reset = reset,
    .select = enable_output,
    .uninit = uninit,
};

// Disgusting hack for (xy-)vsfilter color compatibility.
static void mangle_colors(struct sd *sd, struct sub_bitmaps *parts)
{
    struct mp_subtitle_opts *opts = sd->opts;
    struct sd_ass_priv *ctx = sd->priv;
    enum pl_color_system csp = 0;
    enum pl_color_levels levels = 0;
    if (opts->ass_vsfilter_color_compat == 0) // "no"
        return;
    bool force_601 = opts->ass_vsfilter_color_compat == 3;
    ASS_Track *track = ctx->ass_track;
    static const int ass_csp[] = {
        [YCBCR_BT601_TV]        = PL_COLOR_SYSTEM_BT_601,
        [YCBCR_BT601_PC]        = PL_COLOR_SYSTEM_BT_601,
        [YCBCR_BT709_TV]        = PL_COLOR_SYSTEM_BT_709,
        [YCBCR_BT709_PC]        = PL_COLOR_SYSTEM_BT_709,
        [YCBCR_SMPTE240M_TV]    = PL_COLOR_SYSTEM_SMPTE_240M,
        [YCBCR_SMPTE240M_PC]    = PL_COLOR_SYSTEM_SMPTE_240M,
    };
    static const int ass_levels[] = {
        [YCBCR_BT601_TV]        = PL_COLOR_LEVELS_LIMITED,
        [YCBCR_BT601_PC]        = PL_COLOR_LEVELS_FULL,
        [YCBCR_BT709_TV]        = PL_COLOR_LEVELS_LIMITED,
        [YCBCR_BT709_PC]        = PL_COLOR_LEVELS_FULL,
        [YCBCR_SMPTE240M_TV]    = PL_COLOR_LEVELS_LIMITED,
        [YCBCR_SMPTE240M_PC]    = PL_COLOR_LEVELS_FULL,
    };
    int trackcsp = track->YCbCrMatrix;
    if (force_601)
        trackcsp = YCBCR_BT601_TV;
    // NONE is a bit random, but the intention is: don't modify colors.
    if (trackcsp == YCBCR_NONE)
        return;
    if (trackcsp < MP_ARRAY_SIZE(ass_csp))
        csp = ass_csp[trackcsp];
    if (trackcsp <  MP_ARRAY_SIZE(ass_levels))
        levels = ass_levels[trackcsp];
    if (trackcsp == YCBCR_DEFAULT) {
        csp = PL_COLOR_SYSTEM_BT_601;
        levels = PL_COLOR_LEVELS_LIMITED;
    }
    // Unknown colorspace (either YCBCR_UNKNOWN, or a valid value unknown to us)
    if (!csp || !levels)
        return;

    struct mp_image_params params = ctx->video_params;

    if (force_601) {
        params.repr = (struct pl_color_repr){
            .sys = PL_COLOR_SYSTEM_BT_709,
            .levels = PL_COLOR_LEVELS_LIMITED,
        };
    }

    if ((csp == params.repr.sys && levels == params.repr.levels) ||
            params.repr.sys == PL_COLOR_SYSTEM_RGB) // Even VSFilter doesn't mangle on RGB video
        return;

    bool basic_conv = params.repr.sys == PL_COLOR_SYSTEM_BT_709 &&
                      params.repr.levels == PL_COLOR_LEVELS_LIMITED &&
                      csp == PL_COLOR_SYSTEM_BT_601 &&
                      levels == PL_COLOR_LEVELS_LIMITED;

    // With "basic", only do as much as needed for basic compatibility.
    if (opts->ass_vsfilter_color_compat == 1 && !basic_conv)
        return;

    if (params.repr.sys != ctx->last_params.repr.sys ||
        params.repr.levels != ctx->last_params.repr.levels)
    {
        int msgl = basic_conv ? MSGL_V : MSGL_WARN;
        ctx->last_params = params;
        MP_MSG(sd, msgl, "mangling colors like vsfilter: "
               "RGB -> %s %s -> %s %s -> RGB\n",
               m_opt_choice_str(pl_csp_names, csp),
               m_opt_choice_str(pl_csp_levels_names, levels),
               m_opt_choice_str(pl_csp_names, params.repr.sys),
               m_opt_choice_str(pl_csp_names, params.repr.levels));
    }

    // Conversion that VSFilter would use
    struct mp_csp_params vs_params = MP_CSP_PARAMS_DEFAULTS;
    vs_params.repr.sys = csp;
    vs_params.repr.levels = levels;
    struct pl_transform3x3 vs_yuv2rgb;
    mp_get_csp_matrix(&vs_params, &vs_yuv2rgb);
    pl_transform3x3_invert(&vs_yuv2rgb);

    // Proper conversion to RGB
    struct mp_csp_params rgb_params = MP_CSP_PARAMS_DEFAULTS;
    rgb_params.repr = params.repr;
    rgb_params.color = params.color;
    struct pl_transform3x3 vs2rgb;
    mp_get_csp_matrix(&rgb_params, &vs2rgb);

    for (int n = 0; n < parts->num_parts; n++) {
        struct sub_bitmap *sb = &parts->parts[n];
        uint32_t color = sb->libass.color;
        int r = (color >> 24u) & 0xff;
        int g = (color >> 16u) & 0xff;
        int b = (color >>  8u) & 0xff;
        int a = 0xff - (color & 0xff);
        int rgb[3] = {r, g, b}, yuv[3];
        mp_map_fixp_color(&vs_yuv2rgb, 8, rgb, 8, yuv);
        mp_map_fixp_color(&vs2rgb, 8, yuv, 8, rgb);
        sb->libass.color = MP_ASS_RGBA(rgb[0], rgb[1], rgb[2], a);
    }
}

int sd_ass_fmt_offset(const char *evt_fmt)
{
    // "Text" is always last (as it's arbitrary content in buf), e.g. format:
    // "Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text"
    int n = 0;
    while (evt_fmt && (evt_fmt = strchr(evt_fmt, ',')))
         evt_fmt++, n++;
    return n-1;  // buffer is without the format's Start/End, with ReadOrder
}

bstr sd_ass_pkt_text(struct sd_filter *ft, struct demux_packet *pkt, int offset)
{
    // e.g. pkt->buffer ("4" is ReadOrder): "4,0,Default,,0,0,0,,fifth line"
    bstr txt = {(char *)pkt->buffer, pkt->len}, t0 = txt;
    while (offset-- > 0) {
        int n = bstrchr(txt, ',');
        if (n < 0) {  // shouldn't happen
            MP_WARN(ft, "Malformed event '%.*s'\n", BSTR_P(t0));
            return (bstr){NULL, 0};
        }
        txt = bstr_cut(txt, n+1);
    }
    return txt;
}

bstr sd_ass_to_plaintext(char **out, const char *in)
{
    bstr b = {*out};
    ass_to_plaintext(&b, in);
    *out = b.start;
    return b;
}

static void tune_colors(struct sd *sd, struct sub_bitmaps *parts)
{
    struct sub_tune tune = sub_tune_get(sd->opts);
    if (!tune.on || !parts || parts->format == SUBBITMAP_BGRA)
        return;
    uint32_t from = 0, to = 0;
    for (int n = 0; n < parts->num_parts; n++) {
        uint32_t c = parts->parts[n].libass.color;
        if (!n || c >> 8 != from) {
            int rgb[3] = {c >> 24, (c >> 16) & 0xff, (c >> 8) & 0xff};
            sub_tune_apply(&tune, rgb);
            from = c >> 8;
            to = (uint32_t) rgb[0] << 24 | rgb[1] << 16 | rgb[2] << 8;
        }
        parts->parts[n].libass.color = to | (c & 0xff);
    }
}
