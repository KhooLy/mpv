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

static uintptr_t absolute(const struct dl_phdr_info *info, uintptr_t ptr)
{
    return ptr < info->dlpi_addr ? ptr + info->dlpi_addr : ptr;
}

static int patch_slot(uintptr_t *slot)
{
    long page = sysconf(_SC_PAGESIZE);
    void *base = (void *)((uintptr_t)slot & ~((uintptr_t)page - 1));
    if (mprotect(base, page, PROT_READ | PROT_WRITE))
        return 0;
    *slot = (uintptr_t)tap_print;
    return 1;
}

static int patch_relocs(const struct dl_phdr_info *info, const Elf32_Rel *rel,
                        size_t bytes, const Elf32_Sym *syms, const char *strs)
{
    int patched = 0;
    for (size_t n = 0; n < bytes / sizeof(*rel); n++) {
        unsigned type = ELF32_R_TYPE(rel[n].r_info);
        if (type != R_ARM_JUMP_SLOT && type != R_ARM_GLOB_DAT)
            continue;
        const Elf32_Sym *sym = &syms[ELF32_R_SYM(rel[n].r_info)];
        if (strcmp(strs + sym->st_name, "__dlog_print"))
            continue;
        patched += patch_slot((uintptr_t *)(info->dlpi_addr + rel[n].r_offset));
    }
    return patched;
}

static int visit(struct dl_phdr_info *info, size_t size, void *data)
{
    int *total = data;
    if (!wanted_module(info->dlpi_name))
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
        patched += patch_relocs(info, jmprel, jmprel_size, syms, strs);
    if (rel)
        patched += patch_relocs(info, rel, rel_size, syms, strs);
    mp_info(tap_log, "dlog tap: %s: %d slot(s)\n", info->dlpi_name, patched);
    *total += patched;
    return 0;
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
    static bool done;
    if (done)
        return 0;
    done = true;
    tizen_dlog_tap_attach(log);
    void *dlog = dlopen("libdlog.so.0", RTLD_NOW | RTLD_NOLOAD);
    if (!dlog)
        dlog = dlopen("libdlog.so.0", RTLD_NOW);
    if (dlog)
        *(void **)&real_print = dlsym(dlog, "__dlog_print");
    int total = 0;
    dl_iterate_phdr(visit, &total);
    mp_info(log, "dlog tap: %d slot(s) patched, forwarding %s\n", total,
            real_print ? "on" : "off");
    return total;
#else
    return 0;
#endif
}
