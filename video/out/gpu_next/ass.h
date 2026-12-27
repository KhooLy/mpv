#pragma once

#include <stdbool.h>

#include <libplacebo/gpu.h>

struct mp_log;
struct mppl_ass;
struct sub_bitmaps;

enum mppl_ass_mode {
    MPPL_ASS_OFF,
    MPPL_ASS_ON,
    MPPL_ASS_AUTO,
};

struct mppl_ass *mppl_ass_create(struct mp_log *log, pl_gpu gpu);
void mppl_ass_destroy(struct mppl_ass *a);
bool mppl_ass_wanted(struct mppl_ass *a, enum mppl_ass_mode mode);
bool mppl_ass_draw(struct mppl_ass *a, struct sub_bitmaps *subs, pl_tex *atlas);
