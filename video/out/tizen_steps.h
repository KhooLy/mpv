#pragma once

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "config.h"

struct mp_log;

// Lines about timing: on the TV the log is all there is to find a hitch with.
#define MSGL_TV (HAVE_TIZEN_ESPLUS ? MSGL_INFO : MSGL_V)

// --esplus-fix, bits:
#define ESPLUS_FIX_IMPORTS 1 // the TV's buffers stay mapped into the GPU
#define ESPLUS_FIX_STORE   2 // subtitle memory made by a thread that nothing holds up
#define ESPLUS_FIX_DIRECT 16 // the GPU reads the decoder's memory (MPV_TBM_DR=1): no copy
#define ESPLUS_FIX_JUMP_SUBS 128 // after a jump the subtitle threads start at the target
#define ESPLUS_FIX_QUEUE 256 // decoded pictures kept ahead: as many as suit the TV's memory
#define ESPLUS_FIX_ORDER 512 // the subtitle threads also make frames whose lines depend on earlier ones
#define ESPLUS_FIX_AHEAD 1024 // the decoder's thread hands its pictures to the GPU, not the drawing one
#define ESPLUS_FIX_MAKE  2048 // the decoder's thread makes its buffers, not the drawing one
#define ESPLUS_FIX_CALM_SUBS 8192 // after a start the subtitle threads do not hurry once enough is ready
#define ESPLUS_FIX_CALM_READ 16384 // and neither does the reading
#define ESPLUS_FIX_FIRST 32768 // after a start the TV's first picture is drawn at once, not when the second is there
#define ESPLUS_FIX_FIRST_SUBS 65536 // the TV's first picture after a start gets the subtitles of the one it shows
#define ESPLUS_FIX_HEAD 262144 // after a jump on the CPU the first picture stands until three more are drawn
#define ESPLUS_FIX_CPU_READ 33554432 // the calm reading also with the video on the CPU, and slower
#define ESPLUS_FIX_EARLY_BUFFERS 134217728 // the decoder's buffers are all made before playback starts
#define ESPLUS_FIX_KEEP_FREED 268435456 // freed memory stays with us while a video plays
#define ESPLUS_FIX_DEFAULT (ESPLUS_FIX_KEEP_FREED | ESPLUS_FIX_EARLY_BUFFERS | ESPLUS_FIX_CPU_READ | ESPLUS_FIX_HEAD | ESPLUS_FIX_FIRST_SUBS | ESPLUS_FIX_IMPORTS | ESPLUS_FIX_STORE | ESPLUS_FIX_DIRECT | \
                            ESPLUS_FIX_JUMP_SUBS | \
                            ESPLUS_FIX_QUEUE | ESPLUS_FIX_ORDER | ESPLUS_FIX_AHEAD | \
                            ESPLUS_FIX_MAKE | ESPLUS_FIX_CALM_SUBS | ESPLUS_FIX_CALM_READ | \
                            ESPLUS_FIX_FIRST)

// Samsung's glibc gives the pages of every free() back at once and takes new ones for the next
// malloc(): 3000 in 2 s for the packets of a 45 Mbit/s file alone, each under the lock of our
// memory map that the GPU's driver needs for every picture. Off gives back all that is free.
void esplus_keep_freed(bool keep);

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
// Whether a picture of the video was drawn since the renderer was made.
extern atomic_bool esplus_drawn;
// How long the TV's player has been showing pictures since the last jump, seconds; negative
// if it does not, or if this fix is off. Everything that a jump left behind was then done at once, at
// full speed: all cores were taken, and the GPU's driver got none for up to 0.2 s.
void esplus_runs(bool on);
double esplus_runs_for(int fix);
// Whether the reading is not to hurry because mpv decodes the video on the CPU.
bool esplus_calm_cpu_read(void);
size_t esplus_memory_for(size_t bytes);
bool esplus_memory_low(void);
int64_t esplus_memory_spare(void);
void esplus_steps_begin(struct mp_log *log, const char *what);
void esplus_step(const char *name);
void esplus_steps_end(void);
#else
static inline double esplus_runs_for(int fix) { return -1; }
static inline bool esplus_calm_cpu_read(void) { return false; }
static inline size_t esplus_memory_for(size_t bytes) { return bytes; }
static inline int64_t esplus_memory_spare(void) { return INT64_C(1) << 40; }
static inline void esplus_steps_begin(struct mp_log *log, const char *what) {}
static inline void esplus_step(const char *name) {}
static inline void esplus_steps_end(void) {}
#endif
