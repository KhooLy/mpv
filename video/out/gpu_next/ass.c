#include <stdatomic.h>

#include <ass/ass_gpu.h>

#include "ass.h"
#include "common/common.h"
#include "common/msg.h"
#include "osdep/threads.h"
#include "osdep/timer.h"
#include "sub/osd.h"

#define BUSY_NS 8e6
#define BUSY_FRAMES 12
#define FIRST_BREAK MP_TIME_S_TO_NS(5)
#define LONGEST_BREAK MP_TIME_S_TO_NS(60)

enum { IDLE, COMPILING, READY, UNSUPPORTED };

struct mppl_ass {
    struct mp_log *log;
    pl_gpu gpu;
    ASS_GPU *painter;
    ASS_GPUPlace *places;
    mp_thread thread;
    bool has_thread;
    atomic_int state;

    double cost, behind;
    int frames;
    int64_t resume_at, pause;
};

struct mppl_ass *mppl_ass_create(struct mp_log *log, pl_gpu gpu)
{
    struct mppl_ass *a = talloc_zero(NULL, struct mppl_ass);
    a->log = log;
    a->gpu = gpu;
    a->pause = FIRST_BREAK;
    return a;
}

void mppl_ass_destroy(struct mppl_ass *a)
{
    if (a->has_thread)
        mp_thread_join(a->thread);
    ass_gpu_destroy(a->painter);
    talloc_free(a);
}

static void compile(struct mppl_ass *a)
{
    int64_t start = mp_time_ns();
    a->painter = ass_gpu_create(a->gpu);
    MP_VERBOSE(a, "subtitles on the GPU: %s after %.0f ms\n",
               a->painter ? "ready" : "not supported", (mp_time_ns() - start) / 1e6);
    atomic_store(&a->state, a->painter ? READY : UNSUPPORTED);
}

static MP_THREAD_VOID compile_thread(void *arg)
{
    mp_thread_set_name("sub/gpu");
    compile(arg);
    MP_THREAD_RETURN();
}

static void take_break(struct mppl_ass *a, const char *why)
{
    MP_VERBOSE(a, "%s, drawing subtitles on the CPU for %.0f s\n", why, a->pause / 1e9);
    a->resume_at = mp_time_ns() + a->pause;
    a->pause = MPMIN(a->pause * 2, LONGEST_BREAK);
    a->frames = 0;
    a->cost = a->behind = 0;
}

bool mppl_ass_wanted(struct mppl_ass *a, enum mppl_ass_mode mode)
{
    if (mode == MPPL_ASS_OFF)
        return false;
    int state = atomic_load(&a->state);
    if (state == IDLE) {
        atomic_store(&a->state, COMPILING);
        a->has_thread = a->gpu->limits.thread_safe &&
                        !mp_thread_create(&a->thread, compile_thread, a);
        if (!a->has_thread)
            compile(a);
        state = atomic_load(&a->state);
    }
    if (state != READY || mp_time_ns() < a->resume_at)
        return false;
    if (mode == MPPL_ASS_AUTO && a->frames >= BUSY_FRAMES && (a->cost > BUSY_NS || a->behind > 0.5)) {
        take_break(a, "GPU is busy");
        return false;
    }
    return true;
}

bool mppl_ass_draw(struct mppl_ass *a, struct sub_bitmaps *subs, pl_tex *atlas)
{
    double took = ass_gpu_elapsed(a->painter);
    a->cost += (took - a->cost) / 16;
    a->behind += (ass_gpu_behind(a->painter) - a->behind) / 16;
    if (++a->frames > 2000)
        a->pause = FIRST_BREAK;
    if (a->frames % 100 == 0)
        MP_VERBOSE(a, "subtitles on the GPU: %.2f ms per frame, %.0f%% late\n",
                   a->cost / 1e6, a->behind * 100);

    MP_TARRAY_GROW(a, a->places, subs->num_parts);
    if (!ass_gpu_draw(a->painter, subs->scene, atlas, a->places)) {
        take_break(a, "GPU could not draw the frame");
        return false;
    }
    for (int n = 0; n < subs->num_parts; n++) {
        struct sub_bitmap *b = &subs->parts[n];
        b->src_x = a->places[n].x;
        b->src_y = a->places[n].y;
        b->w = a->places[n].w;
        b->h = a->places[n].h;
    }
    return true;
}
