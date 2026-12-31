#pragma once

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "config.h"

struct mp_log;

// Lines about timing: on the TV the log is all there is to find a hitch with.
#define MSGL_TV (HAVE_TIZEN_ESPLUS ? MSGL_INFO : MSGL_V)

// Samsung's glibc gives the pages of every free() back at once and takes new ones for the next
// malloc(): 3000 in 2 s for the packets of a 45 Mbit/s file alone, each under the lock of our
// memory map that the GPU's driver needs for every picture. Off gives back all that is free.
void esplus_keep_freed(bool keep);

// esplus_memory_for(): an amount of memory that suits a TV with 1.7 GB, for this one: less if
// it has less, never more. esplus_memory_low(): under a sixteenth of the TV's is free.
// esplus_memory_spare(): how many bytes more than an eighth of the TV's memory are free,
// negative if fewer. Both read a file of the system: not under a lock.
#if HAVE_TIZEN_ESPLUS
// Whether a picture of the video was drawn since the renderer was made.
extern atomic_bool esplus_drawn;
// How long the TV's player has been showing pictures since the last jump, seconds; negative
// if it does not. Everything that a jump left behind was then done at once, at
// full speed: all cores were taken, and the GPU's driver got none for up to 0.2 s.
void esplus_runs(bool on);
double esplus_runs_for(void);
// Whether the reading is not to hurry because mpv decodes the video on the CPU.
bool esplus_calm_cpu_read(void);
size_t esplus_memory_for(size_t bytes);
bool esplus_memory_low(void);
int64_t esplus_memory_spare(void);
#else
static inline double esplus_runs_for(void) { return -1; }
static inline bool esplus_calm_cpu_read(void) { return false; }
static inline size_t esplus_memory_for(size_t bytes) { return bytes; }
static inline int64_t esplus_memory_spare(void) { return INT64_C(1) << 40; }
#endif
