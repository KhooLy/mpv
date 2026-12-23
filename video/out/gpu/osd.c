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
#include <limits.h>

#include "common/common.h"
#include "osdep/timer.h"
#include "common/msg.h"
#include "video/csputils.h"
#include "video/mp_image.h"
#include "osd.h"
#include "video/out/opengl/tbm_dr.h"
#include "sub/osd_state.h"

#define GLSL(x) gl_sc_add(sc, #x "\n");

// glBlendFuncSeparate() arguments
static const int blend_factors[SUBBITMAP_COUNT][4] = {
    [SUBBITMAP_LIBASS] = {RA_BLEND_SRC_ALPHA, RA_BLEND_ONE_MINUS_SRC_ALPHA,
                          RA_BLEND_ONE,       RA_BLEND_ONE_MINUS_SRC_ALPHA},
    [SUBBITMAP_BGRA] =   {RA_BLEND_ONE,       RA_BLEND_ONE_MINUS_SRC_ALPHA,
                          RA_BLEND_ONE,       RA_BLEND_ONE_MINUS_SRC_ALPHA},
};

struct vertex {
    float position[2];
    float texcoord[2];
    uint8_t ass_color[4];
};

static const struct ra_renderpass_input vertex_vao[] = {
    {"position",  RA_VARTYPE_FLOAT,      2, 1, offsetof(struct vertex, position)},
    {"texcoord" , RA_VARTYPE_FLOAT,      2, 1, offsetof(struct vertex, texcoord)},
    {"ass_color", RA_VARTYPE_BYTE_UNORM, 4, 1, offsetof(struct vertex, ass_color)},
};

struct mpgl_osd_part {
    enum sub_bitmap_format format;
    int change_id;
    uint64_t packed_id;         // packed picture the texture holds
    // Bitmaps of animated subtitles change every frame. Writing over the
    // texture the GPU still draws the last picture with makes the driver wait
    // for it or copy it, so changes go round robin.
    struct ra_tex *texture;     // the one to draw with, in ring[]
    struct ra_tex *ring[3];
    // The same in memory the GPU reads in place, if the TV can: nothing to upload.
    struct tbm_alpha *direct[4];
    struct tbm_alpha *drawn;    // that of texture, if it is one of them
    int next;
    int w, h;
    int num_subparts;
    struct sub_bitmap *subparts;
    int num_vertices;
    struct vertex *vertices;
};

struct mpgl_osd {
    struct mp_log *log;
    struct osd_state *osd;
    struct ra *ra;
    struct mpgl_osd_part *parts[MAX_OSD_PARTS];
    const struct ra_format *fmt_table[SUBBITMAP_COUNT];
    bool formats[SUBBITMAP_COUNT];
    // Counts the changes of what is to be drawn.
    uint64_t state;
    bool changed;
    // temporary
    int stereo_mode;
    struct mp_osd_res osd_res;
    void *scratch;
};

static bool make_slot(struct mpgl_osd *ctx, struct mpgl_osd_part *osd,
                      struct ra_tex **slot)
{
    struct ra_tex_params params = {
        .dimensions = 2,
        .w = osd->w,
        .h = osd->h,
        .d = 1,
        .format = ctx->fmt_table[osd->format],
        .render_src = true,
        .src_linear = true,
        .host_mutable = true,
    };
    *slot = ra_tex_create(ctx->ra, &params);
    return *slot;
}

// Subtitles start small and grow in the middle of playback, and pictures drawn
// around that took up to 0.1 s on a TV. So their textures are made in a size that
// is enough for 1080p before the first picture, and filled once so that the driver
// has their memory.
enum { SIZE = 2048 };
bool mpgl_osd_direct = true;
int mpgl_osd_test;
double mpgl_osd_test_pieces, mpgl_osd_test_pixels;

static void make_sub_textures(struct mpgl_osd *ctx)
{
    struct mpgl_osd_part *osd = ctx->parts[OSDTYPE_SUB];
    if (!ctx->fmt_table[SUBBITMAP_LIBASS] || ctx->ra->max_texture_wh < SIZE)
        return;
    int64_t start = mp_time_ns();
    osd->format = SUBBITMAP_LIBASS;
    osd->w = osd->h = SIZE;
    int direct = 0;
    while (mpgl_osd_direct && direct < MP_ARRAY_SIZE(osd->direct) &&
           (osd->direct[direct] = tbm_alpha_create(ctx->ra, ctx->log, SIZE, SIZE)))
        direct++;
    if (direct) {
        MP_INFO(ctx, "subtitle textures: %d of %dx%d in shared memory made in %.1f ms\n",
                direct, SIZE, SIZE, (mp_time_ns() - start) / 1e6);
        return;
    }
    void *empty = talloc_zero_size(NULL, SIZE * SIZE);
    int made = 0;
    for (int i = 0; i < MP_ARRAY_SIZE(osd->ring); i++) {
        struct ra_tex_upload_params params = {
            .src = empty,
            .invalidate = true,
            .stride = SIZE,
        };
        if (!make_slot(ctx, osd, &osd->ring[i]))
            break;
        params.tex = osd->ring[i];
        made += ctx->ra->fns->tex_upload(ctx->ra, &params);
    }
    talloc_free(empty);
    MP_INFO(ctx, "subtitle textures: %d of %dx%d made in %.1f ms\n", made, SIZE, SIZE,
            (mp_time_ns() - start) / 1e6);
}

struct mpgl_osd *mpgl_osd_init(struct ra *ra, struct mp_log *log,
                               struct osd_state *osd)
{
    struct mpgl_osd *ctx = talloc_ptrtype(NULL, ctx);
    *ctx = (struct mpgl_osd) {
        .log = log,
        .osd = osd,
        .ra = ra,
        .scratch = talloc_zero_size(ctx, 1),
    };

    ctx->fmt_table[SUBBITMAP_LIBASS] = ra_find_unorm_format(ra, 1, 1);
    ctx->fmt_table[SUBBITMAP_BGRA]   = ra_find_unorm_format(ra, 1, 4);

    for (int n = 0; n < MAX_OSD_PARTS; n++)
        ctx->parts[n] = talloc_zero(ctx, struct mpgl_osd_part);

    for (int n = 0; n < SUBBITMAP_COUNT; n++)
        ctx->formats[n] = !!ctx->fmt_table[n];

    make_sub_textures(ctx);

    return ctx;
}

void mpgl_osd_destroy(struct mpgl_osd *ctx)
{
    if (!ctx)
        return;

    for (int n = 0; n < MAX_OSD_PARTS; n++) {
        struct mpgl_osd_part *p = ctx->parts[n];
        for (int i = 0; i < MP_ARRAY_SIZE(p->ring); i++)
            ra_tex_free(ctx->ra, &p->ring[i]);
        for (int i = 0; i < MP_ARRAY_SIZE(p->direct); i++)
            tbm_alpha_free(p->direct[i], ctx->ra);
    }
    talloc_free(ctx);
}

static int next_pow2(int v)
{
    for (int x = 0; x < 30; x++) {
        if ((1 << x) >= v)
            return 1 << x;
    }
    return INT_MAX;
}

// Copies the picture to where the GPU reads it. Returns false if it has to be
// uploaded instead.
static bool write_direct(struct mpgl_osd *ctx, struct mpgl_osd_part *osd,
                         struct sub_bitmaps *imgs)
{
    if (!mpgl_osd_direct || !osd->direct[0] || imgs->format != SUBBITMAP_LIBASS ||
        osd->w != SIZE || osd->h != SIZE)
        return false;
    // The one the GPU was done with first; it may be 100 ms behind.
    int count = 0;
    while (count < MP_ARRAY_SIZE(osd->direct) && osd->direct[count])
        count++;
    struct tbm_alpha *a = NULL;
    for (int n = 0; n < count && !a; n++) {
        struct tbm_alpha *other = osd->direct[(osd->next + n) % count];
        if (tbm_alpha_done(other, ctx->ra, false)) {
            a = other;
            osd->next = (osd->next + n + 1) % count;
        }
    }
    if (!a) {
        a = osd->direct[osd->next % count];
        osd->next = (osd->next + 1) % count;
        tbm_alpha_done(a, ctx->ra, true);
    }
    if (!a->data)
        return false;
    memcpy_pic(a->data, imgs->packed->planes[0], imgs->packed_w, imgs->packed_h,
               a->stride, imgs->packed->stride[0]);
    if (!tbm_alpha_flush(a))
        return false;
    osd->texture = a->tex;
    osd->drawn = a;
    return true;
}

static bool upload_osd(struct mpgl_osd *ctx, struct mpgl_osd_part *osd,
                       struct sub_bitmaps *imgs)
{
    struct ra *ra = ctx->ra;
    bool ok = false;

    mp_assert(imgs->packed);

    int req_w = next_pow2(imgs->packed_w);
    int req_h = next_pow2(imgs->packed_h);

    const struct ra_format *fmt = ctx->fmt_table[imgs->format];
    mp_assert(fmt);

    if (!osd->w || req_w > osd->w || req_h > osd->h ||
        osd->format != imgs->format)
    {
        for (int i = 0; i < MP_ARRAY_SIZE(osd->ring); i++)
            ra_tex_free(ra, &osd->ring[i]);
        osd->texture = NULL;

        osd->format = imgs->format;
        osd->w = MPMAX(32, req_w);
        osd->h = MPMAX(32, req_h);

        MP_INFO(ctx, "Reallocating OSD texture to %dx%d.\n", osd->w, osd->h);

        if (osd->w > ra->max_texture_wh || osd->h > ra->max_texture_wh) {
            MP_ERR(ctx, "OSD bitmaps do not fit on a surface with the maximum "
                   "supported size %dx%d.\n", ra->max_texture_wh,
                   ra->max_texture_wh);
            goto done;
        }
    }

    if (mpgl_osd_test == 4 && osd->texture)
        return true;
    int64_t start = mp_time_ns();
    osd->texture = NULL;
    osd->drawn = NULL;
    ok = write_direct(ctx, osd, imgs);
    if (ok)
        goto uploaded;

    struct ra_tex **slot = &osd->ring[osd->next % MP_ARRAY_SIZE(osd->ring)];
    osd->next = (osd->next + 1) % MP_ARRAY_SIZE(osd->ring);
    if (!*slot && !make_slot(ctx, osd, slot))
        goto done;

    struct ra_tex_upload_params params = {
        .tex = *slot,
        .src = imgs->packed->planes[0],
        .invalidate = true,
        .rc = &(struct mp_rect){0, 0, imgs->packed_w, imgs->packed_h},
        .stride = imgs->packed->stride[0],
    };

    ok = ra->fns->tex_upload(ra, &params);
    osd->texture = *slot;

uploaded:;

    // How much of the drawing time goes into subtitle bitmaps, every 10 s.
    static struct { int64_t since, sum, max; double mb; int n; } up;
    int64_t now = mp_time_ns();
    up.n++;
    up.sum += now - start;
    up.max = MPMAX(up.max, now - start);
    up.mb += imgs->packed->stride[0] * (double)imgs->packed_h / 1e6;
    if (!up.since)
        up.since = now;
    if (now - up.since > MP_TIME_S_TO_NS(10)) {
        MP_INFO(ctx, "subtitle upload 10s: %d uploads, avg %.1f ms, max %.1f "
                "ms, avg %.2f MB, texture %dx%d%s\n", up.n, up.sum / 1e6 / up.n,
                up.max / 1e6, up.mb / up.n, osd->w, osd->h, osd->drawn ? ", in place" : "");
        up.since = now;
        up.sum = up.max = up.n = 0;
        up.mb = 0;
    }

done:
    return ok;
}

static void gen_osd_cb(void *pctx, struct sub_bitmaps *imgs)
{
    struct mpgl_osd *ctx = pctx;

    if (imgs->num_parts == 0 || !ctx->formats[imgs->format])
        return;

    struct mpgl_osd_part *osd = ctx->parts[imgs->render_index];

    bool ok = true;
    if (imgs->change_id != osd->change_id) {
        ctx->changed = true;
        // The same packed picture as last time (the packer shares it when a
        // frame has the same bitmaps): only the positions or colours changed.
        bool have = imgs->packed_id && imgs->packed_id == osd->packed_id &&
                    osd->texture && osd->format == imgs->format;
        if (!have && !upload_osd(ctx, osd, imgs))
            ok = false;
        osd->packed_id = ok ? imgs->packed_id : 0;

        osd->change_id = imgs->change_id;
    }
    osd->num_subparts = ok ? imgs->num_parts : 0;

    MP_TARRAY_GROW(osd, osd->subparts, osd->num_subparts);
    memcpy(osd->subparts, imgs->parts,
           osd->num_subparts * sizeof(osd->subparts[0]));
}

bool mpgl_osd_draw_prepare(struct mpgl_osd *ctx, int index,
                           struct gl_shader_cache *sc)
{
    mp_assert(index >= 0 && index < MAX_OSD_PARTS);
    struct mpgl_osd_part *part = ctx->parts[index];

    enum sub_bitmap_format fmt = part->format;
    if (!fmt || !part->num_subparts || !part->texture)
        return false;

    gl_sc_uniform_texture(sc, "osdtex", part->texture);
    switch (fmt) {
    case SUBBITMAP_BGRA: {
        GLSL(color = texture(osdtex, texcoord).bgra;)
        break;
    }
    case SUBBITMAP_LIBASS: {
        GLSL(color =
            vec4(ass_color.rgb, ass_color.a * texture(osdtex, texcoord).r);)
        break;
    }
    default:
        MP_ASSERT_UNREACHABLE();
    }

    return true;
}

uint64_t mpgl_osd_state(struct mpgl_osd *ctx)
{
    return ctx->state;
}

static double size_of(struct mp_rect rc)
{
    return mp_rect_w(rc) * (double)mp_rect_h(rc);
}

bool mpgl_osd_area(struct mpgl_osd *ctx, int w, int h, struct mp_rect area[2])
{
    bool any = false;
    area[0] = area[1] = (struct mp_rect){0};
    for (int n = 0; n < MAX_OSD_PARTS; n++) {
        struct mpgl_osd_part *part = ctx->parts[n];
        if (!part->format || !part->texture)
            continue;
        for (int i = 0; i < part->num_subparts; i++) {
            struct sub_bitmap *b = &part->subparts[i];
            struct mp_rect rc = {b->x, b->y, b->x + b->dw, b->y + b->dh};
            if (!mp_rect_intersection(&rc, &(struct mp_rect){0, 0, w, h}))
                continue;
            // Mostly signs above and dialogue below: one area for each spares
            // what is between them.
            struct mp_rect *half = &area[rc.y0 + rc.y1 > h];
            if (half->x1)
                mp_rect_union(half, &rc);
            else
                *half = rc;
            any = true;
        }
    }
    // Where the two overlap much, one is less than both.
    struct mp_rect both = area[0];
    mp_rect_union(&both, &area[1]);
    if (area[0].x1 && area[1].x1 && size_of(both) <= size_of(area[0]) + size_of(area[1])) {
        area[0] = both;
        area[1] = (struct mp_rect){0};
    }
    int div[2];
    mp_get_3d_side_by_side(ctx->stereo_mode, div);
    if (any && (div[0] > 1 || div[1] > 1)) {
        area[0] = (struct mp_rect){0, 0, w, h};
        area[1] = (struct mp_rect){0};
    }
    return any;
}

static void write_quad(struct vertex *va, struct gl_transform t,
                       float x0, float y0, float x1, float y1,
                       float tx0, float ty0, float tx1, float ty1,
                       float tex_w, float tex_h, const uint8_t color[4])
{
    gl_transform_vec(t, &x0, &y0);
    gl_transform_vec(t, &x1, &y1);

#define COLOR_INIT {color[0], color[1], color[2], color[3]}
    va[0] = (struct vertex){ {x0, y0}, {tx0 / tex_w, ty0 / tex_h}, COLOR_INIT };
    va[1] = (struct vertex){ {x0, y1}, {tx0 / tex_w, ty1 / tex_h}, COLOR_INIT };
    va[2] = (struct vertex){ {x1, y0}, {tx1 / tex_w, ty0 / tex_h}, COLOR_INIT };
    va[3] = (struct vertex){ {x1, y1}, {tx1 / tex_w, ty1 / tex_h}, COLOR_INIT };
    va[4] = va[2];
    va[5] = va[1];
#undef COLOR_INIT
}

static void generate_verts(struct mpgl_osd_part *part, struct gl_transform t)
{
    MP_TARRAY_GROW(part, part->vertices,
                   part->num_vertices + part->num_subparts * 6);

    double pixels = 0;
    for (int n = 0; mpgl_osd_test && n < part->num_subparts; n++)
        pixels += part->subparts[n].dw * (double)part->subparts[n].dh;
    mpgl_osd_test_pieces += part->num_subparts;
    mpgl_osd_test_pixels += pixels;
    if (mpgl_osd_test == 3) {
        // as many painted pixels, from one piece
        const uint8_t color[4] = {200, 200, 200, 3};
        write_quad(&part->vertices[part->num_vertices], t, 0, 0, 1920, pixels / 1920,
                   0, 0, 1920, pixels / 1920, part->w, part->h, color);
        part->num_vertices += 6;
        return;
    }

    for (int n = 0; n < part->num_subparts; n++) {
        struct sub_bitmap *b = &part->subparts[n];
        struct vertex *va = &part->vertices[part->num_vertices];

        // NOTE: the blend color is used with SUBBITMAP_LIBASS only, so it
        //       doesn't matter that we upload garbage for the other formats
        uint32_t c = b->libass.color;
        uint8_t color[4] = { c >> 24, (c >> 16) & 0xff,
                            (c >> 8) & 0xff, 255 - (c & 0xff) };

        write_quad(va, t,
                   b->x, b->y, mpgl_osd_test == 2 ? b->x : b->x + b->dw,
                   mpgl_osd_test == 2 ? b->y : b->y + b->dh,
                   b->src_x, b->src_y, b->src_x + b->w, b->src_y + b->h,
                   part->w, part->h, color);

        part->num_vertices += 6;
    }
}


void mpgl_osd_draw_finish(struct mpgl_osd *ctx, int index,
                          struct gl_shader_cache *sc, const struct ra_fbo *fbo)
{
    struct mpgl_osd_part *part = ctx->parts[index];

    int div[2];
    mp_get_3d_side_by_side(ctx->stereo_mode, div);

    part->num_vertices = 0;

    for (int x = 0; x < div[0]; x++) {
        for (int y = 0; y < div[1]; y++) {
            struct gl_transform t;
            gl_transform_ortho_fbo(&t, fbo);

            float a_x = ctx->osd_res.w * x;
            float a_y = ctx->osd_res.h * y;
            t.t[0] += a_x * t.m[0][0] + a_y * t.m[1][0];
            t.t[1] += a_x * t.m[0][1] + a_y * t.m[1][1];

            generate_verts(part, t);
        }
    }

    const int *factors = &blend_factors[part->format][0];
    gl_sc_blend(sc, factors[0], factors[1], factors[2], factors[3]);

    gl_sc_dispatch_draw(sc, fbo->tex, false, vertex_vao, MP_ARRAY_SIZE(vertex_vao),
                        sizeof(struct vertex), part->vertices, part->num_vertices);
    if (part->drawn)
        tbm_alpha_fence(part->drawn, ctx->ra);
}

static void set_res(struct mpgl_osd *ctx, struct mp_osd_res res, int stereo_mode)
{
    int div[2];
    mp_get_3d_side_by_side(stereo_mode, div);

    res.w /= div[0];
    res.h /= div[1];
    ctx->changed |= !osd_res_equals(ctx->osd_res, res);
    ctx->osd_res = res;
}

void mpgl_osd_generate(struct mpgl_osd *ctx, struct mp_osd_res res, double pts,
                       int stereo_mode, int draw_flags)
{
    int before[MAX_OSD_PARTS];
    for (int n = 0; n < MAX_OSD_PARTS; n++) {
        before[n] = ctx->parts[n]->num_subparts;
        ctx->parts[n]->num_subparts = 0;
    }

    set_res(ctx, res, stereo_mode);

    osd_draw(ctx->osd, ctx->osd_res, pts, draw_flags, ctx->formats, gen_osd_cb, ctx);

    for (int n = 0; n < MAX_OSD_PARTS; n++)
        ctx->changed |= before[n] != ctx->parts[n]->num_subparts;
    if (ctx->changed || ctx->stereo_mode != stereo_mode)
        ctx->state++;
    ctx->changed = false;
    ctx->stereo_mode = stereo_mode;
}

// See osd_resize() for remarks. This function is an optional optimization too.
void mpgl_osd_resize(struct mpgl_osd *ctx, struct mp_osd_res res, int stereo_mode)
{
    set_res(ctx, res, stereo_mode);
    osd_resize(ctx->osd, ctx->osd_res);
}
