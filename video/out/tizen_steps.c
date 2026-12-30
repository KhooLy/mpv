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
#include <fcntl.h>
#include <signal.h>
#include <ucontext.h>
#include <errno.h>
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
#include "tizen_esplus.h"
#include "tizen_steps.h"

_Atomic int esplus_fix = ESPLUS_FIX_DEFAULT;
_Atomic int esplus_rest;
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

_Atomic bool esplus_core_free;

bool esplus_leave_core(int tid, bool on)
{
    int cores = sysconf(_SC_NPROCESSORS_CONF);
    if (cores < 4 || cores > 32)
        return true; // none to spare
    unsigned long mask = (1ul << (cores - 1) << 1) - 1;
    if (on)
        mask &= ~1ul;
    return syscall(__NR_sched_setaffinity, tid, sizeof(mask), &mask) >= 0;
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

// Which of our threads had the cores while a picture waited, in ms.
static struct { int tid; char name[16]; long long ns; } who[128];
static int num_who;

static void who_ran(bool begin)
{
    char out[400] = "";
    size_t len = 0;
    long long all = 0;
    DIR *dir = opendir("/proc/self/task");
    if (begin)
        num_who = 0;
    for (struct dirent *d; dir && (d = readdir(dir));) {
        int tid = atoi(d->d_name);
        char path[64], text[400];
        if (!tid)
            continue;
        snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);
        read_file(path, text, sizeof(text));
        char *at = strrchr(text, ')');
        long long user = 0, kernel = 0;
        if (at)
            sscanf(at + 1, " %*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %lld %lld", &user, &kernel);
        long long ns = (user + kernel) * 1000000000LL / MPMAX(sysconf(_SC_CLK_TCK), 1);
        if (begin) {
            if (num_who == MP_ARRAY_SIZE(who))
                break;
            who[num_who].tid = tid;
            who[num_who++].ns = ns;
            continue;
        }
        for (int n = 0; n < num_who; n++) {
            if (who[n].tid == tid)
                all += ns - who[n].ns;
            if (who[n].tid != tid || ns - who[n].ns < 4000000 || len > sizeof(out) - 40)
                continue;
            char name[32];
            snprintf(path, sizeof(path), "/proc/self/task/%d/comm", tid);
            read_file(path, name, sizeof(name));
            name[strcspn(name, "\n")] = 0;
            len += snprintf(out + len, sizeof(out) - len, " %.15s %lld,", name,
                            (ns - who[n].ns) / 1000000);
        }
    }
    if (dir)
        closedir(dir);
    if (!begin)
        fprintf(stderr, "stall: who ran, ms:%s all of ours %lld\n", out, all / 1000000);
}

static _Atomic int who_at;

// Every 10 s: the programs on the TV that use a core most, in percent of one.
static void who_else(void)
{
    static struct { int pid; long long ticks; } was[400];
    static int num;
    static int64_t at;
    int64_t now = mp_time_ns();
    if (at && now - at < MP_TIME_S_TO_NS(10))
        return;
    double hz = MPMAX(sysconf(_SC_CLK_TCK), 1), sec = (now - at) / 1e9;
    struct { int pid; long long ticks; } is[400];
    struct { char name[20]; double part; } top[8] = {0};
    int all = 0, seen = 0;
    DIR *dir = opendir("/proc");
    for (struct dirent *d; dir && (d = readdir(dir)) && all < 400;) {
        int pid = atoi(d->d_name);
        char path[64], text[400];
        if (!pid)
            continue;
        seen++;
        snprintf(path, sizeof(path), "/proc/%d/stat", pid);
        atomic_store(&who_at, pid);
        read_file(path, text, sizeof(text));
        char *from = strchr(text, '('), *to = strrchr(text, ')');
        long long user = 0, kernel = 0;
        if (!from || !to || sscanf(to + 1, " %*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %lld %lld",
                                   &user, &kernel) != 2)
            continue;
        is[all].pid = pid;
        is[all++].ticks = user + kernel;
        for (int n = 0; at && n < num; n++) {
            if (was[n].pid != pid)
                continue;
            double part = (user + kernel - was[n].ticks) / hz / sec * 100;
            int k = MP_ARRAY_SIZE(top);
            while (k > 0 && part > top[k - 1].part) {
                k--;
                if (k + 1 < MP_ARRAY_SIZE(top))
                    top[k + 1] = top[k];
            }
            if (k < MP_ARRAY_SIZE(top)) {
                top[k].part = part;
                snprintf(top[k].name, sizeof(top[k].name), "%.*s", (int)(to - from - 1), from + 1);
            }
        }
    }
    if (dir)
        closedir(dir);
    char out[400] = "";
    size_t len = 0;
    for (int n = 0; n < MP_ARRAY_SIZE(top) && top[n].part >= 1 && len < sizeof(out) - 40; n++)
        len += snprintf(out + len, sizeof(out) - len, " %s %.0f%%,", top[n].name, top[n].part);
    if (at)
        fprintf(stderr, "stall: programs 10s, %d of %d readable:%s\n", all, seen, out);
    memcpy(was, is, sizeof(is[0]) * all);
    num = all;
    at = now;
}

// Every step. picture: that the GPU has not done yet, or 0.
static MP_THREAD_VOID who_thread(void *arg)
{
    mp_thread_set_name("stall-who");
    for (;;) {
        if (atomic_load(&esplus_fix) & ESPLUS_FIX_WATCH)
            who_else();
        mp_sleep_ns(MP_TIME_S_TO_NS(1));
    }
    MP_THREAD_RETURN();
}

// Every 10 s: where the threads that decode on the processor were, looked at every 2 ms of
// their own processor time. Offsets in this library / 32, and how often. For tests.
enum { PLACES = 1 << 16 };
static _Atomic uint32_t place_count[PLACES * 8]; // 32 bytes each: the first 16 MB
static _Atomic int places_outside;
static uintptr_t outside[4096], asked_by[4096]; // and where that returns to
static uintptr_t library_at;

static void on_place(int sig, siginfo_t *info, void *context)
{
    uintptr_t at = ((ucontext_t *)context)->uc_mcontext.arm_pc - library_at;
    if (at / 32 < PLACES * 8)
        atomic_fetch_add_explicit(&place_count[at / 32], 1, memory_order_relaxed);
    else
    {
        int i = atomic_fetch_add_explicit(&places_outside, 1, memory_order_relaxed) % 4096;
        outside[i] = at + library_at;
        asked_by[i] = ((ucontext_t *)context)->uc_mcontext.arm_lr - library_at;
    }
}

static void sample_decoder(void)
{
    enum { THREADS = 6 };
    static int tid[THREADS];
    static timer_t timer[THREADS];
    int now[THREADS], n = 0;
    if (!library_at) {
        Dl_info about;
        struct sigaction act = {.sa_sigaction = on_place, .sa_flags = SA_RESTART | SA_SIGINFO};
        if (!dladdr((void *)on_place, &about) || sigaction(SIGPROF, &act, NULL))
            return;
        library_at = (uintptr_t)about.dli_fbase;
    }
    DIR *all = opendir("/proc/self/task");
    for (struct dirent *e; all && (e = readdir(all));) {
        char path[64], name[32];
        int id = atoi(e->d_name);
        if (id <= 0 || n == THREADS)
            continue;
        snprintf(path, sizeof(path), "/proc/self/task/%d/comm", id);
        read_file(path, name, sizeof(name));
        // With the video on the TV's decoder: the threads that draw the subtitles.
        if (!strncmp(name, esplus_sound_only() ? "av:" : "sub/ass", esplus_sound_only() ? 3 : 7))
            now[n++] = id;
    }
    if (all)
        closedir(all);
    for (int i = 0; i < THREADS; i++) {
        if (i < n && tid[i] == now[i])
            continue;
        if (tid[i])
            timer_delete(timer[i]);
        tid[i] = 0;
        if (i >= n)
            continue;
        struct sigevent ev = {.sigev_notify = SIGEV_THREAD_ID, .sigev_signo = SIGPROF};
        ev._sigev_un._tid = now[i];
        struct itimerspec every = {{0, 2000000}, {0, 2000000}};
        // The processor time of another thread, as pthread_getcpuclockid() names it.
        if (!timer_create((clockid_t)((~(unsigned)now[i] << 3) | 6), &ev, &timer[i])) {
            timer_settime(timer[i], 0, &every, NULL);
            tid[i] = now[i];
        }
    }
    char line[1500];
    int used = 0, all_of_them = 0;
    for (int k = 0; k < PLACES * 8; k++) {
        uint32_t v = atomic_exchange_explicit(&place_count[k], 0, memory_order_relaxed);
        all_of_them += v;
        if (v < 2)
            continue;
        used += snprintf(line + used, sizeof(line) - used, " %x:%u", k, v);
        if (used > (int)sizeof(line) - 40) {
            fprintf(stderr, "stall: places%s\n", line);
            used = 0;
        }
    }
    if (used)
        fprintf(stderr, "stall: places%s\n", line);
    int out = atomic_exchange(&places_outside, 0), kinds = 0;
    static struct { const char *name; int n; } seen[64];
    char copied[1200];
    int copies = 0;
    for (int i = 0; i < MPMIN(out, 4096); i++) {
        Dl_info about = {0};
        dladdr((void *)outside[i], &about);
        const char *name = about.dli_sname ? about.dli_sname : about.dli_fname ? about.dli_fname : "?";
        int k = 0;
        while (k < kinds && strcmp(seen[k].name, name))
            k++;
        if (k == 64)
            continue;
        if (k == kinds) {
            seen[kinds].name = name;
            seen[kinds++].n = 0;
        }
        seen[k].n++;
        if (!strncmp(name, "mem", 3) && asked_by[i] / 32 < PLACES * 8)
            copies += snprintf(copied + copies, sizeof(copied) - copies, " %x", (unsigned)(asked_by[i] / 32));
        if (copies > (int)sizeof(copied) - 20) {
            fprintf(stderr, "stall: copies%s\n", copied);
            copies = 0;
        }
    }
    if (copies)
        fprintf(stderr, "stall: copies%s\n", copied);
    used = 0;
    for (int k = 0; k < kinds && used < 1300; k++) {
        if (seen[k].n > 7)
            used += snprintf(line + used, sizeof(line) - used, " %.60s:%d", seen[k].name, seen[k].n);
    }
    line[used] = 0;
    fprintf(stderr, "stall: places in all %d, outside %d%s\n", all_of_them, out, line);
}

// Every 10 s: all cores, by kind, against this app. In percent of one core.
static void whole_tv(void)
{
    static long long was[10];
    static int64_t at;
    static int stuck;
    int64_t now = mp_time_ns();
    if (at && now - at < MP_TIME_S_TO_NS(10))
        return;
    char text[400];
    long long is[10] = {0};
    read_file("/proc/stat", text, sizeof(text));
    sscanf(text, "cpu %lld %lld %lld %lld %lld %lld %lld %lld", &is[0], &is[1], &is[2], &is[3],
           &is[4], &is[5], &is[6], &is[7]);
    read_file("/proc/self/stat", text, sizeof(text));
    char *to = strrchr(text, ')');
    if (to)
        sscanf(to + 1, " %*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %lld %lld", &is[8], &is[9]);
    double k = 100 * 1e9 / MPMAX(sysconf(_SC_CLK_TCK), 1) / MPMAX(now - at, 1);
#define PART(n) ((is[n] - was[n]) * k)
    if (at)
        fprintf(stderr, "stall: whole TV 10s: programs %.0f%% (ours %.0f), kernel %.0f%% (for us %.0f), "
                "interrupts %.0f + %.0f%%, idle %.0f%%, waiting for the disk %.0f%% | reading program %d%s\n",
                PART(0) + PART(1), PART(8), PART(2), PART(9), PART(5), PART(6), PART(3), PART(4),
                atomic_load(&who_at), stuck && stuck == atomic_load(&who_at) ? ", STUCK there" : "");
    stuck = atomic_load(&who_at);
    memcpy(was, is, sizeof(was));
    at = now;
    sample_decoder();
}

static void watch_gpu_step(int64_t picture)
{
    static bool started;
    if (!started) {
        started = true;
        mp_thread thread;
        if (!mp_thread_create(&thread, who_thread, NULL))
            mp_thread_detach(thread);
    }
    whole_tv();
    struct gpu_now now = read_gpu();
    if (picture && gpu_log.of != picture) {
        gpu_log.of = picture;
        gpu_log.before = gpu_log.last;
        who_ran(true);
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
        who_ran(false);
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

// test: who maps and unmaps memory while a video plays. Each one locks the whole program's
// memory, and the GPU's driver needs that lock for every picture.
static MP_THREAD_VOID map_thread(void *arg)
{
    mp_thread_set_name("map-watch");
    int fd = open("/proc/self/statm", O_RDONLY | O_CLOEXEC);
    long old[2] = {0};
    struct { long size, data; int num; } kind[64];
    int kinds = 0, changes = 0, looks = 0;
    int64_t told = mp_time_ns();
    while (fd >= 0) {
        mp_sleep_ns(MP_TIME_MS_TO_NS((atomic_load(&esplus_fix) & ESPLUS_FIX_WATCH) ? 1 : 500));
        char text[128];
        int got = pread(fd, text, sizeof(text) - 1, 0);
        if (got <= 0)
            continue;
        text[got] = 0;
        long now[2] = {0};
        if (sscanf(text, "%ld %*d %*d %*d %*d %ld", &now[0], &now[1]) != 2)
            continue;
        looks++;
        if (old[0] && (now[0] != old[0] || now[1] != old[1])) {
            changes++;
            long size = (now[0] - old[0]) * 4, data = (now[1] - old[1]) * 4;
            int n = 0;
            while (n < kinds && (kind[n].size != size || kind[n].data != data))
                n++;
            if (n < 64) {
                if (n == kinds) {
                    kind[n].size = size;
                    kind[n].data = data;
                    kind[n].num = 0;
                    kinds++;
                }
                kind[n].num++;
            }
        }
        old[0] = now[0];
        old[1] = now[1];
        if (mp_time_ns() - told > MP_TIME_S_TO_NS(10)) {
            char line[600] = "";
            size_t at = 0;
            for (int k = 0; k < 16; k++) {
                int best = -1;
                for (int n = 0; n < kinds; n++) {
                    if (kind[n].num && (best < 0 || kind[n].num > kind[best].num))
                        best = n;
                }
                if (best < 0 || at > sizeof(line) - 40)
                    break;
                at += snprintf(line + at, sizeof(line) - at, " %+ld/%+ld:%d", kind[best].size,
                               kind[best].data, kind[best].num);
                kind[best].num = 0;
            }
            if (atomic_load(&esplus_fix) & ESPLUS_FIX_WATCH)
                fprintf(stderr, "stall: MAPS 10s: %d changes in %d looks, %d kinds | kB mapped/usable:times%s\n",
                        changes, looks, kinds, line);
            changes = looks = kinds = 0;
            told = mp_time_ns();
        }
    }
    MP_THREAD_RETURN();
}

static MP_THREAD_VOID watch_thread(void *arg)
{
    mp_thread_set_name("stall-watch");
    mp_thread maps;
    if (!mp_thread_create(&maps, map_thread, NULL))
        mp_thread_detach(maps);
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

// Decoder and subtitle threads fill all four cores. A picture passes through several threads
// before the GPU gets it, and each waited for a core: the GPU did nothing for 10 to 60 ms
// and was then blamed for being late. These threads need 1 to 2 ms a picture. Tizen's CPU
// boosting makes them real-time threads without a privilege.
static void first_in_line(struct mp_log *log)
{
    static int boosted[24], num;
    static int64_t looked;
    bool want = (atomic_load(&esplus_fix) & ESPLUS_FIX_FIRST_IN_LINE) && esplus_sound_only();
    int64_t now = mp_time_ns();
    if ((!want && !num) || (want && looked && now - looked < MP_TIME_S_TO_NS(2)))
        return;
    looked = now;
    struct { int pid, *tid, count; } group = {getpid()};
    static int (*set)(__typeof__(group), int, int, int), (*clear)(__typeof__(group));
    static bool tried;
    if (!tried) {
        tried = true;
        void *lib = dlopen("libcapi-system-resource.so.1", RTLD_NOW);
        *(void **)&set = lib ? dlsym(lib, "resource_set_cpu_boosting") : NULL;
        *(void **)&clear = lib ? dlsym(lib, "resource_clear_cpu_boosting") : NULL;
    }
    if (!set || !clear)
        return;
    if (!want) {
        group.tid = boosted;
        group.count = num;
        mp_info(log, "first in line: off again for %d threads -> %d\n", num, clear(group));
        num = 0;
        return;
    }
    int found[MP_ARRAY_SIZE(boosted)], all = 0, fresh[MP_ARRAY_SIZE(boosted)], more = 0;
    DIR *dir = opendir("/proc/self/task");
    for (struct dirent *d; dir && (d = readdir(dir)) && all < MP_ARRAY_SIZE(found);) {
        int tid = atoi(d->d_name);
        char name[32] = "";
        if (!tid)
            continue;
        read_task(tid, "comm", name, sizeof(name));
        if (strncmp(name, "mpv-draw", 8) && strncmp(name, "mali-cmar", 9) &&
            strncmp(name, "mali-frag", 9))
            continue;
        found[all++] = tid;
        bool known = false;
        for (int n = 0; n < num; n++)
            known |= boosted[n] == tid;
        if (!known)
            fresh[more++] = tid;
    }
    if (dir)
        closedir(dir);
    memcpy(boosted, found, sizeof(found[0]) * all);
    num = all;
    if (more) {
        group.tid = fresh;
        group.count = more;
        mp_info(log, "first in line: %d threads -> %d\n", more, set(group, 1, 0, -1));
    }
}

void esplus_keep_freed(bool keep)
{
    static atomic_int now; // 0 off, 1 on, 2 large blocks too
    int want = !keep ? 0 : atomic_load(&esplus_fix) & ESPLUS_FIX_EASE ? 2 : 1;
    if (atomic_exchange(&now, want) == want)
        return;
    mallopt(-9, keep); // Samsung's own number, no other libc has it
    // Blocks above this are mapped and unmapped each time: packets of 500 to 900 kB.
    mallopt(M_MMAP_THRESHOLD, want == 2 ? 4 << 20 : 512 << 10);
    if (!keep)
        malloc_trim(0);
}

void esplus_steps_begin(struct mp_log *log, const char *what)
{
    first_in_line(log);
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
