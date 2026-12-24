#pragma once

#include <stdatomic.h>

#include "config.h"

struct mp_log;

// --esplus-fix, bits:
#define ESPLUS_FIX_IMPORTS 1 // the TV's buffers stay mapped into the GPU
#define ESPLUS_FIX_STORE   2 // subtitle memory made by a thread that nothing holds up
#define ESPLUS_FIX_WATCH   4 // test: note what every thread waits in during a stall
#define ESPLUS_FIX_UPLOAD  8 // pictures mpv decodes go into three textures in turn
#define ESPLUS_FIX_DEFAULT (ESPLUS_FIX_IMPORTS | ESPLUS_FIX_STORE | ESPLUS_FIX_UPLOAD)

// What the drawing thread does for one picture, step by step. If all of it takes over
// 25 ms, one log line names the step that took longest. Steps outside of begin and
// end, or on another thread, are not counted.
#if HAVE_TIZEN_ESPLUS
extern _Atomic int esplus_fix;
void esplus_steps_begin(struct mp_log *log, const char *what);
void esplus_step(const char *name);
void esplus_steps_end(void);
#else
static inline void esplus_steps_begin(struct mp_log *log, const char *what) {}
static inline void esplus_step(const char *name) {}
static inline void esplus_steps_end(void) {}
#endif
