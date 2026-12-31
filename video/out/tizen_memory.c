/*
 * Memory and pacing on the Tizen TV (Fluxa).
 *
 * This file is part of mpv. LGPL 2.1 or later.
 */

#include <malloc.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "common/common.h"
#include "osdep/threads.h"
#include "osdep/timer.h"
#include "tizen_esplus.h"
#include "tizen_memory.h"

atomic_bool esplus_drawn;

static _Atomic int64_t runs_since;

void esplus_runs(bool on)
{
    atomic_store(&runs_since, on ? mp_time_ns() : 0);
}

double esplus_runs_for(void)
{
    int64_t since = atomic_load(&runs_since);
    return since ? (mp_time_ns() - since) / 1e9 : -1;
}

bool esplus_calm_cpu_read(void)
{
    return esplus_sound_only();
}

static int memory_mb(void)
{
    static _Atomic int mb;
    if (!atomic_load(&mb)) {
        long pages = sysconf(_SC_PHYS_PAGES), size = sysconf(_SC_PAGESIZE);
        atomic_store(&mb, pages > 0 && size > 0 ? MPMAX(pages / ((1 << 20) / size), 1) : 1700);
    }
    return atomic_load(&mb);
}

size_t esplus_memory_for(size_t bytes)
{
    return bytes / 1700 * MPCLAMP(memory_mb(), 400, 1700);
}

// In kB, -1 if the system does not say.
static int memory_free(void)
{
    char buf[512], *at;
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f)
        return -1;
    buf[fread(buf, 1, sizeof(buf) - 1, f)] = 0;
    fclose(f);
    at = strstr(buf, "MemAvailable:"); // not in kernels before 3.14
    return at ? atoi(at + 13) : -1;
}

bool esplus_memory_low(void)
{
    int kb = memory_free();
    return kb >= 0 && kb / 1024 < memory_mb() / 16;
}

int64_t esplus_memory_spare(void)
{
    int kb = memory_free();
    return kb < 0 ? INT64_C(1) << 40 : (kb - memory_mb() * INT64_C(1024) / 8) * 1024;
}

void esplus_keep_freed(bool keep)
{
    static atomic_bool now;
    if (atomic_exchange(&now, keep) == keep)
        return;
    mallopt(-9, keep); // Samsung's own number, no other libc has it
    // Blocks above this are mapped and unmapped each time: packets of 500 to 900 kB.
    mallopt(M_MMAP_THRESHOLD, 512 << 10);
    if (!keep)
        malloc_trim(0);
}
