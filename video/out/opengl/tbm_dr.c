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
#include <unistd.h>

#include "common/common.h"
#include "common/msg.h"
#include "mpv_talloc.h"
#include "osdep/threads.h"
#include "osdep/timer.h"
#include "video/out/gpu/ra.h"
#include "ra_gl.h"
#include "tbm_dr.h"
#include "video/out/tizen_steps.h"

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

// All buffers, to find the one of a picture from the decoder's thread.
static struct {
    mp_static_mutex lock;
    struct tbm_dr *list[128];
} all = {.lock = MP_STATIC_MUTEX_INITIALIZER};

static void list_buffer(struct tbm_dr *old, struct tbm_dr *new)
{
    mp_mutex_lock(&all.lock);
    for (int n = 0; n < 128; n++) {
        if (all.list[n] == old) {
            all.list[n] = new;
            break;
        }
    }
    mp_mutex_unlock(&all.lock);
}

bool tbm_dr_enabled(void)
{
    const char *env = getenv("MPV_TBM_DR");
    return env && strcmp(env, "1") == 0;
}

// A surface of *row_texels x rows whose rows are not padded, mapped. *row_texels can grow.
static void *make_surface(struct mp_log *log, int *row_texels, int rows, tbm_info *info)
{
    // The texture is row_texels wide, so the bytes after them in a padded
    // row are out of its reach: if the surface pads its rows, ask again for
    // a surface as wide as its stride.
    for (int attempt = 0; ; attempt++) {
        TRACE("alloc %dx%d\n", *row_texels, rows);
        void *surface = fn.create(*row_texels, rows, TBM_FORMAT_ARGB8888);
        TRACE("surface %p\n", surface);
        if (!surface) {
            mp_warn(log, "tbm zero-copy: surface %dx%d not created\n", *row_texels, rows);
            return NULL;
        }
        memset(info, 0xA5, sizeof(*info));
        if (fn.map(surface, 3, info) || !info->planes[0].ptr ||
            (info->planes[0].stride & 3) ||
            info->planes[0].stride < (uint32_t)*row_texels * 4 ||
            info->planes[0].stride / 4 > INT_MAX)
        {
            mp_warn(log, "tbm zero-copy: map failed\n");
            fn.destroy(surface);
            return NULL;
        }
        if (info->planes[0].stride == (uint32_t)*row_texels * 4) {
            // Its pages come into our memory only when they are first written: 1500 for each
            // buffer, in the decoder's threads and up to 20 s after the start. So all of them now.
            if (atomic_load(&esplus_fix) & ESPLUS_FIX_EARLY_BUFFERS) {
                size_t size = (size_t)info->planes[0].stride * rows;
                for (size_t n = 0; n < size; n += 4096)
                    ((volatile uint8_t *)info->planes[0].ptr)[n] = 0;
            }
            return surface;
        }
        TRACE("stride %u for %d texels\n", info->planes[0].stride, *row_texels);
        fn.unmap(surface);
        fn.destroy(surface);
        if (attempt) {
            mp_warn(log, "tbm zero-copy: surface rows padded\n");
            return NULL;
        }
        *row_texels = info->planes[0].stride / 4;
    }
}

// Making a surface takes 13 to 54 ms on the S95C (6 MB of connected memory, and the system
// may have to clear it out first). libtbm holds its lock all that time. So the decoder's
// thread makes it and the drawing thread only takes it.
static struct {
    mp_static_mutex lock;
    int asked_texels, texels, rows; // of the last buffer: as asked for and as it became
    void *surface;                  // of that size, waiting to be taken
    tbm_info info;
} ahead = {.lock = MP_STATIC_MUTEX_INITIALIZER};

static void drop_surface(void *surface)
{
    if (surface) {
        fn.unmap(surface);
        fn.destroy(surface);
    }
}

void tbm_dr_make_ahead(struct mp_log *log, bool other_size)
{
    mp_mutex_lock(&ahead.lock);
    if (other_size)
        ahead.rows = 0;
    int texels = ahead.texels, rows = ahead.rows;
    bool want = rows && !ahead.surface && (atomic_load(&esplus_fix) & ESPLUS_FIX_MAKE);
    mp_mutex_unlock(&ahead.lock);
    if (!want)
        return;
    tbm_info info;
    int64_t start = mp_time_ns();
    void *surface = make_surface(log, &texels, rows, &info);
    if (!surface)
        return; // the drawing thread tries it, as before
    mp_mutex_lock(&ahead.lock);
    if (!ahead.surface && ahead.rows == rows && ahead.texels == texels) {
        ahead.surface = surface;
        ahead.info = info;
        surface = NULL;
    }
    mp_mutex_unlock(&ahead.lock);
    drop_surface(surface);
    mp_info(log, "decoder buffer made ahead in %.0f ms\n", (mp_time_ns() - start) / 1e6);
}

struct tbm_dr *tbm_dr_alloc(void *ta_parent, struct mp_log *log,
                            int row_texels, int rows)
{
    if (!load(log))
        return NULL;
    if (row_texels <= 0 || rows <= 0)
        return NULL;
    tbm_info info;
    int asked = row_texels;
    mp_mutex_lock(&ahead.lock);
    void *surface = ahead.surface;
    ahead.surface = NULL;
    bool fits = surface && ahead.asked_texels == asked && ahead.rows == rows;
    if (fits) {
        info = ahead.info;
        row_texels = ahead.texels;
    }
    mp_mutex_unlock(&ahead.lock);
    if (!fits) {
        drop_surface(surface);
        surface = make_surface(log, &row_texels, rows, &info);
        if (!surface)
            return NULL;
        mp_mutex_lock(&ahead.lock);
        ahead.asked_texels = asked;
        ahead.texels = row_texels;
        ahead.rows = rows;
        mp_mutex_unlock(&ahead.lock);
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
    list_buffer(NULL, dr);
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

// Test (esplus-fix with 4): the driver's tables have 16 bit formats that libtbm does not
// make. Does it take our memory as one, past libtbm? Then the GPU could filter the
// samples itself, and the shader need not put them together from bytes.
static void probe_16bit(struct tbm_dr *dr, struct ra *ra, struct mp_log *log)
{
    static bool done;
    if (done || !(atomic_load(&esplus_fix) & ESPLUS_FIX_WATCH))
        return;
    done = true;
    void *tbm = dlopen("libtbm.so.1", RTLD_NOW), *egl = dlopen("libEGL.so.1", RTLD_NOW);
    void *(*get_bo)(void *, int) = tbm ? dlsym(tbm, "tbm_surface_internal_get_bo") : NULL;
    int (*export_fd)(void *) = tbm ? dlsym(tbm, "tbm_bo_export_fd") : NULL;
    const char *(*query)(void *, int) = egl ? dlsym(egl, "eglQueryString") : NULL;
    void *display = fn.get_display();
    const char *ext = query ? query(display, 0x3055) : NULL; // EGL_EXTENSIONS
    bool dma = ext && strstr(ext, "EGL_EXT_image_dma_buf_import");
    void *bo = get_bo ? get_bo(dr->surface, 0) : NULL;
    int fd = dma && bo && export_fd ? export_fd(bo) : -1;
    mp_info(log, "16 bit probe: import of plain buffers %s, buffer %s\n",
            dma ? "yes" : "no", fd >= 0 ? "yes" : "no");
    static const struct { const char *name; uint32_t fourcc; int bytes; } formats[] = {
        {"R16", 0x20363152, 2}, {"GR32", 0x32335247, 4}, {"AR24", TBM_FORMAT_ARGB8888, 4},
    };
    GL *gl = ra_gl_get(ra);
    for (int n = 0; n < 3 && fd >= 0; n++) {
        const int attributes[] = {
            0x3057, dr->row_texels * 4 / formats[n].bytes, 0x3056, 64, // width, height
            0x3271, (int)formats[n].fourcc, 0x3272, fd, 0x3273, 0, // format, buffer, offset
            0x3274, dr->row_texels * 4, EGL_NONE,                  // bytes per row
        };
        void *image = fn.create_image(display, NULL, 0x3270, NULL, attributes);
        GLenum error = 0;
        if (image) {
            GLuint texture = 0;
            while (gl->GetError() != GL_NO_ERROR) {}
            gl->GenTextures(1, &texture);
            gl->BindTexture(GL_TEXTURE_2D, texture);
            fn.target_texture(GL_TEXTURE_2D, image);
            error = gl->GetError();
            gl->BindTexture(GL_TEXTURE_2D, 0);
            gl->DeleteTextures(1, &texture);
            fn.destroy_image(display, image);
        }
        mp_info(log, "16 bit probe: %s %s, GL error 0x%x\n", formats[n].name,
                image ? "taken" : "refused", (unsigned)error);
    }
    if (fd >= 0)
        close(fd);
}

// Making a picture visible to the GPU goes through locks of libtbm and of the TV's display
// driver, which others use too. The drawing thread did it in the last moment and once slept
// 136 ms in it (which lock is not known). The picture is decoded up to a second before that,
// so a wait here is not seen. unmap cleans the processor's cache and lets the buffer go, map
// takes it back: the memory stays mapped (libtbm unmaps it only when it frees the buffer),
// so other decoder threads can go on reading the picture.
void tbm_dr_hand_over(const void *data, struct mp_log *log)
{
    if (!(atomic_load(&esplus_fix) & ESPLUS_FIX_AHEAD) ||
        !(atomic_load(&esplus_fix) & ESPLUS_FIX_DIRECT))
        return;
    struct tbm_dr *dr = NULL;
    mp_mutex_lock(&all.lock);
    for (int n = 0; n < 128 && !dr; n++) {
        struct tbm_dr *b = all.list[n];
        if (b && (const unsigned char *)data >= b->data &&
            (const unsigned char *)data < b->data + b->size)
            dr = b;
    }
    mp_mutex_unlock(&all.lock);
    if (!dr)
        return;
    tbm_info info = {0};
    esplus_hand_over_watch(true);
    int64_t start = mp_time_ns();
    fn.unmap(dr->surface);
    int64_t between = mp_time_ns();
    bool ok = !fn.map(dr->surface, 3, &info) && info.planes[0].ptr == dr->data;
    int64_t end = mp_time_ns();
    esplus_hand_over_watch(false);
    atomic_store(&dr->handed_over, ok); // if not, the drawing thread tries again

    static struct { int64_t since, sum, worst; int num, slow; } s;
    mp_mutex_lock(&all.lock);
    if (!s.since)
        s.since = start;
    s.sum += end - start;
    s.worst = MPMAX(s.worst, end - start);
    s.num++;
    if (end - start > MP_TIME_MS_TO_NS(25)) {
        s.slow++;
        mp_info(log, "handing a picture over ahead waited %.0f ms: %.0f to clean the cache and "
                "let go, %.0f to take it back\n", (end - start) / 1e6,
                (between - start) / 1e6, (end - between) / 1e6);
    }
    if (end - s.since > MP_TIME_S_TO_NS(10)) {
        mp_info(log, "pictures handed to the GPU ahead 10s: %d, %.2f ms each, worst %.1f, "
                "%d over 25\n", s.num, s.sum / 1e6 / s.num, s.worst / 1e6, s.slow);
        s.sum = s.worst = s.num = s.slow = 0;
        s.since = end;
    }
    mp_mutex_unlock(&all.lock);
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
    probe_16bit(dr, ra, log);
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
    list_buffer(dr, NULL);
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
