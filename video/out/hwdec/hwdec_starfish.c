#include <stdlib.h>

#include "video/out/gpu/hwdec.h"
#include "video/out/webos_starfish.h"
#include "video/hwdec.h"

struct priv {
    struct starfish_sink sink;
};

static int init(struct ra_hwdec *hw)
{
    struct priv *p = hw->priv;

    p->sink.session = starfish_get(hw->log);
    if (!p->sink.session)
        return -1;

    const char *window = getenv("FLUXA_WEBOS_WINDOW_ID");
    starfish_set_window_id(p->sink.session, window && *window ? window : NULL);

    p->sink.hwctx = (struct mp_hwdec_ctx){
        .driver_name = hw->driver->name,
        .hw_imgfmt = IMGFMT_STARFISH,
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
    starfish_put(p->sink.session);
    p->sink.session = NULL;
}

static int overlay_frame(struct ra_hwdec *hw, struct mp_image *hw_image,
                         struct mp_rect *src, struct mp_rect *dst, bool newframe)
{
    struct priv *p = hw->priv;

    if (hw_image && src && dst) {
        int from[4] = {src->x0, src->y0, mp_rect_w(*src), mp_rect_h(*src)};
        int to[4] = {dst->x0, dst->y0, mp_rect_w(*dst), mp_rect_h(*dst)};
        starfish_set_placement(p->sink.session, from, to);
    }
    return 0;
}

const struct ra_hwdec_driver ra_hwdec_starfish = {
    .name = "starfish",
    .priv_size = sizeof(struct priv),
    .imgfmts = {IMGFMT_STARFISH, 0},
    .device_type = AV_HWDEVICE_TYPE_NONE,
    .init = init,
    .uninit = uninit,
    .overlay_frame = overlay_frame,
};
