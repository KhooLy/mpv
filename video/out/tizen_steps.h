#pragma once

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>

#include "config.h"

struct mp_log;

// --esplus-fix, bits:
#define ESPLUS_FIX_IMPORTS 1 // the TV's buffers stay mapped into the GPU
#define ESPLUS_FIX_STORE   2 // subtitle memory made by a thread that nothing holds up
#define ESPLUS_FIX_WATCH   4 // test: note what every thread waits in during a stall
#define ESPLUS_FIX_UPLOAD  8 // never write a picture over one the GPU still reads
// Without ESPLUS_FIX_UPLOAD: with it 6 of 12 seeks in Hi10P had a picture that stood, without 1.
#define ESPLUS_FIX_DEFAULT (ESPLUS_FIX_IMPORTS | ESPLUS_FIX_STORE)

// What the drawing thread does for one picture, step by step. If all of it takes over
// 25 ms, one log line names the step that took longest. Steps outside of begin and
// end, or on another thread, are not counted.
//
// esplus_memory_for(): an amount of memory that suits a TV with 1.7 GB, for this one: less if
// it has less, never more. esplus_memory_low(): under a sixteenth of the TV's is free.
#if HAVE_TIZEN_ESPLUS
extern _Atomic int esplus_fix;
size_t esplus_memory_for(size_t bytes);
bool esplus_memory_low(void);
void esplus_steps_begin(struct mp_log *log, const char *what);
void esplus_step(const char *name);
void esplus_steps_end(void);
#else
static inline size_t esplus_memory_for(size_t bytes) { return bytes; }
static inline void esplus_steps_begin(struct mp_log *log, const char *what) {}
static inline void esplus_step(const char *name) {}
static inline void esplus_steps_end(void) {}
#endif
