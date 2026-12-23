/*
 * Zero-copy direct rendering on Tizen (Fluxa): the decoder writes each
 * picture into a CPU-cached Tizen buffer (tbm), which the GPU reads as an
 * imported EGLImage, so no picture is copied for upload.
 *
 * On the S95C, GL buffer memory is uncached (the decoder reading reference
 * pictures from it was very slow), while tbm surfaces are cached. A CPU write
 * becomes visible to the GPU when the surface is unmapped; the mapping keeps
 * its address, so tbm_dr_flush() unmaps and maps again once a picture is
 * complete, before the GPU reads it.
 *
 * The GPU reads these buffers long after mpv returns from drawing (Fluxa only
 * waits on its fence elsewhere), so a buffer returns to the decoder only once
 * a fence put after the last drawing that read it has signalled
 * (tbm_dr_fence/tbm_dr_poll, see gc_pending_dr_fences in video.c).
 *
 * The surface is ARGB8888 used as raw bytes: 16 bit samples sit two per
 * texel, and the renderer rebuilds them from exact texel fetches.
 *
 * This file is part of mpv. LGPL 2.1 or later.
 */

#include <dlfcn.h>
#include <limits.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "common/msg.h"
#include "mpv_talloc.h"
#include "osdep/threads.h"
#include "video/out/gpu/ra.h"
#include "ra_gl.h"
#include "tbm_dr.h"

#include <stdio.h>
// Synchronous trace (mpv's log is delivered later; a crash loses it).
#define TRACE(...) do { fprintf(stderr, "tbm-dr: " __VA_ARGS__); fflush(stderr); } while (0)

#define TBM_FORMAT_ARGB8888 0x34325241 // "AR24"
#define EGL_NATIVE_SURFACE_TIZEN 0x32A1
#define EGL_IMAGE_PRESERVED_KHR 0x30D2
#define EGL_NONE 0x3038
#define GL_TEXTURE_EXTERNAL_OES 0x8D65

typedef struct {
    unsigned char *ptr;
    uint32_t size, offset, stride;
    int reserved[3];
} tbm_plane;

typedef struct {
    uint32_t width, height, format, bpp, size, num_planes;
    tbm_plane planes[4];
    // Room in case the TV's libtbm fills a bigger struct than the public
    // header (it crashed the caller's stack on the S95C).
    unsigned char spare[1024];
} tbm_info;

// How many bytes of info the library wrote (the spare area starts as 0xA5).
static int info_written(const tbm_info *info)
{
    const unsigned char *b = (const unsigned char *)info;
    int n = sizeof(*info);
    while (n > 0 && b[n - 1] == 0xA5)
        n--;
    return n;
}


static struct {
    bool tried, ok;
    void *(*bufmgr_init)(int);
    void *(*create)(int, int, uint32_t);
    int (*map)(void *, int, tbm_info *);
    int (*unmap)(void *);
    int (*destroy)(void *);
    void *(*get_display)(void);
    void *(*get_proc)(const char *);
    void *(*create_image)(void *, void *, unsigned, void *, const int *);
    unsigned (*destroy_image)(void *, void *);
    void (*target_texture)(unsigned, void *);
} fn;

static mp_static_mutex load_lock = MP_STATIC_MUTEX_INITIALIZER;

static bool load(struct mp_log *log)
{
    mp_mutex_lock(&load_lock);
    if (!fn.tried) {
        fn.tried = true;
        TRACE("loading libtbm and EGL\n");
        void *tbm = dlopen("libtbm.so.1", RTLD_NOW);
        void *egl = dlopen("libEGL.so.1", RTLD_NOW);
        if (!egl)
            egl = dlopen("libEGL.so", RTLD_NOW);
        if (tbm && egl) {
            fn.bufmgr_init = dlsym(tbm, "tbm_bufmgr_init");
            fn.create = dlsym(tbm, "tbm_surface_create");
            fn.map = dlsym(tbm, "tbm_surface_map");
            fn.unmap = dlsym(tbm, "tbm_surface_unmap");
            fn.destroy = dlsym(tbm, "tbm_surface_destroy");
            fn.get_display = dlsym(egl, "eglGetCurrentDisplay");
            fn.get_proc = dlsym(egl, "eglGetProcAddress");
        }
        if (fn.get_proc) {
            fn.create_image = fn.get_proc("eglCreateImageKHR");
            fn.destroy_image = fn.get_proc("eglDestroyImageKHR");
            fn.target_texture = fn.get_proc("glEGLImageTargetTexture2DOES");
        }
        fn.ok = fn.bufmgr_init && fn.create && fn.map && fn.unmap &&
                fn.destroy && fn.get_display && fn.create_image &&
                fn.destroy_image && fn.target_texture;
        TRACE("functions %s\n", fn.ok ? "found" : "missing");
        if (fn.ok)
            fn.bufmgr_init(-1);
        TRACE("bufmgr ready\n");
        mp_info(log, "tbm zero-copy: %s\n", fn.ok ? "available" : "not available");
    }
    bool ok = fn.ok;
    mp_mutex_unlock(&load_lock);
    return ok;
}

bool tbm_dr_enabled(void)
{
    const char *env = getenv("MPV_TBM_DR");
    return env && strcmp(env, "1") == 0;
}

struct tbm_dr *tbm_dr_alloc(void *ta_parent, struct mp_log *log,
                            int row_texels, int rows)
{
    if (!load(log))
        return NULL;
    if (row_texels <= 0 || rows <= 0)
        return NULL;
    // The texture is row_texels wide, so the bytes after them in a padded
    // row are out of its reach: if the surface pads its rows, ask again for
    // a surface as wide as its stride.
    void *surface;
    tbm_info info;
    for (int attempt = 0; ; attempt++) {
        TRACE("alloc %dx%d\n", row_texels, rows);
        surface = fn.create(row_texels, rows, TBM_FORMAT_ARGB8888);
        TRACE("surface %p\n", surface);
        if (!surface) {
            mp_warn(log, "tbm zero-copy: surface %dx%d not created\n", row_texels, rows);
            return NULL;
        }
        memset(&info, 0xA5, sizeof(info));
        if (fn.map(surface, 3, &info) || !info.planes[0].ptr ||
            (info.planes[0].stride & 3) ||
            info.planes[0].stride < (uint32_t)row_texels * 4 ||
            info.planes[0].stride / 4 > INT_MAX)
        {
            mp_warn(log, "tbm zero-copy: map failed\n");
            fn.destroy(surface);
            return NULL;
        }
        if (info.planes[0].stride == (uint32_t)row_texels * 4)
            break;
        TRACE("stride %u for %d texels\n", info.planes[0].stride, row_texels);
        fn.unmap(surface);
        fn.destroy(surface);
        if (attempt) {
            mp_warn(log, "tbm zero-copy: surface rows padded\n");
            return NULL;
        }
        row_texels = info.planes[0].stride / 4;
    }
    TRACE("mapped at %p stride %u; the library wrote %d bytes of info (header: %d)\n",
          (void *)info.planes[0].ptr, info.planes[0].stride, info_written(&info),
          (int)offsetof(tbm_info, spare));
    struct tbm_dr *dr = talloc_zero(ta_parent, struct tbm_dr);
    dr->surface = surface;
    dr->data = info.planes[0].ptr;
    dr->size = (size_t)info.planes[0].stride * rows;
    dr->row_texels = info.planes[0].stride / 4;
    dr->rows = rows;
    return dr;
}

bool tbm_dr_flush(struct tbm_dr *dr, struct mp_log *log)
{
    tbm_info info = {0};
    fn.unmap(dr->surface);
    if (fn.map(dr->surface, 3, &info) || info.planes[0].ptr != dr->data) {
        mp_err(log, "tbm zero-copy: the mapping moved (%p -> %p)\n",
               (void *)dr->data, (void *)info.planes[0].ptr);
        return false;
    }
    return true;
}

bool tbm_dr_texture(struct tbm_dr *dr, struct ra *ra, struct mp_log *log)
{
    if (dr->gl_texture)
        return true;
    GL *gl = ra_gl_get(ra);
    void *display = fn.get_display();
    TRACE("import: display %p\n", display);
    const int attributes[] = {EGL_IMAGE_PRESERVED_KHR, 1, EGL_NONE};
    dr->image = fn.create_image(display, NULL, EGL_NATIVE_SURFACE_TIZEN,
                                dr->surface, attributes);
    if (!dr->image) {
        mp_err(log, "tbm zero-copy: eglCreateImageKHR failed\n");
        return false;
    }
    TRACE("import: image %p\n", dr->image);
    gl->GenTextures(1, &dr->gl_texture);
    gl->BindTexture(GL_TEXTURE_2D, dr->gl_texture);
    fn.target_texture(GL_TEXTURE_2D, dr->image);
    gl->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    gl->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    TRACE("import: texture %u\n", (unsigned)dr->gl_texture);
    gl->BindTexture(GL_TEXTURE_2D, 0);
    return true;
}

void tbm_dr_fence(struct tbm_dr *dr, struct ra *ra)
{
    GL *gl = ra_gl_get(ra);
    // The new fence comes after every drawing the old one covered.
    if (dr->fence)
        gl->DeleteSync(dr->fence);
    dr->fence = NULL;
    if (gl->FenceSync)
        dr->fence = gl->FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    if (!dr->fence)
        gl->Finish();
}

bool tbm_dr_poll(struct tbm_dr *dr, struct ra *ra, bool wait)
{
    if (!dr->fence)
        return true;
    GL *gl = ra_gl_get(ra);
    // Flush, so that a fence nobody flushed yet still signals in time.
    GLenum res = gl->ClientWaitSync(dr->fence, GL_SYNC_FLUSH_COMMANDS_BIT,
                                    wait ? UINT64_C(1000000000) : 0);
    if (res == GL_TIMEOUT_EXPIRED && !wait)
        return false;
    if (res != GL_ALREADY_SIGNALED && res != GL_CONDITION_SATISFIED)
        gl->Finish(); // wait failed or took over a second: be sure
    gl->DeleteSync(dr->fence);
    dr->fence = NULL;
    return true;
}

struct ra_tex *tbm_dr_plane(struct tbm_dr *dr, struct ra *ra, int n, int w, int h)
{
    if (n < 0 || n >= 4)
        return NULL;
    if (dr->planes[n] && (dr->planes[n]->params.w != w || dr->planes[n]->params.h != h))
        ra_tex_free(ra, &dr->planes[n]);
    if (!dr->planes[n]) {
        struct ra_tex_params params = {
            .dimensions = 2,
            .w = w, .h = h, .d = 1,
            .format = ra_find_unorm_format(ra, 1, 4),
            .render_src = true,
        };
        if (!params.format)
            return NULL;
        dr->planes[n] = ra_create_wrapped_tex(ra, &params, dr->gl_texture);
    }
    return dr->planes[n];
}

void tbm_dr_free(struct tbm_dr *dr, struct ra *ra)
{
    if (!dr)
        return;
    // Never destroy the surface under a drawing the GPU has not done yet.
    tbm_dr_poll(dr, ra, true);
    for (int n = 0; n < 4; n++)
        ra_tex_free(ra, &dr->planes[n]);
    if (dr->gl_texture) {
        GL *gl = ra_gl_get(ra);
        gl->DeleteTextures(1, &dr->gl_texture);
    }
    if (dr->image)
        fn.destroy_image(fn.get_display(), dr->image);
    fn.unmap(dr->surface);
    fn.destroy(dr->surface);
    talloc_free(dr);
}

// Test mode (MPV_TBM_CHECK=1): reads n texels at byte offset off back from the
// GPU and compares them with the CPU's bytes. Returns the texels that differ,
// or -1 when it could not read. Stalls the GPU, so only for tests.
int tbm_dr_check(struct tbm_dr *dr, struct ra *ra, size_t off, int n)
{
    if (!dr->gl_texture || off + (size_t)n * 4 > dr->size)
        return -1;
    size_t ti = off / 4;
    int x = ti % dr->row_texels, y = ti / dr->row_texels;
    if (x + n > dr->row_texels)
        n = dr->row_texels - x;
    if (n <= 0)
        return -1;
    GL *gl = ra_gl_get(ra);
    GLint old = 0;
    gl->GetIntegerv(GL_FRAMEBUFFER_BINDING, &old);
    GLuint fbo = 0;
    gl->GenFramebuffers(1, &fbo);
    gl->BindFramebuffer(GL_FRAMEBUFFER, fbo);
    gl->FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                             dr->gl_texture, 0);
    int bad = -1;
    unsigned char px[1024 * 4];
    if (gl->CheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
        gl->ReadPixels(x, y, n, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
        const unsigned char *m = dr->data + ti * 4;
        bad = 0;
        // Memory bytes 0..3 show in GL as .b .g .r .a.
        for (int i = 0; i < n; i++) {
            const unsigned char *p = px + i * 4, *q = m + i * 4;
            bad += p[0] != q[2] || p[1] != q[1] || p[2] != q[0] || p[3] != q[3];
        }
    }
    gl->BindFramebuffer(GL_FRAMEBUFFER, old);
    gl->DeleteFramebuffers(1, &fbo);
    return bad;
}

// Single channel textures the CPU writes and the GPU reads in place, for
// subtitles: uploading 1 MB of them kept the S95C's GPU busy for 8 ms, however
// little of it was drawn. The surface's memory is wrapped as R8, so that it can
// be sampled like the texture it replaces.
#define TBM_FORMAT_R8 0x20203852 // "R8  "

static struct {
    int (*get_info)(void *, tbm_info *);
    void *(*get_bo)(void *, int);
    void *(*with_bos)(tbm_info *, void **, int);
} plane_fn;

struct tbm_alpha *tbm_alpha_create(struct ra *ra, struct mp_log *log, int w, int h)
{
    const struct ra_format *fmt = ra_find_unorm_format(ra, 1, 1);
    if (!ra_is_gl(ra) || !fmt || (w & 3) || !load(log))
        return NULL;
    GL *gl = ra_gl_get(ra);
    if (!gl->FenceSync)
        return NULL;
    if (!plane_fn.with_bos) {
        void *tbm = dlopen("libtbm.so.1", RTLD_NOW);
        plane_fn.get_info = dlsym(tbm, "tbm_surface_get_info");
        plane_fn.get_bo = dlsym(tbm, "tbm_surface_internal_get_bo");
        plane_fn.with_bos = dlsym(tbm, "tbm_surface_internal_create_with_bos");
        if (!plane_fn.get_info || !plane_fn.get_bo || !plane_fn.with_bos) {
            plane_fn.with_bos = NULL;
            return NULL;
        }
    }

    struct tbm_alpha *a = talloc_zero(NULL, struct tbm_alpha);
    tbm_info info = {0};
    a->w = w;
    a->h = h;
    a->surface = fn.create(w / 4, h, TBM_FORMAT_ARGB8888);
    if (!a->surface || fn.map(a->surface, 3, &info))
        goto fail;
    a->data = info.planes[0].ptr;
    a->stride = info.planes[0].stride;
    void *bo = plane_fn.get_bo(a->surface, 0);
    if (!a->data || !bo || a->stride < w)
        goto fail;
    memset(a->data, 0, (size_t)a->stride * h);

    tbm_info one = {
        .width = w, .height = h, .format = TBM_FORMAT_R8, .bpp = 8, .num_planes = 1,
        .size = a->stride * h,
    };
    one.planes[0].stride = a->stride;
    one.planes[0].size = a->stride * h;
    one.planes[0].offset = info.planes[0].offset;
    a->plane = plane_fn.with_bos(&one, &bo, 1);
    if (!a->plane)
        goto fail;

    const int attributes[] = {EGL_IMAGE_PRESERVED_KHR, 1, EGL_NONE};
    a->image = fn.create_image(fn.get_display(), NULL, EGL_NATIVE_SURFACE_TIZEN,
                               a->plane, attributes);
    if (!a->image)
        goto fail;
    while (gl->GetError() != GL_NO_ERROR) {}
    gl->GenTextures(1, &a->gl_texture);
    gl->BindTexture(GL_TEXTURE_2D, a->gl_texture);
    fn.target_texture(GL_TEXTURE_2D, a->image);
    gl->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    gl->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    gl->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    gl->TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    gl->BindTexture(GL_TEXTURE_2D, 0);
    if (gl->GetError() != GL_NO_ERROR)
        goto fail;

    struct ra_tex_params params = {
        .dimensions = 2,
        .w = w, .h = h, .d = 1,
        .format = fmt,
        .render_src = true,
        .src_linear = true,
    };
    a->tex = ra_create_wrapped_tex(ra, &params, a->gl_texture);
    if (a->tex && tbm_alpha_flush(a))
        return a;

fail:
    mp_warn(log, "subtitles: no texture of %dx%d in shared memory\n", w, h);
    tbm_alpha_free(a, ra);
    return NULL;
}

// Unmapping makes the CPU's writes visible to the GPU.
bool tbm_alpha_flush(struct tbm_alpha *a)
{
    tbm_info info = {0};
    fn.unmap(a->surface);
    a->data = fn.map(a->surface, 3, &info) ? NULL : info.planes[0].ptr;
    return a->data;
}

void tbm_alpha_fence(struct tbm_alpha *a, struct ra *ra)
{
    GL *gl = ra_gl_get(ra);
    if (a->fence)
        gl->DeleteSync(a->fence);
    a->fence = gl->FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
}

bool tbm_alpha_done(struct tbm_alpha *a, struct ra *ra, bool wait)
{
    if (!a->fence)
        return true;
    GL *gl = ra_gl_get(ra);
    GLenum res = gl->ClientWaitSync(a->fence, GL_SYNC_FLUSH_COMMANDS_BIT,
                                    wait ? UINT64_C(1000000000) : 0);
    if (res == GL_TIMEOUT_EXPIRED && !wait)
        return false;
    if (res != GL_ALREADY_SIGNALED && res != GL_CONDITION_SATISFIED)
        gl->Finish();
    gl->DeleteSync(a->fence);
    a->fence = NULL;
    return true;
}

void tbm_alpha_free(struct tbm_alpha *a, struct ra *ra)
{
    if (!a)
        return;
    tbm_alpha_done(a, ra, true);
    ra_tex_free(ra, &a->tex);
    if (a->gl_texture)
        ra_gl_get(ra)->DeleteTextures(1, &a->gl_texture);
    if (a->image)
        fn.destroy_image(fn.get_display(), a->image);
    if (a->plane)
        fn.destroy(a->plane);
    if (a->surface) {
        if (a->data)
            fn.unmap(a->surface);
        fn.destroy(a->surface);
    }
    talloc_free(a);
}
