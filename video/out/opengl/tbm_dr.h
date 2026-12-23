#pragma once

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
};

bool tbm_dr_enabled(void);
// A surface of rows x row_texels RGBA8 texels whose stride is exactly
// row_texels * 4 (if the first one pads its rows, a wider one: row_texels
// then holds the real width).
struct tbm_dr *tbm_dr_alloc(void *ta_parent, struct mp_log *log,
                            int row_texels, int rows);
// Makes the CPU's writes visible to the GPU (after decoding finished).
bool tbm_dr_flush(struct tbm_dr *dr, struct mp_log *log);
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

// A single channel texture the CPU writes and the GPU reads in place.
struct tbm_alpha {
    void *surface, *plane;    // the memory, and the same as R8
    void *image;              // EGLImage
    unsigned char *data;      // CPU address
    int w, h, stride;
    GLuint gl_texture;
    struct ra_tex *tex;
    void *fence;              // GLsync after the last drawing that read it
};
struct tbm_alpha *tbm_alpha_create(struct ra *ra, struct mp_log *log, int w, int h);
// After writing, before the GPU reads. False if the memory is gone.
bool tbm_alpha_flush(struct tbm_alpha *a);
// After the drawing just issued that read it.
void tbm_alpha_fence(struct tbm_alpha *a, struct ra *ra);
// Whether the GPU is done reading; with wait, wait for it.
bool tbm_alpha_done(struct tbm_alpha *a, struct ra *ra, bool wait);
void tbm_alpha_free(struct tbm_alpha *a, struct ra *ra);
