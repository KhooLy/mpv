/*
 * Which step holds up the drawing thread (Fluxa, Tizen TV).
 *
 * Nearly every call into the GPU driver needs this process's memory map: taking a
 * picture of the TV in maps 22 MB, each submitted job and each new page of any thread
 * only reads the map. A thread that is pushed off its core while it holds the map
 * holds up all the others.
 *
 * This file is part of mpv. LGPL 2.1 or later.
 */

#include <malloc.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>

#include "common/common.h"
#include "common/msg.h"
#include "osdep/threads.h"
#include "osdep/timer.h"
#include "tizen_esplus.h"
#include "tizen_steps.h"

_Atomic int esplus_fix = ESPLUS_FIX_DEFAULT;
atomic_bool esplus_drawn;

static _Atomic int64_t runs_since;

void esplus_runs(bool on)
{
    atomic_store(&runs_since, on ? mp_time_ns() : 0);
}

double esplus_runs_for(int fix)
{
    int64_t since = atomic_load(&runs_since);
    return (atomic_load(&esplus_fix) & fix) && since ? (mp_time_ns() - since) / 1e9 : -1;
}

bool esplus_calm_cpu_read(void)
{
    return (atomic_load(&esplus_fix) & ESPLUS_FIX_CPU_READ) && esplus_sound_only();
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

#define SLOW_NS MP_TIME_MS_TO_NS(25)
#define MAX_STEPS 24

static struct {
    struct mp_log *log;
    const char *what;
    pthread_t thread;
    bool on;
    int num;
    struct { const char *name; int64_t wall, cpu; } step[MAX_STEPS];
    struct rusage before;
} cur;

static int64_t thread_cpu(void)
{
    struct timespec t = {0};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return t.tv_sec * INT64_C(1000000000) + t.tv_nsec;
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

void esplus_steps_begin(struct mp_log *log, const char *what)
{
    cur.log = log;
    cur.what = what;
    cur.thread = pthread_self();
    cur.on = true;
    cur.num = 0;
    getrusage(RUSAGE_THREAD, &cur.before);
    esplus_step("getting ready");
}

void esplus_step(const char *name)
{
    if (!cur.on || !pthread_equal(cur.thread, pthread_self()))
        return;
    // Too many: the rest counts as part of the last one.
    if (cur.num < MAX_STEPS) {
        cur.step[cur.num].name = name;
        cur.step[cur.num].wall = mp_time_ns();
        cur.step[cur.num++].cpu = thread_cpu();
    }
}

void esplus_steps_end(void)
{
    if (!cur.on || !pthread_equal(cur.thread, pthread_self()))
        return;
    cur.on = false;
    int64_t end = mp_time_ns(), cpu = thread_cpu();
    if (!cur.num || end - cur.step[0].wall < SLOW_NS)
        return;
    int worst = 0;
    int64_t most = -1;
    char all[600] = "";
    for (int n = 0; n < cur.num; n++) {
        bool last = n + 1 == cur.num;
        int64_t took = (last ? end : cur.step[n + 1].wall) - cur.step[n].wall;
        if (took > most) {
            most = took;
            worst = n;
        }
        size_t len = strlen(all);
        if (took >= MP_TIME_MS_TO_NS(1))
            snprintf(all + len, sizeof(all) - len, " %s %.0f,", cur.step[n].name, took / 1e6);
    }
    int64_t on_core = (worst + 1 == cur.num ? cpu : cur.step[worst + 1].cpu) - cur.step[worst].cpu;
    struct rusage after = {0};
    getrusage(RUSAGE_THREAD, &after);
    mp_info(cur.log, "blocked: %s took %.0f ms | longest: %s %.1f ms, %.1f of it on a core | "
            "waited %ld times, pushed off %ld times, page faults %ld minor %ld major | all:%s fix %d\n",
            cur.what, (end - cur.step[0].wall) / 1e6, cur.step[worst].name, most / 1e6,
            on_core / 1e6, after.ru_nvcsw - cur.before.ru_nvcsw,
            after.ru_nivcsw - cur.before.ru_nivcsw, after.ru_minflt - cur.before.ru_minflt,
            after.ru_majflt - cur.before.ru_majflt, all, atomic_load(&esplus_fix));
}
