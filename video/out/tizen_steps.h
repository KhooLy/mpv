#pragma once

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "config.h"

struct mp_log;

// --esplus-fix, bits:
#define ESPLUS_FIX_IMPORTS 1 // the TV's buffers stay mapped into the GPU
#define ESPLUS_FIX_STORE   2 // subtitle memory made by a thread that nothing holds up
#define ESPLUS_FIX_WATCH   4 // test: note what every thread waits in during a stall
#define ESPLUS_FIX_UPLOAD  8 // never write a picture over one the GPU still reads
// Without ESPLUS_FIX_UPLOAD: it was no better in 24 seeks, and without a copy it has nothing to do.
#define ESPLUS_FIX_DIRECT 16 // the GPU reads the decoder's memory (MPV_TBM_DR=1): no copy
#define ESPLUS_FIX_PACE   32 // after a jump the decoder slows down at 4 pictures, not at 10
#define ESPLUS_FIX_NICE   64 // test: its threads get what others leave, until the next video
#define ESPLUS_FIX_JUMP_SUBS 128 // after a jump the subtitle threads start at the target
#define ESPLUS_FIX_QUEUE 256 // decoded pictures kept ahead: as many as suit the TV's memory
#define ESPLUS_FIX_ORDER 512 // the subtitle threads also make frames whose lines depend on earlier ones
#define ESPLUS_FIX_AHEAD 1024 // the decoder's thread hands its pictures to the GPU, not the drawing one
#define ESPLUS_FIX_MAKE  2048 // the decoder's thread makes its buffers, not the drawing one
#define ESPLUS_FIX_OVERLAP 4096 // after a jump the sound starts while the last pictures of the lead are decoded
#define ESPLUS_FIX_CALM_SUBS 8192 // after a start the subtitle threads do not hurry once enough is ready
#define ESPLUS_FIX_CALM_READ 16384 // and neither does the reading
#define ESPLUS_FIX_DEFAULT (ESPLUS_FIX_IMPORTS | ESPLUS_FIX_STORE | ESPLUS_FIX_DIRECT | \
                            ESPLUS_FIX_PACE | ESPLUS_FIX_JUMP_SUBS | \
                            ESPLUS_FIX_QUEUE | ESPLUS_FIX_ORDER | ESPLUS_FIX_AHEAD | \
                            ESPLUS_FIX_MAKE | ESPLUS_FIX_CALM_SUBS | ESPLUS_FIX_CALM_READ)

// What the drawing thread does for one picture, step by step. If all of it takes over
// 25 ms, one log line names the step that took longest. Steps outside of begin and
// end, or on another thread, are not counted.
//
// esplus_memory_for(): an amount of memory that suits a TV with 1.7 GB, for this one: less if
// it has less, never more. esplus_memory_low(): under a sixteenth of the TV's is free.
// esplus_memory_spare(): how many bytes more than an eighth of the TV's memory are free,
// negative if fewer. Both read a file of the system: not under a lock.
#if HAVE_TIZEN_ESPLUS
extern _Atomic int esplus_fix;
// Test: ms that a decoder on the CPU rests once it has enough pictures after a jump, and
// then fills up again at twice the speed (200 was the rule). 0: no rest and no hurry.
extern _Atomic int esplus_rest;
// How long the TV's player has been showing pictures since the last jump, seconds; negative
// if it does not, or if this fix is off. Everything that a jump left behind was then done at once, at
// full speed: all cores were taken, and the GPU's driver got none for up to 0.2 s.
void esplus_runs(bool on);
double esplus_runs_for(int fix);
size_t esplus_memory_for(size_t bytes);
bool esplus_memory_low(void);
int64_t esplus_memory_spare(void);
void esplus_steps_begin(struct mp_log *log, const char *what);
void esplus_step(const char *name);
void esplus_steps_end(void);
// Around the hand-over on the decoder's thread, for the test that watches stalls.
void esplus_hand_over_watch(bool on);
#else
static inline double esplus_runs_for(int fix) { return -1; }
static inline size_t esplus_memory_for(size_t bytes) { return bytes; }
static inline int64_t esplus_memory_spare(void) { return INT64_C(1) << 40; }
static inline void esplus_steps_begin(struct mp_log *log, const char *what) {}
static inline void esplus_step(const char *name) {}
static inline void esplus_steps_end(void) {}
#endif
