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

#include <dirent.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#include "common/common.h"
#include "common/msg.h"
#include "osdep/threads.h"
#include "osdep/timer.h"
#include "tizen_steps.h"

_Atomic int esplus_fix = ESPLUS_FIX_DEFAULT;
_Atomic int esplus_rest;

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

// For the watching thread: since when, 0: nothing is being drawn.
static atomic_llong watch_since;
static atomic_int watch_tid;
static atomic_llong hand_since;     // the same for esplus_hand_over_watch()
static atomic_int hand_tid;
static _Atomic(const char *) watch_step;

// Test: a fence after the picture, watched from outside. Whether the GPU was busy all
// that time or had nothing to do tells a GPU with too much work from work that does
// not get to it.
static struct {
    void *(*create)(void *, unsigned, const int *);
    unsigned (*destroy)(void *, void *);
    int (*wait)(void *, void *, int, uint64_t);
    void *display;
    _Atomic(void *) fence;      // made by the drawing thread, dropped by the watching one
    atomic_llong since;
} gpu;

static void watch_gpu(void)
{
    if (atomic_load(&gpu.fence))
        return; // still at the one before
    static bool tried;
    if (!tried) {
        tried = true;
        void *egl = dlopen("libEGL.so.1", RTLD_NOW);
        void *(*display)(void) = egl ? dlsym(egl, "eglGetCurrentDisplay") : NULL;
        void *(*get)(const char *) = egl ? dlsym(egl, "eglGetProcAddress") : NULL;
        if (display && get) {
            gpu.display = display();
            gpu.destroy = get("eglDestroySyncKHR");
            gpu.wait = get("eglClientWaitSyncKHR");
            if (gpu.display && gpu.destroy && gpu.wait)
                gpu.create = get("eglCreateSyncKHR");
        }
    }
    void *fence = gpu.create ? gpu.create(gpu.display, 0x30F9, NULL) : NULL;
    if (fence) {
        atomic_store(&gpu.since, mp_time_ns());
        atomic_store(&gpu.fence, fence); // whoever asked for the picture flushes
    }
}

static int64_t thread_cpu(void)
{
    struct timespec t = {0};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return t.tv_sec * INT64_C(1000000000) + t.tv_nsec;
}

static void read_file(const char *path, char *out, size_t size)
{
    out[0] = 0;
    FILE *f = fopen(path, "r");
    if (!f)
        return;
    out[fread(out, 1, size - 1, f)] = 0;
    fclose(f);
}

static void read_task(int tid, const char *name, char *out, size_t size)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/self/task/%d/%s", tid, name);
    read_file(path, out, size);
    out[strcspn(out, "\n")] = 0;
}

// Whether the system had to make room: a different cause than waiting for the map.
enum { STALLS, SCANNED, SWAP_IN, SWAP_OUT, MAJOR, NUM_VM };

static void read_vm(long long v[NUM_VM])
{
    static char buf[16384]; // the watching thread only
    static const char *const names[NUM_VM] =
        {"allocstall", "pgscan_direct", "pswpin", "pswpout", "pgmajfault"};
    memset(v, 0, NUM_VM * sizeof(v[0]));
    read_file("/proc/vmstat", buf, sizeof(buf));
    for (char *at = buf; at && *at; at = strchr(at, '\n'), at = at ? at + 1 : NULL) {
        for (int n = 0; n < NUM_VM; n++) {
            size_t len = strlen(names[n]);
            // "allocstall" has one line per zone.
            if (!strncmp(at, names[n], len) && (at[len] == ' ' || (n == STALLS && at[len] == '_')))
                v[n] += atoll(at + strcspn(at, " \n"));
        }
    }
}

// Where in which file a thread is, and whether that page of the program is in memory at
// all. If not, it waits for the program itself, not for its data.
static void read_place(const char *call, char *out, size_t size)
{
    out[0] = 0;
    const char *last = strrchr(call, ' ');
    unsigned long pc = last ? strtoul(last, NULL, 16) : 0;
    FILE *f = pc ? fopen("/proc/self/maps", "r") : NULL;
    char line[400];
    while (f && fgets(line, sizeof(line), f)) {
        unsigned long from, to, offset;
        int at = 0;
        if (sscanf(line, "%lx-%lx %*s %lx %*s %*s %n", &from, &to, &offset, &at) < 3 ||
            pc < from || pc >= to)
            continue;
        line[strcspn(line, "\n")] = 0;
        const char *name = at ? strrchr(line + at, '/') : NULL;
        unsigned char in = 1;
        long page = sysconf(_SC_PAGESIZE);
        mincore((void *)(pc & ~(unsigned long)(page - 1)), page, &in);
        snprintf(out, size, " in %s+0x%lx%s", name ? name + 1 : "memory", pc - from + offset,
                 in & 1 ? "" : " (that page is not in memory)");
        break;
    }
    if (f)
        fclose(f);
}

// Test: what the GPU and the cores did from before the picture was drawn until it was done,
// in steps of the watching thread (8 ms). Interrupts at the start and then none until the
// end: the GPU was done and it was reported late. None at all and 0% busy: the work did not
// get to it. Busy and none: one long job, or a slow clock.
#define IRQ_LINES 4
struct gpu_now { long long irq[IRQ_LINES], cpu[4]; int busy; };
static struct {
    struct gpu_now last, before; // the step before this one, and the one before the picture
    int64_t of;                  // which picture
    char steps[700];
    size_t len;
    // For the calm line: all pictures and interrupts in 10 s.
    struct gpu_now since;
    int64_t since_at;
    int pictures;
    double sum;
} gpu_log;

static struct gpu_now read_gpu(void)
{
    static char buf[32768]; // the watching thread only
    struct gpu_now now = {.irq = {-1, -1, -1, -1}};
    read_file("/proc/interrupts", buf, sizeof(buf));
    int found = 0;
    for (char *line = buf; line && *line && found < IRQ_LINES;) {
        char *end = strchr(line, '\n');
        if (end)
            *end = 0;
        char *at = strchr(line, ':');
        if (at && (strcasestr(at, "mali") || strcasestr(at, "gpu"))) {
            long long sum = 0;
            for (at++;;) { // one count per core, then names
                char *next;
                long long n = strtoll(at, &next, 10);
                if (next == at || (*next && *next != ' '))
                    break;
                sum += n;
                at = next;
            }
            now.irq[found++] = sum;
        }
        line = end ? end + 1 : NULL;
    }
    char text[256];
    read_file("/proc/stat", text, sizeof(text));
    long long t[8] = {0};
    if (sscanf(text, "cpu %lld %lld %lld %lld %lld %lld %lld %lld", &t[0], &t[1], &t[2], &t[3],
               &t[4], &t[5], &t[6], &t[7]) == 8)
    {
        long hz = MPMAX(sysconf(_SC_CLK_TCK), 1);
        now.cpu[0] = (t[0] + t[1]) * 1000 / hz; // programs
        now.cpu[1] = t[2] * 1000 / hz;          // the kernel for them
        now.cpu[2] = (t[5] + t[6]) * 1000 / hz; // interrupts
        now.cpu[3] = (t[3] + t[4]) * 1000 / hz; // nothing
    }
    char load[32];
    read_file("/sys/class/misc/mali0/device/dvfs_usage", load, sizeof(load));
    now.busy = atoi(load);
    return now;
}

static void add_irqs(char *out, size_t size, const struct gpu_now *a, const struct gpu_now *b)
{
    size_t len = strlen(out);
    for (int n = 0; n < IRQ_LINES && a->irq[n] >= 0 && len < size; n++)
        len += snprintf(out + len, size - len, "%s%lld", n ? "+" : "", b->irq[n] - a->irq[n]);
    if (a->irq[0] < 0 && len < size)
        snprintf(out + len, size - len, "?");
}

// Every step. picture: that the GPU has not done yet, or 0.
static void watch_gpu_step(int64_t picture)
{
    struct gpu_now now = read_gpu();
    if (picture && gpu_log.of != picture) {
        gpu_log.of = picture;
        gpu_log.before = gpu_log.last;
        gpu_log.len = 0;
        gpu_log.steps[0] = 0;
    }
    if (picture && gpu_log.len < sizeof(gpu_log.steps) - 60) {
        char irqs[60] = "";
        add_irqs(irqs, sizeof(irqs), &gpu_log.last, &now);
        gpu_log.len += snprintf(gpu_log.steps + gpu_log.len, sizeof(gpu_log.steps) - gpu_log.len,
                                " %s/%d", irqs, now.busy);
    }
    gpu_log.last = now;
}

static void picture_done(int64_t picture, int64_t took)
{
    int64_t now = mp_time_ns();
    struct gpu_now *last = &gpu_log.last;
    if (took > MP_TIME_MS_TO_NS(50) && gpu_log.of == picture) {
        char irqs[60] = "";
        add_irqs(irqs, sizeof(irqs), &gpu_log.before, last);
        long long c[4];
        for (int n = 0; n < 4; n++)
            c[n] = last->cpu[n] - gpu_log.before.cpu[n];
        fprintf(stderr, "stall: that picture: %s interrupts in all | per step, interrupts/busy "
                "percent:%s | cores, ms: programs %lld, kernel %lld, interrupts %lld, idle %lld\n",
                irqs, gpu_log.steps, c[0], c[1], c[2], c[3]);
    }
    gpu_log.pictures++;
    gpu_log.sum += took / 1e6;
    if (now - gpu_log.since_at < MP_TIME_S_TO_NS(10))
        return;
    if (gpu_log.since_at) {
        char irqs[60] = "";
        add_irqs(irqs, sizeof(irqs), &gpu_log.since, last);
        fprintf(stderr, "stall: GPU 10s: %d pictures, done after %.0f ms on average, "
                "%s interrupts\n", gpu_log.pictures, gpu_log.sum / gpu_log.pictures, irqs);
    }
    gpu_log.since = *last;
    gpu_log.since_at = now;
    gpu_log.pictures = 0;
    gpu_log.sum = 0;
}

// If a thread waits for a lock (futex, 0x80): who has it. The C library keeps the owner's
// number in the lock. Read through the kernel, for the lock can be gone by now.
static void read_owner(int tid, char *out, size_t size)
{
    out[0] = 0;
    char call[192];
    read_task(tid, "syscall", call, sizeof(call));
    unsigned long lock = 0, op = 0;
    if (sscanf(call, "%*s %lx %lx", &lock, &op) != 2 || op != 0x80 || !lock)
        return;
    int word[3] = {0};
    struct iovec to = {word, sizeof(word)}, from = {(void *)lock, sizeof(word)};
    if (syscall(SYS_process_vm_readv, getpid(), &to, 1, &from, 1, 0) != sizeof(word) ||
        word[2] <= 0)
        return;
    char stat[512], theirs[192], place[120] = "";
    read_task(word[2], "stat", stat, sizeof(stat));
    char *name = strchr(stat, '('), *end = strrchr(stat, ')');
    if (!name || !end || !end[1])
        return;
    *end = 0;
    read_task(word[2], "syscall", theirs, sizeof(theirs));
    read_place(theirs, place, sizeof(place));
    snprintf(out, size, " (lock ..%03lx is held by %s %c%s)", lock & 0xfff, name + 1, end[2], place);
}

static void note_threads(int64_t since, const char *step, const long long vm[NUM_VM],
                         int drawing)
{
    char line[1800] = "";
    size_t len = 0;
    DIR *dir = opendir("/proc/self/task");
    for (struct dirent *d; dir && (d = readdir(dir));) {
        int tid = atoi(d->d_name);
        if (!tid)
            continue;
        char stat[512], where[64], call[192] = "", place[120] = "", owner[240];
        read_task(tid, "stat", stat, sizeof(stat));
        read_task(tid, "wchan", where, sizeof(where));
        char *name = strchr(stat, '('), *end = strrchr(stat, ')');
        if (!name || !end || !end[1] || !end[2])
            continue;
        *end = 0;
        char state = end[2];
        // Of the others only the GPU driver's, and those that want a core or wait for a
        // lock or for memory.
        read_owner(tid, owner, sizeof(owner));
        if (tid != drawing && state == 'S' && !owner[0] && !strstr(where, "rwsem") &&
            !strstr(where, "mutex") && strncmp(name + 1, "mali", 4))
            continue;
        if (tid == drawing || state == 'D') {
            read_task(tid, "syscall", call, sizeof(call)); // number, first arguments
            if (state == 'D')
                read_place(call, place, sizeof(place));
            char *cut = call;
            for (int n = 0; n < 3 && cut; n++)
                cut = strchr(cut + 1, ' ');
            if (cut)
                *cut = 0;
        }
        int more = snprintf(line + len, sizeof(line) - len, " %s%s %c %s%s%s%s%s,",
                            tid == drawing ? "DRAWING " : "", name + 1, state, where,
                            call[0] ? " call " : "", call, place, owner);
        if (more < 0 || len + more >= sizeof(line) - 160)
            break;
        len += more;
    }
    if (dir)
        closedir(dir);
    long long now[NUM_VM];
    read_vm(now);
    // Busy percent of the GPU in its last 20 ms or less.
    char load[32];
    read_file("/sys/class/misc/mali0/device/dvfs_usage", load, sizeof(load));
    load[strcspn(load, "\n")] = 0;
    // Not through mpv's log, which can go away while this thread runs.
    fprintf(stderr, "stall: %.0f ms so far in \"%s\" | GPU busy %s%% |%s | in the last second: %lld waits for "
            "free memory, %lld pages looked at for it, %lld from swap, %lld to swap, "
            "%lld read from disk\n", (mp_time_ns() - since) / 1e6, step ? step : "", load, line,
            now[STALLS] - vm[STALLS], now[SCANNED] - vm[SCANNED],
            now[SWAP_IN] - vm[SWAP_IN], now[SWAP_OUT] - vm[SWAP_OUT],
            now[MAJOR] - vm[MAJOR]);
}

static MP_THREAD_VOID watch_thread(void *arg)
{
    mp_thread_set_name("stall-watch");
    long long vm[NUM_VM] = {0};
    int64_t vm_at = 0, told = 0, told_at = 0, gpu_told_at = 0, hand_told_at = 0;
    for (;;) {
        if (!(atomic_load(&esplus_fix) & ESPLUS_FIX_WATCH)) {
            mp_sleep_ns(MP_TIME_MS_TO_NS(500));
            vm_at = 0;
            continue;
        }
        mp_sleep_ns(MP_TIME_MS_TO_NS(8));
        int64_t since = atomic_load(&watch_since), now = mp_time_ns();
        int64_t hand = atomic_load(&hand_since);
        if (hand && now - hand > SLOW_NS && now - hand_told_at > MP_TIME_MS_TO_NS(40)) {
            hand_told_at = now;
            note_threads(hand, "handing a picture over ahead (DRAWING is the decoder here)", vm,
                         atomic_load(&hand_tid));
        }
        void *fence = atomic_load(&gpu.fence);
        if (fence) {
            int64_t drawn = atomic_load(&gpu.since);
            bool done = gpu.wait(gpu.display, fence, 0, 0) != 0x30F5; // timeout
            watch_gpu_step(drawn);
            if (!done && now - drawn > MP_TIME_MS_TO_NS(40) &&
                now - gpu_told_at > MP_TIME_MS_TO_NS(40))
            {
                gpu_told_at = now;
                note_threads(drawn, "the GPU after the picture", vm,
                             atomic_load(&watch_tid));
            }
            if (done || now - drawn > MP_TIME_S_TO_NS(2)) {
                if (now - drawn > MP_TIME_MS_TO_NS(50))
                    fprintf(stderr, "stall: the GPU was done %.0f ms after the picture was drawn%s\n",
                            (now - drawn) / 1e6, done ? "" : ", or not at all");
                picture_done(drawn, now - drawn);
                gpu.destroy(gpu.display, fence);
                atomic_store(&gpu.fence, NULL);
            }
        } else {
            watch_gpu_step(0);
        }
        if (!since || now - since < SLOW_NS) {
            if (!vm_at || now - vm_at > MP_TIME_S_TO_NS(1)) {
                read_vm(vm);
                vm_at = now;
            }
            continue;
        }
        if (since == told && now - told_at < MP_TIME_MS_TO_NS(40))
            continue;
        told = since;
        told_at = now;
        note_threads(since, atomic_load(&watch_step), vm, atomic_load(&watch_tid));
    }
    MP_THREAD_RETURN();
}

void esplus_hand_over_watch(bool on)
{
    if (!(atomic_load(&esplus_fix) & ESPLUS_FIX_WATCH))
        on = false;
    else
        atomic_store(&hand_tid, (int)syscall(SYS_gettid));
    atomic_store(&hand_since, on ? mp_time_ns() : 0);
}

void esplus_steps_begin(struct mp_log *log, const char *what)
{
    cur.log = log;
    cur.what = what;
    cur.thread = pthread_self();
    cur.on = true;
    cur.num = 0;
    getrusage(RUSAGE_THREAD, &cur.before);
    if (atomic_load(&esplus_fix) & ESPLUS_FIX_WATCH) {
        static bool made;
        mp_thread thread;
        if (!made && !mp_thread_create(&thread, watch_thread, NULL))
            mp_thread_detach(thread);
        made = true;
        atomic_store(&watch_tid, (int)syscall(SYS_gettid));
        atomic_store(&watch_step, "");
        atomic_store(&watch_since, mp_time_ns());
    }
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
    atomic_store(&watch_step, name);
}

void esplus_steps_end(void)
{
    if (!cur.on || !pthread_equal(cur.thread, pthread_self()))
        return;
    cur.on = false;
    atomic_store(&watch_since, 0);
    if (atomic_load(&esplus_fix) & ESPLUS_FIX_WATCH)
        watch_gpu();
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
