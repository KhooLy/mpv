#ifndef MPLAYER_GL_OSD_H
#define MPLAYER_GL_OSD_H

#include <stdbool.h>
#include <inttypes.h>

#include "utils.h"
#include "shader_cache.h"
#include "sub/osd.h"

extern bool mpgl_osd_direct;
extern int mpgl_osd_test; // 1: time the steps, 2: pieces without area, 3: one piece, 4: no upload
extern double mpgl_osd_test_pieces, mpgl_osd_test_pixels;

struct mpgl_osd *mpgl_osd_init(struct ra *ra, struct mp_log *log,
                               struct osd_state *osd);
void mpgl_osd_destroy(struct mpgl_osd *ctx);

void mpgl_osd_generate(struct mpgl_osd *ctx, struct mp_osd_res res, double pts,
                       int stereo_mode, int draw_flags);
void mpgl_osd_resize(struct mpgl_osd *ctx, struct mp_osd_res res, int stereo_mode);
bool mpgl_osd_draw_prepare(struct mpgl_osd *ctx, int index,
                           struct gl_shader_cache *sc);
// Changes when mpgl_osd_generate() left something else to draw than before.
uint64_t mpgl_osd_state(struct mpgl_osd *ctx);
// The parts of a target of this size that will be drawn on, in its upper and
// lower half; an unused one is empty. False if there is nothing to draw.
bool mpgl_osd_area(struct mpgl_osd *ctx, int w, int h, struct mp_rect area[2]);
void mpgl_osd_draw_finish(struct mpgl_osd *ctx, int index,
                          struct gl_shader_cache *sc, const struct ra_fbo *fbo);

#endif
