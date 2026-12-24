#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "common/common.h"
#include "common/msg.h"
#include "osdep/threads.h"
#include "osdep/timer.h"
#include "tizen_dlog_tap.h"

typedef int (*dlog_print_fn)(int, int, const char *, const char *, ...);

static dlog_print_fn real_print;
static struct mp_log *tap_log;
static mp_static_mutex tap_lock = MP_STATIC_MUTEX_INITIALIZER;
static atomic_int budget;
static atomic_llong window;
static atomic_int dropped;

static const char *const modules[] = {
    "esplusplayer", "plusplayer-core", "espplayer-core", "trackrenderer", "libmixer",
};

static const char *const skip[] = {
    "pktinfo", "[ENTER]", "[LEAVE]", "DUMP type",
};

static const char *const keep[] = {
    "nvalid", "ail", "rror", "can't", "cannot", "already", "not ", "denied",
    "eek", "repare", "tate", "tream", "ctivat", "onflict", "apab", "rivilege",
    "overrun", "underrun", "eos", "EOS", "esource", "mismatch", "unsupported",
};

static bool wanted(const char *msg)
{
    for (size_t n = 0; n < MP_ARRAY_SIZE(skip); n++) {
        if (strstr(msg, skip[n]))
            return false;
    }
    for (size_t n = 0; n < MP_ARRAY_SIZE(keep); n++) {
        if (strstr(msg, keep[n]))
            return true;
    }
    return false;
}

static int tap_print(int log_id, int prio, const char *tag, const char *fmt, ...)
{
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    if (real_print)
        real_print(log_id, prio, tag, "%s", msg);

    if (!wanted(msg))
        return 0;
    mp_mutex_lock(&tap_lock);
    if (tap_log) {
        long long now = mp_time_ns() / 1000000000LL;
        if (atomic_exchange(&window, now) != now)
            atomic_store(&budget, 100);
        if (atomic_fetch_sub(&budget, 1) <= 0) {
            atomic_fetch_add(&dropped, 1);
        } else {
            size_t len = strlen(msg);
            while (len && (msg[len - 1] == '\n' || msg[len - 1] == ' '))
                msg[--len] = '\0';
            int lost = atomic_exchange(&dropped, 0);
            if (lost)
                mp_info(tap_log, "dlog: %d messages skipped\n", lost);
            mp_info(tap_log, "dlog %s: %s\n", tag ? tag : "?", msg);
        }
    }
    mp_mutex_unlock(&tap_lock);
    return 0;
}

static bool wanted_module(const char *name)
{
    if (!name || !*name)
        return false;
    for (size_t n = 0; n < MP_ARRAY_SIZE(modules); n++) {
        if (strstr(name, modules[n]))
            return true;
    }
    return false;
}

// What the TV's own player tells the picture chip about a video. Only written to
// the log; every call goes on unchanged.
typedef int (*tv_call_fn)(uintptr_t, uintptr_t, uintptr_t, uintptr_t);
enum { SET_RES, SET_PRE_RES, VIDEO_START, VIDEO_STOP, WINDOW_FPS, NUM_TV_CALLS };
static const char *const tv_calls[NUM_TV_CALLS] = {
    "avoc_set_resolution_v21", "avoc_set_pre_resolution_v21", "avoc_video_start",
    "avoc_video_stop", "ppi_video_dp_control_set_window_framerate",
};
static const char *const tv_modules[] = {"libvideo-sink.so", "libgsttvvideosink"};
static tv_call_fn tv_real[NUM_TV_CALLS];

static int tv_call(int which, uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d)
{
    char values[600] = "";
    if ((which == SET_RES || which == SET_PRE_RES) && b) {
        const int32_t *v = (const int32_t *)b;   // avoc_tpt_resolution_s, 136 bytes
        size_t at = 0;
        for (int n = 0; n < 34 && at < sizeof(values) - 16; n++)
            at += snprintf(values + at, sizeof(values) - at, " %d", (int)v[n]);
    }
    int r = tv_real[which](a, b, c, d);
    mp_mutex_lock(&tap_lock);
    if (tap_log) {
        mp_info(tap_log, "tv call %s(0x%x, 0x%x, 0x%x) -> %d%s%s\n", tv_calls[which],
                (unsigned)a, (unsigned)b, (unsigned)c, r, values[0] ? " values" : "", values);
    }
    mp_mutex_unlock(&tap_lock);
    return r;
}

#define TV_CALL(name, which) \
    static int name(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d) \
    { return tv_call(which, a, b, c, d); }
TV_CALL(tv_set_res, SET_RES)
TV_CALL(tv_set_pre_res, SET_PRE_RES)
TV_CALL(tv_video_start, VIDEO_START)
TV_CALL(tv_video_stop, VIDEO_STOP)
TV_CALL(tv_window_fps, WINDOW_FPS)
static const tv_call_fn tv_taps[NUM_TV_CALLS] = {
    tv_set_res, tv_set_pre_res, tv_video_start, tv_video_stop, tv_window_fps,
};

static bool omx_only, omx_module;
static void omx_log(int level, const char *tag, const char *fmt, ...);

static uintptr_t absolute(const struct dl_phdr_info *info, uintptr_t ptr)
{
    return ptr < info->dlpi_addr ? ptr + info->dlpi_addr : ptr;
}

static int patch_slot(uintptr_t *slot, uintptr_t to)
{
    if (*slot == to)
        return 0;
    long page = sysconf(_SC_PAGESIZE);
    void *base = (void *)((uintptr_t)slot & ~((uintptr_t)page - 1));
    if (mprotect(base, page, PROT_READ | PROT_WRITE))
        return 0;
    *slot = to;
    return 1;
}

static int patch_relocs(const struct dl_phdr_info *info, const Elf32_Rel *rel,
                        size_t bytes, const Elf32_Sym *syms, const char *strs, bool tv)
{
    int patched = 0;
    for (size_t n = 0; n < bytes / sizeof(*rel); n++) {
        unsigned type = ELF32_R_TYPE(rel[n].r_info);
        if (type != R_ARM_JUMP_SLOT && type != R_ARM_GLOB_DAT)
            continue;
        const Elf32_Sym *sym = &syms[ELF32_R_SYM(rel[n].r_info)];
        const char *name = strs + sym->st_name;
        uintptr_t to = 0;
        if (!tv && !strcmp(name, "__dlog_print"))
            to = (uintptr_t)tap_print;
        if (omx_only && !strcmp(name, "_SDP_OSAL_Log"))
            to = (uintptr_t)omx_log;
        for (int c = 0; tv && c < NUM_TV_CALLS; c++) {
            if (strcmp(name, tv_calls[c]))
                continue;
            if (tv_real[c])
                to = (uintptr_t)tv_taps[c];
        }
        if (to)
            patched += patch_slot((uintptr_t *)(info->dlpi_addr + rel[n].r_offset), to);
    }
    return patched;
}

static void (*omx_hear)(const char *msg);

static void omx_log(int level, const char *tag, const char *fmt, ...)
{
    char msg[200];
    if (!fmt || strstr(fmt, " In , ") || strstr(fmt, " Out , ") || strstr(fmt, "EMPTIED"))
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    omx_hear(msg);
}

static int visit(struct dl_phdr_info *info, size_t size, void *data)
{
    int *total = data;
    bool tv = false;
    omx_module = info->dlpi_name && strstr(info->dlpi_name, "VR360DEC");
    for (size_t n = 0; info->dlpi_name && n < MP_ARRAY_SIZE(tv_modules); n++)
        tv |= !!strstr(info->dlpi_name, tv_modules[n]);
    if (omx_only ? !omx_module : !tv && !wanted_module(info->dlpi_name))
        return 0;
    const Elf32_Dyn *dyn = NULL;
    for (int n = 0; n < info->dlpi_phnum; n++) {
        if (info->dlpi_phdr[n].p_type == PT_DYNAMIC)
            dyn = (const Elf32_Dyn *)(info->dlpi_addr + info->dlpi_phdr[n].p_vaddr);
    }
    if (!dyn)
        return 0;
    const Elf32_Rel *jmprel = NULL, *rel = NULL;
    const Elf32_Sym *syms = NULL;
    const char *strs = NULL;
    size_t jmprel_size = 0, rel_size = 0;
    for (; dyn->d_tag != DT_NULL; dyn++) {
        switch (dyn->d_tag) {
        case DT_JMPREL: jmprel = (void *)absolute(info, dyn->d_un.d_ptr); break;
        case DT_PLTRELSZ: jmprel_size = dyn->d_un.d_val; break;
        case DT_REL: rel = (void *)absolute(info, dyn->d_un.d_ptr); break;
        case DT_RELSZ: rel_size = dyn->d_un.d_val; break;
        case DT_SYMTAB: syms = (void *)absolute(info, dyn->d_un.d_ptr); break;
        case DT_STRTAB: strs = (void *)absolute(info, dyn->d_un.d_ptr); break;
        }
    }
    if (!syms || !strs)
        return 0;
    int patched = 0;
    if (jmprel)
        patched += patch_relocs(info, jmprel, jmprel_size, syms, strs, tv);
    if (rel)
        patched += patch_relocs(info, rel, rel_size, syms, strs, tv);
    if (patched && !omx_only)
        mp_info(tap_log, "dlog tap: %s: %d slot(s)\n", info->dlpi_name, patched);
    *total += patched;
    return 0;
}

int tizen_omx_tap(void (*hear)(const char *msg))
{
    int total = 0;
#if defined(__arm__)
    omx_hear = hear;
    omx_only = true;
    dl_iterate_phdr(visit, &total);
    omx_only = false;
#endif
    return total;
}

void tizen_dlog_tap_attach(struct mp_log *log)
{
    mp_mutex_lock(&tap_lock);
    tap_log = log;
    mp_mutex_unlock(&tap_lock);
}

int tizen_dlog_tap_install(struct mp_log *log)
{
#if defined(__arm__)
    // Called again later: the TV loads parts of its player when a video starts.
    tizen_dlog_tap_attach(log);
    void *dlog = dlopen("libdlog.so.0", RTLD_NOW | RTLD_NOLOAD);
    if (!dlog)
        dlog = dlopen("libdlog.so.0", RTLD_NOW);
    if (dlog)
        *(void **)&real_print = dlsym(dlog, "__dlog_print");
    // Before the walk: the loader's lock is held during it.
    for (int c = 0; c < NUM_TV_CALLS; c++) {
        void *lib = tv_real[c] ? NULL :
            dlopen(c == WINDOW_FPS ? "libvideo-dp-control.so.0" : "libavoc.so",
                   RTLD_NOW | RTLD_NOLOAD);
        if (lib)
            *(void **)&tv_real[c] = dlsym(lib, tv_calls[c]);
    }
    int total = 0;
    dl_iterate_phdr(visit, &total);
    if (total) {
        mp_info(log, "dlog tap: %d slot(s) patched, forwarding %s\n", total,
                real_print ? "on" : "off");
    }
    return total;
#else
    return 0;
#endif
}
