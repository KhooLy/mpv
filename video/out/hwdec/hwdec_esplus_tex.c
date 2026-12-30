/*
 * The TV's decoded pictures as GL textures (Fluxa, Tizen TV).
 *
 * Samsung's player decodes HEVC, H.264, VP9 and AV1 in hardware and usually
 * shows them on its own video plane, which subtitles can only be lined up with
 * by guessing its delay. With esplus_pictures() it hands over each picture
 * instead (NV12, two buffers, by reference). They are imported here without a
 * copy and drawn like any other video, with the subtitles of the same frame.
 *
 * Luma and chroma are separate buffers: each is wrapped in a surface of its own
 * (R8 and GR88), so mpv converts the colours itself. If the driver refuses
 * those, the whole picture is imported as an external texture. With
 * GL_EXT_YUV_target that returns the plain Y, U and V and mpv still converts;
 * without it the driver converts, with a matrix nobody can ask it for.
 *
 * This file is part of mpv. LGPL 2.1 or later.
 */

#include <libavutil/pixfmt.h>

#include <dlfcn.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

#include "common/common.h"
#include "common/msg.h"
#include "osdep/timer.h"
#include "video/fmt-conversion.h"
#include "video/out/gpu/hwdec.h"
#include "video/out/opengl/ra_gl.h"
#include "video/out/tizen_esplus.h"
#include "video/out/tizen_steps.h"

#define FOURCC(a, b, c, d) \
    ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)
#define TBM_R8   FOURCC('R', '8', ' ', ' ')
#define TBM_GR88 FOURCC('G', 'R', '8', '8')
#define TBM_NV12 FOURCC('N', 'V', '1', '2')

#define EGL_NATIVE_SURFACE_TIZEN 0x32A1
#define EGL_IMAGE_PRESERVED_KHR 0x30D2
#define EGL_NONE 0x3038
#ifndef GL_TEXTURE_EXTERNAL_OES
#define GL_TEXTURE_EXTERNAL_OES 0x8D65
#endif

// tbm_surface_info_s, with room to spare for the TV's own version.
struct tbm_info {
    uint32_t width, height, format, bpp, size, num_planes;
    struct { void *ptr; uint32_t size, offset, stride; void *reserved[3]; } planes[4];
    unsigned char spare[1024];
};

static struct {
    void *(*create)(int, int, uint32_t);
    int (*destroy)(void *);
    int (*get_info)(void *, struct tbm_info *);
    void *(*get_bo)(void *, int);
    int (*num_bos)(void *);
    void *(*with_bos)(struct tbm_info *, void **, int);
    void *(*bufmgr_init)(int);
    int (*map)(void *, int, struct tbm_info *);
    int (*unmap)(void *);
    void *(*get_display)(void);
    void *(*get_context)(void);
    void *(*get_proc)(const char *);
    void *(*create_image)(void *, void *, unsigned, void *, const int *);
    unsigned (*destroy_image)(void *, void *);
    void (*target_texture)(unsigned, void *);
    void *(*create_sync)(void *, unsigned, const int *);
    unsigned (*destroy_sync)(void *, void *);
    int (*wait_sync)(void *, void *, int, uint64_t);
    void *display;              // of the fences
} fn;

static int fence_state(void *fence)
{
    int r = fn.wait_sync(fn.display, fence, 0, 0);
    // EGL_CONDITION_SATISFIED_KHR, EGL_TIMEOUT_EXPIRED_KHR; anything else says nothing.
    return r == 0x30F6 ? 1 : r == 0x30F5 ? 0 : -1;
}

static void fence_drop(void *fence)
{
    fn.destroy_sync(fn.display, fence);
}

static bool load(void)
{
    if (fn.target_texture)
        return true;
    void *tbm = dlopen("libtbm.so.1", RTLD_NOW);
    void *egl = dlopen("libEGL.so.1", RTLD_NOW);
    if (!egl)
        egl = dlopen("libEGL.so", RTLD_NOW);
    if (!tbm || !egl)
        return false;
    fn.create = dlsym(tbm, "tbm_surface_create");
    fn.destroy = dlsym(tbm, "tbm_surface_destroy");
    fn.get_info = dlsym(tbm, "tbm_surface_get_info");
    fn.get_bo = dlsym(tbm, "tbm_surface_internal_get_bo");
    fn.num_bos = dlsym(tbm, "tbm_surface_internal_get_num_bos");
    fn.with_bos = dlsym(tbm, "tbm_surface_internal_create_with_bos");
    fn.bufmgr_init = dlsym(tbm, "tbm_bufmgr_init");
    fn.map = dlsym(tbm, "tbm_surface_map");
    fn.unmap = dlsym(tbm, "tbm_surface_unmap");
    fn.get_display = dlsym(egl, "eglGetCurrentDisplay");
    fn.get_context = dlsym(egl, "eglGetCurrentContext");
    fn.get_proc = dlsym(egl, "eglGetProcAddress");
    if (!fn.create || !fn.destroy || !fn.get_info || !fn.get_bo || !fn.with_bos ||
        !fn.bufmgr_init || !fn.get_display || !fn.get_proc)
        return false;
    fn.create_image = fn.get_proc("eglCreateImageKHR");
    fn.destroy_image = fn.get_proc("eglDestroyImageKHR");
    if (!fn.create_image || !fn.destroy_image)
        return false;
    fn.bufmgr_init(-1);
    fn.create_sync = fn.get_proc("eglCreateSyncKHR");
    fn.destroy_sync = fn.get_proc("eglDestroySyncKHR");
    fn.wait_sync = fn.get_proc("eglClientWaitSyncKHR");
    fn.display = fn.get_display();
    if (!fn.destroy_sync || !fn.wait_sync || !fn.display)
        fn.create_sync = NULL;
    esplus_picture_fences(fence_state, fence_drop);
    fn.target_texture = fn.get_proc("glEGLImageTargetTexture2DOES");
    return !!fn.target_texture;
}

// One imported picture.
struct import {
    struct es_picture *pic;
    void *fence;                // done once the GPU has read it for the last time
    double pts;
    unsigned generation;
    bool kept;                  // tex[] belongs to priv.kept
    void *surfaces[2];          // our wrappers around its buffers
    void *images[2];
    GLuint textures[2];
    struct ra_tex *tex[2];
};

// Pictures the GPU may still be reading, besides the last one: that is drawn
// over 80 ms after it. One more, and the TV ran out of buffers and left a
// picture out when a scene got heavy.
#define KEEP 1

// The decoder writes into the same few buffers again and again. Taking each picture
// in anew maps 22 MB into the GPU and unmaps them, 24 times a second. Both change the
// memory map of the process, so they wait for every thread that is just getting a new
// page, and all others wait behind them. So each buffer stays mapped until its player
// goes. libtbm has one tbm_bo for a buffer as long as someone holds it.
#define KEPT 24
struct kept {
    unsigned generation;        // of the player
    void *bo[2];
    uint32_t offset[2];
    int64_t used;
    struct import im;           // of a wrapper of our own around the buffers: the
                                // picture's surface goes back to the player
};

struct priv {
    struct kept kept[KEPT];
    bool keep_off;              // the buffers do not come back
    unsigned kept_generation;
    int new_in_a_row;
    int hits, misses;
    void *context;              // the textures are from
    bool external;              // one external texture instead of two planes
    bool yuv;                   // and it returns Y, U, V
    struct import now;
    struct import old[KEEP];
    struct ra_tex *black[2];    // until the first picture is there
    int64_t logged;
    int64_t import_ns;
    int imports;
};

static void *wrap_plane(void *surface, int n, uint32_t format, int bpp, int w, int h)
{
    struct tbm_info info = {0};
    if (fn.get_info(surface, &info))
        return NULL;
    void *bo = fn.get_bo(surface, info.num_planes > 1 ? n : 0);
    int bos = 1;
    // Surfaces with all planes in one buffer have the offset in the plane.
    if (!bo) {
        bo = fn.get_bo(surface, 0);
        bos = 0;
    }
    if (!bo)
        return NULL;
    struct tbm_info one = {
        .width = w, .height = h, .format = format, .bpp = bpp,
        .num_planes = 1,
    };
    one.planes[0].stride = info.planes[n].stride;
    one.planes[0].offset = bos ? 0 : info.planes[n].offset;
    one.planes[0].size = info.planes[n].stride * h;
    one.size = one.planes[0].size;
    return fn.with_bos(&one, &bo, 1);
}

static bool import_one(struct ra_hwdec_mapper *mapper, struct import *im, int n,
                       void *surface, GLenum target)
{
    GL *gl = ra_gl_get(mapper->ra);
    const int attributes[] = {EGL_IMAGE_PRESERVED_KHR, 1, EGL_NONE};
    while (gl->GetError() != GL_NO_ERROR) {}
    im->images[n] = fn.create_image(fn.get_display(), NULL, EGL_NATIVE_SURFACE_TIZEN,
                                    surface, attributes);
    if (!im->images[n])
        return false;
    gl->GenTextures(1, &im->textures[n]);
    gl->BindTexture(target, im->textures[n]);
    fn.target_texture(target, im->images[n]);
    gl->TexParameteri(target, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    gl->TexParameteri(target, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    gl->TexParameteri(target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    gl->TexParameteri(target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    gl->BindTexture(target, 0);
    return gl->GetError() == GL_NO_ERROR;
}

static void drop_import(struct ra_hwdec_mapper *mapper, struct import *im)
{
    GL *gl = ra_gl_get(mapper->ra);
    struct esplus_sink *sink = mapper->owner->priv;
    for (int n = 0; n < 2 && !im->kept; n++) {
        ra_tex_free(mapper->ra, &im->tex[n]);
        if (im->textures[n])
            gl->DeleteTextures(1, &im->textures[n]);
        if (im->images[n])
            fn.destroy_image(fn.get_display(), im->images[n]);
        if (im->surfaces[n])
            fn.destroy(im->surfaces[n]);
    }
    if (im->pic)
        esplus_picture_return(sink->session, im->pic, im->generation, im->fence);
    *im = (struct import){0};
}

static bool import_surface(struct ra_hwdec_mapper *mapper, struct import *im, void *surface)
{
    struct priv *p = mapper->priv;
    int w = mapper->src_params.w, h = mapper->src_params.h;
    for (int n = 0; n < (p->external ? 1 : 2); n++) {
        void *from = surface;
        int pw = n ? (w + 1) / 2 : w, ph = n ? (h + 1) / 2 : h;
        if (!p->external) {
            from = im->surfaces[n] = wrap_plane(surface, n, n ? TBM_GR88 : TBM_R8,
                                                n ? 16 : 8, pw, ph);
            if (!from)
                return false;
        }
        if (!import_one(mapper, im, n, from,
                        p->external ? GL_TEXTURE_EXTERNAL_OES : GL_TEXTURE_2D))
            return false;
        struct ra_tex_params params = {
            .dimensions = 2,
            .w = pw, .h = ph, .d = 1,
            .format = ra_find_unorm_format(mapper->ra, 1, p->external ? 4 : n + 1),
            .render_src = true,
            .src_linear = true,
            .external_oes = p->external,
            .external_yuv = p->yuv,
        };
        if (!params.format)
            return false;
        im->tex[n] = ra_create_wrapped_tex(mapper->ra, &params, im->textures[n]);
        if (!im->tex[n])
            return false;
    }
    return true;
}

static bool kept_in_use(struct priv *p, struct kept *c)
{
    bool used = p->now.kept && p->now.tex[0] == c->im.tex[0];
    for (int n = 0; n < KEEP; n++)
        used |= p->old[n].kept && p->old[n].tex[0] == c->im.tex[0];
    return used;
}

// Lets go of the buffers of players that are gone, or of all of them; not of those
// that are still drawn with.
static void kept_trim(struct ra_hwdec_mapper *mapper, unsigned generation, bool all)
{
    struct priv *p = mapper->priv;
    all |= p->keep_off || !(atomic_load(&esplus_fix) & ESPLUS_FIX_IMPORTS);
    for (int n = 0; n < KEPT; n++) {
        struct kept *c = &p->kept[n];
        if (c->bo[0] && (all || c->generation != generation) && !kept_in_use(p, c)) {
            drop_import(mapper, &c->im);
            *c = (struct kept){0};
        }
    }
}

// The texture of the buffer that a picture is in, made when the buffer is a new one.
static bool import_kept(struct ra_hwdec_mapper *mapper, struct import *im, void *surface)
{
    struct priv *p = mapper->priv;
    if (!p->external || p->keep_off || !fn.num_bos || !fn.get_context ||
        !(atomic_load(&esplus_fix) & ESPLUS_FIX_IMPORTS))
        return false;
    struct tbm_info info = {0};
    int num = fn.num_bos(surface);
    if (num < 1 || num > 2 || fn.get_info(surface, &info) || info.num_planes != 2)
        return false;
    void *bo[2] = {fn.get_bo(surface, 0), num > 1 ? fn.get_bo(surface, 1) : NULL};
    if (!bo[0] || (num > 1 && !bo[1]))
        return false;
    if (p->kept_generation != im->generation) {
        p->kept_generation = im->generation;
        p->new_in_a_row = 0;
    }

    struct kept *c = NULL;
    for (int n = 0; n < KEPT; n++) {
        struct kept *o = &p->kept[n];
        if (o->bo[0] == bo[0] && o->bo[1] == bo[1] && o->generation == im->generation &&
            o->offset[0] == info.planes[0].offset && o->offset[1] == info.planes[1].offset)
        {
            // The decoder has written into it since: only binding the image again
            // promises that the GPU reads what is in it now.
            esplus_step("binding a known buffer");
            GL *gl = ra_gl_get(mapper->ra);
            gl->BindTexture(GL_TEXTURE_EXTERNAL_OES, o->im.textures[0]);
            fn.target_texture(GL_TEXTURE_EXTERNAL_OES, o->im.images[0]);
            gl->BindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
            p->new_in_a_row = 0;
            p->hits++;
            o->used = mp_time_ns();
            im->tex[0] = o->im.tex[0];
            return im->kept = true;
        }
        if (!kept_in_use(p, o) && (!c || o->used < c->used))
            c = o;
    }
    // Pictures in ever new buffers: then this only holds memory.
    p->misses++;
    if (++p->new_in_a_row > KEPT) {
        MP_WARN(mapper, "TV pictures: the buffers do not come back, each picture is "
                "taken in anew\n");
        p->keep_off = true;
        kept_trim(mapper, 0, true);
        return false;
    }
    if (!c)
        return false;
    if (c->bo[0])
        drop_import(mapper, &c->im);
    *c = (struct kept){.generation = im->generation, .bo = {bo[0], bo[1]},
                       .offset = {info.planes[0].offset, info.planes[1].offset},
                       .used = mp_time_ns()};
    void *own = fn.with_bos(&info, bo, num);
    bool ok = own && import_surface(mapper, &c->im, own);
    c->im.surfaces[0] = own; // holds the buffers
    if (!ok) {
        MP_WARN(mapper, "TV pictures: a buffer could not be kept, each picture is taken "
                "in anew\n");
        drop_import(mapper, &c->im);
        *c = (struct kept){0};
        p->keep_off = true;
        return false;
    }
    p->context = fn.get_context();
    im->tex[0] = c->im.tex[0];
    return im->kept = true;
}

static bool import_picture(struct ra_hwdec_mapper *mapper, struct import *im, void *surface)
{
    return import_kept(mapper, im, surface) || import_surface(mapper, im, surface);
}

// The player is about to go. Its buffers are 22 MB each, and the next one needs room.
static void mapper_release(struct ra_hwdec_mapper *mapper)
{
    struct priv *p = mapper->priv;
    // Textures can only go where they came from; otherwise mapper_map() does it.
    if (p->context && fn.get_context() == p->context) {
        int64_t start = mp_time_ns();
        int num = 0;
        for (int n = 0; n < KEPT; n++)
            num += !!p->kept[n].bo[0];
        kept_trim(mapper, 0, true);
        if (num) {
            MP_INFO(mapper, "TV pictures: let go of %d buffers in %.1f ms\n", num,
                    (mp_time_ns() - start) / 1e6);
        }
    }
}

// What a sampler returns for the middle of a surface; false if it cannot be used.
static bool read_sampler(GL *gl, GLuint texture, const char *extension,
                         const char *sampler, unsigned char out[4])
{
    static const char vert[] =
        "#version 300 es\n"
        "void main() {\n"
        "    vec2 p = vec2(gl_VertexID & 1, gl_VertexID >> 1) * 4.0 - 1.0;\n"
        "    gl_Position = vec4(p, 0.0, 1.0);\n"
        "}\n";
    char frag[512];
    snprintf(frag, sizeof(frag),
             "#version 300 es\n"
             "#extension GL_OES_EGL_image_external_essl3 : enable\n"
             "#extension %s : require\n"
             "precision highp float;\n"
             "uniform %s t;\n"
             "out vec4 c;\n"
             "void main() { c = texture(t, vec2(0.5)); }\n", extension, sampler);
    const char *src[2] = {vert, frag};
    GLuint program = gl->CreateProgram();
    for (int n = 0; n < 2; n++) {
        GLuint s = gl->CreateShader(n ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
        gl->ShaderSource(s, 1, &src[n], NULL);
        gl->CompileShader(s);
        gl->AttachShader(program, s);
        gl->DeleteShader(s);
    }
    gl->LinkProgram(program);
    GLint linked = 0;
    gl->GetProgramiv(program, GL_LINK_STATUS, &linked);
    bool ok = false;
    if (linked) {
        GLint old_fbo = 0;
        gl->GetIntegerv(GL_FRAMEBUFFER_BINDING, &old_fbo);
        GLuint fbo, target;
        gl->GenTextures(1, &target);
        gl->BindTexture(GL_TEXTURE_2D, target);
        gl->TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        gl->BindTexture(GL_TEXTURE_2D, 0);
        gl->GenFramebuffers(1, &fbo);
        gl->BindFramebuffer(GL_FRAMEBUFFER, fbo);
        gl->FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
        gl->Viewport(0, 0, 4, 4);
        gl->UseProgram(program);
        gl->ActiveTexture(GL_TEXTURE0);
        gl->BindTexture(GL_TEXTURE_EXTERNAL_OES, texture);
        gl->DrawArrays(GL_TRIANGLES, 0, 3);
        gl->ReadPixels(1, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, out);
        ok = gl->GetError() == GL_NO_ERROR;
        gl->BindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
        gl->UseProgram(0);
        gl->BindFramebuffer(GL_FRAMEBUFFER, old_fbo);
        gl->DeleteFramebuffers(1, &fbo);
        gl->DeleteTextures(1, &target);
    }
    gl->DeleteProgram(program);
    while (gl->GetError() != GL_NO_ERROR) {}
    return ok;
}

// Draw a surface of one known colour both ways: does the driver return plain
// Y, U, V, and what would its own conversion have made of it?
static bool check_yuv(struct ra_hwdec_mapper *mapper)
{
    GL *gl = ra_gl_get(mapper->ra);
    const char *ext = "GL_EXT_YUV_target";
    if (!fn.map || !fn.unmap || !gl_check_extension(gl->extensions, ext)) {
        MP_WARN(mapper, "TV pictures: no %s, the driver converts the colours\n", ext);
        return false;
    }
    enum { Y = 100, U = 90, V = 180 };
    bool ok = false;
    void *surface = fn.create(64, 64, TBM_NV12);
    struct tbm_info info = {0};
    if (surface && !fn.map(surface, 3, &info)) {
        for (int y = 0; y < 64; y++)
            memset((char *)info.planes[0].ptr + y * info.planes[0].stride, Y, 64);
        for (int y = 0; y < 32; y++) {
            unsigned char *c = (unsigned char *)info.planes[1].ptr + y * info.planes[1].stride;
            for (int x = 0; x < 64; x += 2) {
                c[x] = U;
                c[x + 1] = V;
            }
        }
        fn.unmap(surface);
        struct import im = {0};
        unsigned char yuv[4] = {0}, rgb[4] = {0};
        if (import_one(mapper, &im, 0, surface, GL_TEXTURE_EXTERNAL_OES)) {
            bool drv = read_sampler(gl, im.textures[0], "GL_OES_EGL_image_external_essl3",
                                    "samplerExternalOES", rgb);
            bool raw = read_sampler(gl, im.textures[0], ext, "__samplerExternal2DY2YEXT", yuv);
            ok = raw && abs(yuv[0] - Y) < 4 && abs(yuv[1] - U) < 4 && abs(yuv[2] - V) < 4;
            MP_INFO(mapper, "TV pictures: YUV %d/%d/%d comes back as %d/%d/%d (%s) | the "
                    "driver's own RGB %d/%d/%d (%s; BT.601 is 181/70/21, BT.709 191/78/17)\n",
                    Y, U, V, yuv[0], yuv[1], yuv[2], ok ? "good, mpv converts" : "not usable",
                    rgb[0], rgb[1], rgb[2], drv ? "read" : "failed");
        }
        drop_import(mapper, &im);
    }
    if (surface)
        fn.destroy(surface);
    return ok;
}

static int mapper_init(struct ra_hwdec_mapper *mapper)
{
    struct priv *p = mapper->priv;
    if (!ra_is_gl(mapper->ra) || !load()) {
        MP_ERR(mapper, "TV pictures: tbm or EGL functions missing\n");
        return -1;
    }

    // Which import does the driver take? Tried on a surface of our own.
    bool ok[2] = {0};
    void *probe = fn.create(64, 64, TBM_NV12);
    if (probe) {
        for (int n = 0; n < 2; n++) {
            struct import im = {0};
            im.surfaces[0] = wrap_plane(probe, n, n ? TBM_GR88 : TBM_R8, n ? 16 : 8,
                                        n ? 32 : 64, n ? 32 : 64);
            ok[n] = im.surfaces[0] && import_one(mapper, &im, 0, im.surfaces[0], GL_TEXTURE_2D);
            drop_import(mapper, &im);
        }
        fn.destroy(probe);
    }
    p->external = !ok[0] || !ok[1];
    MP_INFO(mapper, "TV pictures: luma texture %s, chroma texture %s -> %s\n",
            ok[0] ? "ok" : "refused", ok[1] ? "ok" : "refused",
            p->external ? "one external texture" : "two planes");
    static int yuv_works = -1;  // the same all session: drawn and read once
    if (p->external && yuv_works < 0)
        yuv_works = check_yuv(mapper);
    p->yuv = mapper->yuv_order = p->external && yuv_works > 0;

    mapper->tv_pictures = mapper->tv_empty = true;

    mapper->dst_params = mapper->src_params;
    mapper->dst_params.imgfmt = p->yuv ? pixfmt2imgfmt(AV_PIX_FMT_VUYX) :
                                p->external ? IMGFMT_RGB0 : IMGFMT_NV12;
    mapper->dst_params.hw_subfmt = 0;
    // The TV delivers 8 bits, whatever the file has.
    mapper->dst_params.repr.bits = (struct pl_bit_encoding){0};

    static const uint8_t dark[2][4] = {{16, 16, 16, 255}, {128, 128, 128, 128}};
    static const uint8_t none[4], dark_yuv[4] = {16, 128, 128, 255};
    for (int n = 0; n < (p->external ? 1 : 2); n++) {
        struct ra_tex_params params = {
            .dimensions = 2, .w = 1, .h = 1, .d = 1,
            .format = ra_find_unorm_format(mapper->ra, 1, p->external ? 4 : n + 1),
            .render_src = true, .src_linear = true,
            .initial_data = (void *)(p->yuv ? dark_yuv : p->external ? none : dark[n]),
        };
        p->black[n] = params.format ? ra_tex_create(mapper->ra, &params) : NULL;
        if (!p->black[n])
            return -1;
        mapper->tex[n] = p->black[n];
    }
    return 0;
}

static void mapper_uninit(struct ra_hwdec_mapper *mapper)
{
    struct priv *p = mapper->priv;
    if (fn.target_texture) {
        ra_gl_get(mapper->ra)->Finish();
        drop_import(mapper, &p->now);
        for (int n = 0; n < KEEP; n++)
            drop_import(mapper, &p->old[n]);
        kept_trim(mapper, 0, true);
    }
    for (int n = 0; n < 2; n++) {
        mapper->tex[n] = NULL;
        ra_tex_free(mapper->ra, &p->black[n]);
    }
}

// Test: the clip shows each picture's number as 12 black or white squares at the top left.
static void read_mark(struct ra_hwdec_mapper *mapper, void *surface, double pts)
{
    static int num, off[9], last = 99;
    struct tbm_info info = {0};
    if (!fn.map || !fn.unmap || fn.map(surface, 1, &info))
        return;
    const uint8_t *row = (const uint8_t *)info.planes[0].ptr + 32 * info.planes[0].stride;
    int shown = 0;
    bool clear = true;
    for (int n = 0; n < 12; n++) {
        int v = row[n * 64 + 32];
        shown |= (v > 126) << n;
        clear &= v < 60 || v > 190;
    }
    fn.unmap(surface);
    int d = shown - (int)lrint(pts * 24000 / 1001);
    if (d != last && num < 100000)
        MP_INFO(mapper, "mark: %.3f shows picture %d, off by %d%s\n", pts, shown, d,
                clear ? "" : " (not clear)");
    last = d;
    off[MPCLAMP(d, -4, 4) + 4]++;
    if (++num % 120 == 0) {
        MP_INFO(mapper, "marks: off by <-3/-3/-2/-1/0/1/2/3/>3: %d %d %d %d %d %d %d %d %d\n",
                off[0], off[1], off[2], off[3], off[4], off[5], off[6], off[7], off[8]);
        memset(off, 0, sizeof(off));
    }
}

static int mapper_map(struct ra_hwdec_mapper *mapper)
{
    struct priv *p = mapper->priv;
    struct esplus_sink *sink = mapper->owner->priv;
    double pts = mapper->src->pts;
    mapper->stayed = false;
    if (pts == MP_NOPTS_VALUE)
        return 0;
    unsigned generation = esplus_picture_generation();
    esplus_step("letting go of old buffers");
    kept_trim(mapper, generation, false);
    esplus_step("waiting for the TV's picture");
    // The TV hands a picture over when its clock reaches it, about 20 ms before
    // mpv's own time for it. Without one, the last picture stays, and so do
    // the subtitles that belong to it.
    struct es_picture *pic = esplus_picture_take(sink->session, pts, 0.07, generation);
    mapper->stayed = p->now.pic;
    mapper->stayed_pts = p->now.pts;
    if (!pic)
        return 0;

    int64_t start = mp_time_ns();
    if (esplus_test)
        read_mark(mapper, esplus_picture_surface(pic), pts);
    struct import im = {.pic = pic, .pts = pts, .generation = generation};
    esplus_step("mapping a new picture");
    if (!import_picture(mapper, &im, esplus_picture_surface(pic))) {
        if (!p->logged)
            MP_ERR(mapper, "TV pictures: a picture could not be imported\n");
        p->logged = start;
        drop_import(mapper, &im);
        return 0;
    }
    esplus_step("unmapping an old picture");
    drop_import(mapper, &p->old[KEEP - 1]);
    for (int n = KEEP - 1; n > 0; n--)
        p->old[n] = p->old[n - 1];
    p->old[0] = p->now;
    // The GPU can be 100 ms behind. The TV then decoded into the picture it was
    // reading, and parts of two pictures were on screen.
    esplus_step("making a fence");
    if (p->old[0].pic && fn.create_sync)
        p->old[0].fence = fn.create_sync(fn.display, 0x30F9, NULL); // EGL_SYNC_FENCE_KHR
    GL *gl = ra_gl_get(mapper->ra);
    if (p->old[0].fence) {
        gl->Flush();    // another thread asks for it, which does not send it off
    } else if (p->old[0].pic) {
        esplus_step("no fence, waiting for the GPU");
        gl->Finish();
    }
    // Only if a fence could not be asked: everything before this is done then.
    if (esplus_fences_broken()) {
        esplus_step("broken fence, waiting for the GPU");
        gl->Finish();
        esplus_fences_finished();
    }
    // The player leaves pictures out when it runs out of buffers.
    esplus_step("unmapping the last picture");
    drop_import(mapper, &p->old[0]);
    p->now = im;
    mapper->stayed = false;
    mapper->tv_empty = false;
    if (mapper->tv_generation != generation)
        mapper->first_pts = pts;
    mapper->tv_generation = generation;
    for (int n = 0; n < 2; n++)
        mapper->tex[n] = p->now.tex[n];

    int64_t now = mp_time_ns();
    p->import_ns += now - start;
    p->imports++;
    if (!p->logged || now - p->logged > MP_TIME_S_TO_NS(10)) {
        MP_INFO(mapper, "TV pictures imported: %d, %.2f ms each | %d in known buffers, "
                "%d in new ones\n", p->imports, p->import_ns / 1e6 / p->imports,
                p->hits, p->misses);
        p->hits = p->misses = 0;
        p->logged = now;
        p->import_ns = p->imports = 0;
    }
    return 0;
}

static void mapper_unmap(struct ra_hwdec_mapper *mapper)
{
    // The picture stays until newer ones replaced it (the GPU reads it late).
}

const struct ra_hwdec_mapper_driver esplus_tex_mapper = {
    .priv_size = sizeof(struct priv),
    .init = mapper_init,
    .uninit = mapper_uninit,
    .map = mapper_map,
    .release = mapper_release,
    .unmap = mapper_unmap,
};
