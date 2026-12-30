#include <dlfcn.h>
#include <math.h>

#include "options/m_config.h"
#include "options/options.h"
#include "video/out/gpu/hwdec.h"
#include "video/out/opengl/ra_gl.h"
#include "video/out/tizen_esplus.h"

struct priv {
    struct esplus_sink sink;
    double latency;
    double drift;
    bool tracking;
};

static void window_size(void *window, int *w, int *h)
{
    *w = 1920;
    *h = 1080;
    void *lib = dlopen("libecore_wl2.so.1", RTLD_LAZY | RTLD_NOLOAD);
    if (!lib)
        return;
    void (*geometry)(void *, int *, int *, int *, int *) =
        (void (*)(void *, int *, int *, int *, int *))dlsym(lib, "ecore_wl2_window_geometry_get");
    int x, y, gw = 0, gh = 0;
    if (geometry)
        geometry(window, &x, &y, &gw, &gh);
    if (gw > 0 && gh > 0) {
        *w = gw;
        *h = gh;
    }
    dlclose(lib);
}

static double plane_latency(struct mp_log *log)
{
    void *lib = dlopen("libavoc.so", RTLD_NOW);
    int (*get_delay)(int *, int) =
        lib ? (int (*)(int *, int))dlsym(lib, "avoc_get_delay") : NULL;
    int ms = 0;
    if (!get_delay || get_delay(&ms, 2) != 0 || ms < 0 || ms > 500) {
        mp_warn(log, "The TV does not report its video delay\n");
        return 0;
    }
    mp_verbose(log, "TV video delay: %d ms\n", ms);
    return ms / 1e3;
}

static int init(struct ra_hwdec *hw)
{
    struct priv *p = hw->priv;

    struct mp_vo_opts *opts = mp_get_config_group(NULL, hw->global, &vo_sub_opts);
    int64_t wid = opts->WinID;
    talloc_free(opts);
    if (wid <= 0) {
        MP_VERBOSE(hw, "No window given (--wid), not using the video plane\n");
        return -1;
    }

    p->sink.session = esplus_get(hw->log);
    if (!p->sink.session)
        return -1;
    // One of the two drivers: the TV's video plane, or its pictures as textures.
    bool textures = !!hw->driver->mapper;
    if (textures) {
        // The driver takes the pictures as external textures only.
        static const char *es2[] = {"GL_OES_EGL_image_external", 0};
        static const char *es3[] = {"GL_OES_EGL_image_external_essl3", 0};
        static const char *raw[] = {"GL_OES_EGL_image_external_essl3",
                                    "GL_EXT_YUV_target", 0};
        GL *gl = hw->ra_ctx && ra_is_gl(hw->ra_ctx->ra) ? ra_gl_get(hw->ra_ctx->ra) : NULL;
        if (gl && gl_check_extension(gl->extensions, es3[0]))
            hw->glsl_extensions = gl_check_extension(gl->extensions, raw[1]) ? raw : es3;
        else if (gl && gl_check_extension(gl->extensions, es2[0]))
            hw->glsl_extensions = es2;
    }
    // With the pictures wanted both load: which one is used depends on the video.
    if (textures && !esplus_pictures_wanted()) {
        esplus_put(p->sink.session);
        p->sink.session = NULL;
        return -1;
    }

    void *window = (void *)(intptr_t)wid;
    int w, h;
    window_size(window, &w, &h);
    esplus_set_window(p->sink.session, window, w, h);
    p->latency = plane_latency(hw->log);
    MP_VERBOSE(hw, "Video plane on window %p (%dx%d)\n", window, w, h);

    p->sink.hwctx = (struct mp_hwdec_ctx){
        .driver_name = hw->driver->name,
        .hw_imgfmt = IMGFMT_ESPLUS,
    };
    hwdec_devices_add(hw->devs, &p->sink.hwctx);
    return 0;
}

static void uninit(struct ra_hwdec *hw)
{
    struct priv *p = hw->priv;

    if (!p->sink.session)
        return;
    hwdec_devices_remove(hw->devs, &p->sink.hwctx);
    esplus_put(p->sink.session);
    p->sink.session = NULL;
}

static int overlay_frame(struct ra_hwdec *hw, struct mp_image *hw_image,
                         struct mp_rect *src, struct mp_rect *dst, bool newframe)
{
    struct priv *p = hw->priv;

    if (hw_image && dst)
        esplus_set_roi(p->sink.session, dst->x0, dst->y0,
                       dst->x1 - dst->x0, dst->y1 - dst->y0);
    return 0;
}

extern const struct ra_hwdec_mapper_driver esplus_tex_mapper;

const struct ra_hwdec_driver ra_hwdec_esplus_tex = {
    .name = "esplus-tex",
    .priv_size = sizeof(struct priv),
    .imgfmts = {IMGFMT_ESPLUS, 0},
    .device_type = AV_HWDEVICE_TYPE_NONE,
    .init = init,
    .uninit = uninit,
    .mapper = &esplus_tex_mapper,
};
static double overlay_pts(struct ra_hwdec *hw, double pts)
{
    struct priv *p = hw->priv;

    double t = esplus_rolling_time(p->sink.session);
    if (t == MP_NOPTS_VALUE || fabs(pts - t) > 1) {
        p->tracking = false;
        return pts;
    }
    double drift = pts - t;
    if (!p->tracking || fabs(drift - p->drift) > 0.3)
        p->drift = drift;
    p->drift += (drift - p->drift) * 0.05;
    p->tracking = true;
    return pts - p->drift - p->latency;
}

const struct ra_hwdec_driver ra_hwdec_esplus = {
    .name = "esplus",
    .priv_size = sizeof(struct priv),
    .imgfmts = {IMGFMT_ESPLUS, 0},
    .device_type = AV_HWDEVICE_TYPE_NONE,
    .init = init,
    .uninit = uninit,
    .overlay_frame = overlay_frame,
    .overlay_pts = overlay_pts,
};
