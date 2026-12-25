#pragma once

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>

#include "common.h"

struct ra;
struct ra_tex;
struct mp_log;

// One decoded picture in a CPU-cached Tizen buffer the GPU reads directly
// (MPV_TBM_DR=1, Fluxa). See tbm_dr.c.
struct tbm_dr {
    void *surface;
    unsigned char *data;      // CPU address, stays the same for its lifetime
    size_t size;
    int row_texels;           // texels (4 bytes) per row of the texture
    int rows;
    void *image;              // EGLImage
    GLuint gl_texture;
    struct ra_tex *planes[4]; // wrappers with each plane's sample size
    void *fence;              // GLsync after the last drawing that read it
    atomic_bool handed_over;  // tbm_dr_hand_over() did it for the picture in it now
};

bool tbm_dr_enabled(void);
// A surface of rows x row_texels RGBA8 texels whose stride is exactly
// row_texels * 4 (if the first one pads its rows, a wider one: row_texels
// then holds the real width).
struct tbm_dr *tbm_dr_alloc(void *ta_parent, struct mp_log *log,
                            int row_texels, int rows);
// On the decoder's thread, right before it asks for one more buffer: makes the memory for
// it, as big as the last one. other_size: the last one does not suit.
void tbm_dr_make_ahead(struct mp_log *log, bool other_size);
// Makes the CPU's writes visible to the GPU (after decoding finished).
bool tbm_dr_flush(struct tbm_dr *dr, struct mp_log *log);
// The same as soon as a picture is decoded, on the decoder's thread; data is anywhere in
// it. The caller holds a reference to the picture. No-op for other memory.
void tbm_dr_hand_over(const void *data, struct mp_log *log);
// Puts a GPU fence after the drawing just issued that read this buffer (GL
// thread, once the frame is drawn). Replaces the previous one.
void tbm_dr_fence(struct tbm_dr *dr, struct ra *ra);
// Whether the GPU finished every drawing that read this buffer; with wait,
// blocks up to a second for it.
bool tbm_dr_poll(struct tbm_dr *dr, struct ra *ra, bool wait);
// Imports the surface as a GL texture (GL thread, once).
bool tbm_dr_texture(struct tbm_dr *dr, struct ra *ra, struct mp_log *log);
struct ra_tex *tbm_dr_plane(struct tbm_dr *dr, struct ra *ra, int n, int w, int h);
void tbm_dr_free(struct tbm_dr *dr, struct ra *ra);
// Test mode: GPU readback of n texels at byte offset off against the CPU bytes.
int tbm_dr_check(struct tbm_dr *dr, struct ra *ra, size_t off, int n);
