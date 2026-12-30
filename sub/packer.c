/*
 * Copyright (C) 2006 Evgeniy Stepanov <eugeni.stepanov@gmail.com>
 *
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * mpv is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with mpv.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <string.h>
#include <stdarg.h>
#include <stdbool.h>
#include <assert.h>
#include <stdatomic.h>
#include <stdlib.h>

#include "config.h"
#if HAVE_TIZEN_ESPLUS
#include <sys/mman.h>
#include "video/out/tizen_steps.h"
#endif

#include <ass/ass.h>
#include <ass/ass_types.h>
#if HAVE_SUBRANDR
#include <subrandr/subrandr.h>
#endif

#include <libavutil/mem.h>

#include "common/common.h"
#include "osdep/threads.h"
#include "osdep/timer.h"
#include "packer.h"
#include "nv_engine.h"
#include "img_convert.h"
#include "osd.h"
#include "video/out/bitmap_packer.h"
#include "video/mp_image.h"
#include "video/mp_image_pool.h"

// Memory of finished pictures, kept for the next ones.
#define KEEP_BLOCKS 128
#if HAVE_TIZEN_ESPLUS
#define KEEP_BYTES esplus_memory_for(48 << 20) // at most this much unused
#else
#define KEEP_BYTES (48 << 20)
#endif

struct mp_sub_packer {
    struct sub_bitmap *cached_parts; // only for the array memory
    struct sub_bitmap *cached_subrandr_images;
    struct mp_image_pool *pool;
    struct mp_image *cached_img;
    struct sub_bitmaps cached_subs;
    bool cached_subs_valid;
    struct sub_bitmap rgba_imgs[MP_SUB_BB_LIST_MAX];
    struct bitmap_packer *packer;
    bool reuse;
    // Flat blocks left out (mp_sub_packer_set_sparse).
    bool sparse_ok, sparse;
    struct packed_src *srcs;    // the images the cached parts were cut from
    int num_srcs;
    struct small_src *small;    // for each cached part
    int lost;                   // frames that could not be packed
    bool store;                 // memory from the store below
};

// A part of an image that libass left small: copied as it is and enlarged by the graphics
// chip, which does what libass would have done, with a fraction of the bytes.
struct small_src {
    const struct ass_image *img;    // NULL: an ordinary part
    int x, y;                       // in its small pixels
};

struct packed_src {
    uint64_t id;
    int w, h, x, y;
    int first, num;             // its parts in cached_parts
};

// All packers share it: the threads that render ahead make dozens of pictures of
// up to 4 MB, of a different size each. Fresh memory for each of them was 1300 page
// faults a picture, and those hold up every other thread that needs the memory map.
static struct {
    mp_mutex lock;
    int packers;
    struct block { uint8_t *mem; size_t size; bool used; } b[KEEP_BLOCKS];
} mem = {.lock = MP_STATIC_MUTEX_INITIALIZER};


static void trim_blocks(size_t most)
{
    size_t idle = 0;
    for (int n = 0; n < KEEP_BLOCKS; n++) {
        struct block *b = &mem.b[n];
        if (!b->mem || b->used)
            continue;
        idle += b->size;
        if (idle > most) {
            idle -= b->size;
            av_free(b->mem);
            *b = (struct block){0};
        }
    }
}

#if HAVE_TIZEN_ESPLUS
// The threads that render ahead only get what is left of the processor. Every new page
// takes the process's memory map, and one of them that is pushed off its core just then
// keeps it: the next one that maps memory waits for that thread, and all others, the
// drawing thread among them, wait behind it. A sign that appears at once needs 20000
// new pages in two seconds. So a thread of ordinary priority makes the pages, in one
// piece of addresses that is mapped once: after that the map never changes for it.
#define STORE_UNIT  (64 << 10)
#define STORE_UNITS 4096        // 256 MB of addresses, half if there is no room
#define STORE_PAGE  4096
enum { UNIT_NONE, UNIT_WANTED, UNIT_MADE };
static struct {                 // mem.lock
    bool tried;
    uint8_t *base;
    int units;
    mp_cond wake, made;
    bool used[STORE_UNITS];
    uint8_t state[STORE_UNITS];
    uint16_t len[STORE_UNITS];  // of the picture that starts here
    int num_wanted, num_idle;   // idle: made and not used
    int num_used, most_used;    // most: since the last look at the free memory
    int most_idle;              // while memory is low, else -1
    int64_t looked;
} store = {.most_idle = -1};

#define LOOK_NS MP_TIME_S_TO_NS(5)

static int store_most_idle(void)
{
    int most = mem.packers ? KEEP_BYTES / STORE_UNIT : 0;
    return store.most_idle < 0 ? most : MPMIN(most, store.most_idle);
}

// When the TV is short of memory, only what the last seconds needed is kept: the
// system would push the rest out anyway, and fetch it back when a frame wants it.
static void store_look(void)
{
    int needed = store.most_used - store.num_used;
    store.most_used = store.num_used;
    mp_mutex_unlock(&mem.lock);
    bool low = esplus_memory_low();
    mp_mutex_lock(&mem.lock);
    store.most_idle = low ? MPMAX(needed, 0) + (2 << 20) / STORE_UNIT : -1;
    store.looked = mp_time_ns();
}

static MP_THREAD_VOID store_thread(void *arg)
{
    mp_thread_set_name("sub/memory");
    mp_mutex_lock(&mem.lock);
    for (;;) {
        if (store.num_wanted) {
            int n = 0;
            while (store.state[n] != UNIT_WANTED)
                n++;
            mp_mutex_unlock(&mem.lock);
            volatile uint8_t *at = store.base + n * (size_t)STORE_UNIT;
            for (int i = 0; i < STORE_UNIT; i += STORE_PAGE)
                at[i] = 0;
            mp_mutex_lock(&mem.lock);
            store.state[n] = UNIT_MADE;
            if (!--store.num_wanted)
                mp_cond_broadcast(&store.made);
        } else if (store.num_idle > store_most_idle()) {
            // Give back from the far end; that only reads the memory map.
            int end = store.units;
            while (store.used[end - 1] || store.state[end - 1] != UNIT_MADE)
                end--;
            int most = MPMIN(store.num_idle - store_most_idle(), 16), n = end;
            while (n > 0 && end - n < most && !store.used[n - 1] &&
                   store.state[n - 1] == UNIT_MADE)
                store.used[--n] = true;
            store.num_idle -= end - n;
            mp_mutex_unlock(&mem.lock);
            madvise(store.base + n * (size_t)STORE_UNIT, (end - n) * (size_t)STORE_UNIT,
                    MADV_DONTNEED);
            mp_mutex_lock(&mem.lock);
            for (int i = n; i < end; i++) {
                store.used[i] = false;
                store.state[i] = UNIT_NONE;
            }
        } else if (store.num_idle <= (2 << 20) / STORE_UNIT) {
            mp_cond_wait(&store.wake, &mem.lock);
        } else if (mp_time_ns() - store.looked >= LOOK_NS) {
            store_look();
        } else {
            mp_cond_timedwait(&store.wake, &mem.lock, LOOK_NS);
        }
    }
    MP_THREAD_RETURN();
}

// NULL: no room, or no store.
static uint8_t *store_get(size_t need, size_t *size)
{
    int num = (need + STORE_UNIT - 1) / STORE_UNIT, at = -1;
    mp_mutex_lock(&mem.lock);
    // Rather where all pages are there already.
    for (int pass = 0; pass < 2 && at < 0 && store.base; pass++) {
        for (int n = 0, run = 0; n < store.units && at < 0; n++) {
            bool fits = !store.used[n] && (pass || store.state[n] == UNIT_MADE);
            run = fits ? run + 1 : 0;
            if (run == num)
                at = n + 1 - num;
        }
    }
    if (at >= 0) {
        bool wait = false;
        for (int n = at; n < at + num; n++) {
            store.used[n] = true;
            if (store.state[n] == UNIT_MADE) {
                store.num_idle--;
            } else {
                store.state[n] = UNIT_WANTED;
                store.num_wanted++;
                wait = true;
            }
        }
        store.len[at] = num;
        store.num_used += num;
        store.most_used = MPMAX(store.most_used, store.num_used);
        if (wait)
            mp_cond_signal(&store.wake);
        for (int n = at; n < at + num; n++) {
            while (store.state[n] != UNIT_MADE)
                mp_cond_wait(&store.made, &mem.lock);
        }
    }
    mp_mutex_unlock(&mem.lock);
    *size = num * (size_t)STORE_UNIT;
    return at < 0 ? NULL : store.base + at * (size_t)STORE_UNIT;
}

// mem.lock is held. Whether it was from the store.
static bool store_done(uint8_t *data)
{
    if (!store.base || data < store.base ||
        data >= store.base + store.units * (size_t)STORE_UNIT)
        return false;
    int at = (data - store.base) / STORE_UNIT;
    for (int n = at; n < at + store.len[at]; n++)
        store.used[n] = false;
    // The first ones to be kept: from now on the thread looks at the free memory.
    bool first = store.num_idle <= (2 << 20) / STORE_UNIT;
    store.num_idle += store.len[at];
    store.num_used -= store.len[at];
    store.len[at] = 0;
    if (store.num_idle > store_most_idle() ||
        (first && store.num_idle > (2 << 20) / STORE_UNIT))
        mp_cond_signal(&store.wake);
    return true;
}

#ifdef ASS_NV_API_MEMORY
// libass draws the shapes with blocks as large, and gives back most of them when a
// frame is done: both take what the other leaves, and the same limit is for both.
static void *libass_get(size_t need)
{
    size_t size;
    return atomic_load(&esplus_fix) & ESPLUS_FIX_STORE ? store_get(need, &size) : NULL;
}

static int libass_give(void *ptr, size_t size)
{
    mp_mutex_lock(&mem.lock);
    bool ours = store_done(ptr);
    mp_mutex_unlock(&mem.lock);
    return ours;
}
#endif

// Called by a thread of ordinary priority: the new one gets the same.
static void store_start(void)
{
    if (store.tried)
        return;
    store.tried = true;
    size_t size;
    void *base = MAP_FAILED;
    for (int n = STORE_UNITS; n >= STORE_UNITS / 2 && base == MAP_FAILED; n /= 2) {
        store.units = n;
        size = (n + 1) * (size_t)STORE_UNIT;    // one more to align it
        base = mmap(NULL, size, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    }
    if (base == MAP_FAILED)
        return;
    mp_cond_init(&store.wake);
    mp_cond_init(&store.made);
    store.base = (uint8_t *)MP_ALIGN_UP((uintptr_t)base, STORE_UNIT);
    mp_thread thread;
    if (mp_thread_create(&thread, store_thread, NULL)) {
        munmap(base, size);
        store.base = NULL;
        return;
    }
    mp_thread_detach(thread);
#ifdef ASS_NV_API_MEMORY
    ass_nv_set_memory(libass_get, libass_give);
#endif
}
#endif

static void block_done(void *opaque, uint8_t *data)
{
    mp_mutex_lock(&mem.lock);
#if HAVE_TIZEN_ESPLUS
    if (store_done(data)) {
        mp_mutex_unlock(&mem.lock);
        return;
    }
#endif
    for (int n = 0; n < KEEP_BLOCKS; n++) {
        if (mem.b[n].mem == data) {
            mem.b[n].used = false;
            data = NULL;
            break;
        }
    }
    trim_blocks(mem.packers ? KEEP_BYTES : 0);
    mp_mutex_unlock(&mem.lock);
    av_free(data);
}

static void packer_free(void *ptr)
{
    mp_mutex_lock(&mem.lock);
    if (!--mem.packers) {
        trim_blocks(0);
#if HAVE_TIZEN_ESPLUS
        if (store.base)
            mp_cond_signal(&store.wake);
#endif
    }
    mp_mutex_unlock(&mem.lock);
}

// Free with talloc_free().
struct mp_sub_packer *mp_sub_packer_alloc(void *ta_parent)
{
    struct mp_sub_packer *p = talloc_zero(ta_parent, struct mp_sub_packer);
    talloc_set_destructor(p, packer_free);
    mp_mutex_lock(&mem.lock);
    mem.packers++;
#if HAVE_TIZEN_ESPLUS
    store_start();
#endif
    mp_mutex_unlock(&mem.lock);
    p->packer = talloc_zero(p, struct bitmap_packer);
    p->packer->padding = 1; // assume bilinear sampling
    p->pool = mp_image_pool_new(p);
    // MPV_SUB_PACK_REUSE=0: always copy the bitmaps again.
    const char *reuse = getenv("MPV_SUB_PACK_REUSE");
    p->reuse = !reuse || strcmp(reuse, "0");
    // MPV_SUB_PACK_SPARSE=0: pack whole bitmaps.
    const char *sparse = getenv("MPV_SUB_PACK_SPARSE");
    p->sparse_ok = !sparse || strcmp(sparse, "0");
    return p;
}

// The id of an image's pixels (struct sub_bitmap.id), 0 if libass has none.
static uint64_t image_id(const ASS_Image *img)
{
#ifdef ASS_NV_API_IMAGE_ID
    return ass_nv_image_id(img);
#else
    return 0;
#endif
}

// Whether the images are, in order, the bitmaps (id, w, h) of the packed
// picture of the last call.
static bool same_bitmaps(struct mp_sub_packer *p, ASS_Image **image_lists,
                         int num_image_lists)
{
    int n = 0;
    for (int l = 0; l < num_image_lists; l++) {
        for (struct ass_image *img = image_lists[l]; img; img = img->next) {
            if (img->w == 0 || img->h == 0)
                continue;
            if (n >= p->num_srcs)
                return false;
            struct packed_src *s = &p->srcs[n++];
            uint64_t id = image_id(img);
            if (!id || id != s->id || img->w != s->w || img->h != s->h)
                return false;
        }
    }
    return n == p->num_srcs && n > 0;
}

int mp_sub_packer_take_lost(struct mp_sub_packer *p)
{
    int lost = p->lost;
    p->lost = 0;
    return lost;
}

void mp_sub_packer_set_store(struct mp_sub_packer *p, bool on)
{
    p->store = on;
}

// Whether flat blocks of libass images are taken from their map and never read.
bool mp_sub_packer_uses_map(struct mp_sub_packer *p, int format)
{
    return p->sparse && p->sparse_ok && format != SUBBITMAP_BGRA;
}

void mp_sub_packer_set_sparse(struct mp_sub_packer *p, bool sparse)
{
    if (sparse != p->sparse)
        p->cached_subs_valid = false;
    p->sparse = sparse;
}

#define SPARSE_MIN 48       // smaller bitmaps are packed whole
#define SPARSE_GAP 2        // flat runs up to this many blocks join mixed ones
#define SPARSE_MAX_COLS 1024

// 0 or 1 if every pixel of the block is 0 or 255, 2 otherwise.
static int block_class(const uint8_t *p, ptrdiff_t stride, int w, int h)
{
    uint64_t any = 0, all = UINT64_MAX;
    for (int y = 0; y < h; y++, p += stride) {
        int x = 0;
        for (; x + 8 <= w; x += 8) {
            uint64_t v;
            memcpy(&v, p + x, 8);
            any |= v;
            all &= v;
        }
        for (; x < w; x++) {
            any |= p[x];
            all &= p[x] | ~UINT64_C(0xFF);
        }
        if (any && all != UINT64_MAX)
            return 2;
    }
    return !any ? 0 : 1;
}

struct sparse_run {
    int x, w, y, h, cls;
};

static void add_run(struct mp_sub_packer *p, struct sub_bitmaps *res,
                    const struct ass_image *img, struct sparse_run r)
{
    static const uint8_t opaque = 255;
    MP_TARRAY_GROW(p, p->cached_parts, res->num_parts);
    MP_TARRAY_GROW(p, p->small, res->num_parts);
    p->small[res->num_parts] = (struct small_src){0};
    struct sub_bitmap *b = &p->cached_parts[res->num_parts++];
    *b = (struct sub_bitmap){
        .bitmap = r.cls == 1 ? (void *)&opaque
                             : img->bitmap + r.y * (ptrdiff_t)img->stride + r.x,
        .stride = r.cls == 1 ? 1 : img->stride,
        .libass.color = img->color,
        .w = r.cls == 1 ? 1 : r.w, .h = r.cls == 1 ? 1 : r.h,
        .dw = r.w, .dh = r.h,
        .x = img->dst_x + r.x, .y = img->dst_y + r.y,
    };
#ifdef ASS_NV_API_SMALL
    int w, h, by = ass_nv_image_small(img, &w, &h);
    if (by && r.cls != 1) {
        int cols, ox, oy;
        ass_nv_image_flat(img, &cols, &ox, &oy);
        p->small[res->num_parts - 1] = (struct small_src){img, (r.x + ox) / by, (r.y + oy) / by};
        b->bitmap = NULL;
        b->w = r.w / by;
        b->h = r.h / by;
    }
#endif
}

// Cut the image into 16x16 blocks: empty ones are dropped, opaque ones become
// quads that stretch one opaque texel (the packer pads it with itself), and
// only the rest is copied and uploaded. Drawn 1:1 the result has the same
// pixels. Big signs drawn as shapes are flat almost everywhere.
static void add_sparse(struct mp_sub_packer *p, struct sub_bitmaps *res,
                       const struct ass_image *img)
{
    int map_cols = 0, ox = 0, oy = 0;
    const unsigned char *map = NULL;
#ifdef ASS_NV_API_IMAGE_FLAT
    map = ass_nv_image_flat(img, &map_cols, &ox, &oy);
#endif
    int bx0 = ox >> 4, px = ox & 15;
    int cols = (img->w + px + 15) >> 4;
    // With a map the flat blocks may not be written at all (mp_sub_packer_uses_map).
    if ((!map && (img->w < SPARSE_MIN || img->h < SPARSE_MIN)) || cols > SPARSE_MAX_COLS) {
        add_run(p, res, img, (struct sparse_run){0, img->w, 0, img->h, 2});
        return;
    }
    uint8_t cls[SPARSE_MAX_COLS];
    struct sparse_run open[SPARSE_MAX_COLS], next[SPARSE_MAX_COLS];
    int num_open = 0;
    int left = 0, right = img->w, top = 0, bottom = img->h;
#ifdef ASS_NV_API_SMALL
    int all_w, all_h;
    if (map && ass_nv_image_small(img, &all_w, &all_h)) {
        // Whole blocks, also where that is a bit outside of the picture.
        left = -px;
        top = -(oy & 15);
        right = MPMIN(cols * 16 - px, all_w - ox);
        bottom = MPMIN(MP_ALIGN_UP(img->h + oy, 16), all_h) - oy;
    }
#endif
    for (int y = top, bh; y < bottom; y += bh) {
        bh = MPMIN(16 - ((y + oy) & 15), bottom - y);
        if (map) {
            memcpy(cls, map + ((y + oy) >> 4) * (ptrdiff_t)map_cols + bx0, cols);
        } else {
            for (int c = 0; c < cols; c++)
                cls[c] = block_class(img->bitmap + y * (ptrdiff_t)img->stride + c * 16,
                                     img->stride, MPMIN(16, img->w - c * 16), bh);
        }
        for (int c = 0, e; c < cols; c = e) {
            for (e = c + 1; e < cols && cls[e] == cls[c];)
                e++;
            // 3: another image has it (ASS_NV_API_SMALL 2)
            if (cls[c] < 2 && e - c <= SPARSE_GAP && c > 0 && e < cols &&
                cls[c - 1] == 2 && cls[e] == 2)
                memset(cls + c, 2, e - c);
        }
        int o = 0, num = 0;
        for (int c = 0, e; c < cols; c = e) {
            for (e = c + 1; e < cols && cls[e] == cls[c];)
                e++;
            if (!cls[c] || cls[c] == 3)
                continue;
            int x0 = MPMAX(c * 16 - px, left), x1 = MPMIN(e * 16 - px, right);
            while (o < num_open && open[o].x + open[o].w <= x0)
                add_run(p, res, img, open[o++]);
            if (o < num_open && open[o].x == x0 && open[o].w == x1 - x0 &&
                open[o].cls == cls[c])
            {
                next[num] = open[o++];      // goes on below the row above
                next[num++].h += bh;
            } else {
                next[num++] = (struct sparse_run){x0, x1 - x0, y, bh, cls[c]};
            }
        }
        while (o < num_open)
            add_run(p, res, img, open[o++]);
        memcpy(open, next, num * sizeof(next[0]));
        num_open = num;
    }
    for (int o = 0; o < num_open; o++)
        add_run(p, res, img, open[o]);
}

// Up to a quarter more, so that similar frames share pictures.
static int img_size(int size, int least)
{
    int step = least;
    while (step * 8 <= size)
        step *= 2;
    return MP_ALIGN_UP(size, step);
}

// A picture of at least this size. New ones are cleared by the system page by page,
// megabytes for each frame, so those nobody uses any more are taken again.
static struct mp_image *get_img(struct mp_sub_packer *p, int fmt, int w, int h)
{
    w = MP_ALIGN_UP(w, 64);
    int need = mp_image_get_alloc_size(fmt, w, h, 64);
    if (need < 0)
        return NULL;
    // Room to align the start: av_malloc() gives 16 bytes on ARM, and without it
    // mp_image_from_buffer() fails and the frame has no subtitles.
    need += 64;
    uint8_t *found = NULL;
    size_t size = 0;
#if HAVE_TIZEN_ESPLUS
    if (p->store && (atomic_load(&esplus_fix) & ESPLUS_FIX_STORE))
        found = store_get(need, &size);
#endif
    mp_mutex_lock(&mem.lock);
    int best = -1, room = -1;
    for (int n = 0; n < KEEP_BLOCKS && !found; n++) {
        struct block *b = &mem.b[n];
        if (!b->mem) {
            room = n;
        } else if (!b->used && b->size >= need && b->size / 8 <= need &&
                   (best < 0 || b->size < mem.b[best].size)) {
            best = n;
        }
    }
    if (best >= 0) {
        mem.b[best].used = true;
        found = mem.b[best].mem;
        size = mem.b[best].size;
    }
    mp_mutex_unlock(&mem.lock);
    if (!found) {
        size = img_size(need, 64 << 10);
        found = av_malloc(size);
        if (!found)
            return NULL;
        if (room >= 0) {
            mp_mutex_lock(&mem.lock);
            for (room = 0; room < KEEP_BLOCKS && mem.b[room].mem;)
                room++;
            if (room < KEEP_BLOCKS)
                mem.b[room] = (struct block){found, size, true};
            mp_mutex_unlock(&mem.lock);
        }
    }
    struct mp_image *img = mp_image_from_buffer(fmt, w, h, 64, found, size, NULL, block_done);
    if (!img)
        block_done(NULL, found);
    return img;
}

static bool pack(struct mp_sub_packer *p, struct sub_bitmaps *res, int imgfmt)
{
    packer_set_size(p->packer, res->num_parts);

    for (int n = 0; n < res->num_parts; n++)
        p->packer->in[n] = (struct pos){res->parts[n].w, res->parts[n].h};

    if (p->packer->count == 0 || packer_pack(p->packer) < 0)
        return false;

    struct pos bb[2];
    packer_get_bb(p->packer, bb);

    res->packed_w = bb[1].x;
    res->packed_h = bb[1].y;

    talloc_free(p->cached_img);
    // As large as what is in it. The packer keeps the size of the largest frame so
    // far (up to 4096x2048), and frames rendered ahead are kept by the dozen: on a
    // TV that took 168 MB at once for one busy sign, and everything stalled.
    p->cached_img = get_img(p, imgfmt, res->packed_w, res->packed_h);
    if (!p->cached_img) {
        packer_reset(p->packer);
        return false;
    }
    talloc_steal(p, p->cached_img);

    res->packed = p->cached_img;
    static atomic_uint_least64_t packed_ids;
    res->packed_id = atomic_fetch_add(&packed_ids, 1) + 1;

    for (int n = 0; n < res->num_parts; n++) {
        struct sub_bitmap *b = &res->parts[n];
        struct pos pos = p->packer->result[n];

        b->src_x = pos.x;
        b->src_y = pos.y;
    }

    return true;
}

static void fill_padding_1(uint8_t *base, int w, int h, int stride, int padding)
{
    for (int row = 0; row < h; ++row) {
        uint8_t *row_ptr = base + row * stride;
        uint8_t left_pixel = row_ptr[0];
        uint8_t right_pixel = row_ptr[w - 1];

        for (int i = 1; i <= padding; ++i)
            row_ptr[-i] = left_pixel;

        for (int i = 0; i < padding; ++i)
            row_ptr[w + i] = right_pixel;
    }

    int row_bytes = (w + 2 * padding);
    uint8_t *top_row = base - padding;
    for (int i = 1; i <= padding; ++i)
        memcpy(base - i * stride - padding, top_row, row_bytes);

    uint8_t *last_row = base + (h - 1) * stride - padding;
    for (int i = 0; i < padding; ++i)
        memcpy(base + (h + i) * stride - padding, last_row, row_bytes);
}

static void fill_padding_4(uint8_t *base, int w, int h, int stride, int padding)
{
    for (int row = 0; row < h; ++row) {
        uint32_t *row_ptr = (uint32_t *)(base + row * stride);
        uint32_t left_pixel = row_ptr[0];
        uint32_t right_pixel = row_ptr[w - 1];

        for (int i = 1; i <= padding; ++i)
            row_ptr[-i] = left_pixel;

        for (int i = 0; i < padding; ++i)
            row_ptr[w + i] = right_pixel;
    }

    int row_bytes = (w + 2 * padding) * 4;
    uint8_t *top_row = base - padding * 4;
    for (int i = 1; i <= padding; ++i)
        memcpy(base - i * stride - padding * 4, top_row, row_bytes);

    uint8_t *last_row = base + (h - 1) * stride - padding * 4;
    for (int i = 0; i < padding; ++i)
        memcpy(base + (h + i) * stride - padding * 4, last_row, row_bytes);
}

static void draw_ass_rgba(unsigned char *src, int src_w, int src_h,
                          int src_stride, unsigned char *dst, size_t dst_stride,
                          int dst_x, int dst_y, uint32_t color)
{
    const unsigned int r = (color >> 24) & 0xff;
    const unsigned int g = (color >> 16) & 0xff;
    const unsigned int b = (color >>  8) & 0xff;
    const unsigned int a = 0xff - (color & 0xff);

    dst += dst_y * dst_stride + dst_x * 4;

    for (int y = 0; y < src_h; y++, dst += dst_stride, src += src_stride) {
        uint32_t *dstrow = (uint32_t *) dst;
        for (int x = 0; x < src_w; x++) {
            const unsigned int v = src[x];
            int rr = (r * a * v);
            int gg = (g * a * v);
            int bb = (b * a * v);
            int aa =      a * v;
            uint32_t dstpix = dstrow[x];
            unsigned int dstb =  dstpix        & 0xFF;
            unsigned int dstg = (dstpix >>  8) & 0xFF;
            unsigned int dstr = (dstpix >> 16) & 0xFF;
            unsigned int dsta = (dstpix >> 24) & 0xFF;
            dstb = (bb       + dstb * (255 * 255 - aa)) / (255 * 255);
            dstg = (gg       + dstg * (255 * 255 - aa)) / (255 * 255);
            dstr = (rr       + dstr * (255 * 255 - aa)) / (255 * 255);
            dsta = (aa * 255 + dsta * (255 * 255 - aa)) / (255 * 255);
            dstrow[x] = dstb | (dstg << 8) | (dstr << 16) | (dsta << 24);
        }
    }
}

// Busy signs are a thousand pieces of about 20x20 pixels: a call of memcpy() for each row
// cost more than the bytes. Reads and writes nothing outside of the w pixels.
static void copy_piece(uint8_t *dst, const uint8_t *src, int w, int h,
                       ptrdiff_t dst_stride, ptrdiff_t src_stride)
{
    if (w > 128) {
        memcpy_pic(dst, src, w, h, dst_stride, src_stride);
    } else if (w >= 16) {
        for (; h > 0; h--, dst += dst_stride, src += src_stride) {
            for (int x = 0; x + 16 < w; x += 16)
                memcpy(dst + x, src + x, 16);
            memcpy(dst + w - 16, src + w - 16, 16);
        }
    } else if (w >= 8) {
        for (; h > 0; h--, dst += dst_stride, src += src_stride) {
            memcpy(dst, src, 8);
            memcpy(dst + w - 8, src + w - 8, 8);
        }
    } else if (w >= 4) {
        for (; h > 0; h--, dst += dst_stride, src += src_stride) {
            memcpy(dst, src, 4);
            memcpy(dst + w - 4, src + w - 4, 4);
        }
    } else if (w > 0) {
        for (; h > 0; h--, dst += dst_stride, src += src_stride) {
            dst[0] = src[0];
            dst[w / 2] = src[w / 2];
            dst[w - 1] = src[w - 1];
        }
    }
}

// The pieces lie all over the memory: ask for one while the ones before it are copied.
static inline void fetch_piece(const struct sub_bitmap *b)
{
    if (!b->bitmap || b->w > 128)
        return;
    const uint8_t *row = b->bitmap;
    for (int y = 0; y < b->h && y < 32; y++, row += b->stride)
        __builtin_prefetch(row);
}

static bool pack_libass(struct mp_sub_packer *p, struct sub_bitmaps *res)
{
    if (!pack(p, res, IMGFMT_Y8))
        return false;

    int padding = p->packer->padding;
    uint8_t *base = res->packed->planes[0];
    int stride = res->packed->stride[0];

    for (int n = 0; n < res->num_parts; n++) {
        struct sub_bitmap *b = &res->parts[n];
        void *pdata = base + b->src_y * stride + b->src_x;
        if (n + 2 < res->num_parts)
            fetch_piece(&res->parts[n + 2]);
#ifdef ASS_NV_API_SMALL
        struct small_src *s = &p->small[n];
        if (s->img) {
            ass_nv_image_small_copy(s->img, s->x, s->y, b->w, b->h, pdata, stride);
            b->bitmap = pdata;
            b->stride = stride;
            continue;
        }
#endif
        copy_piece(pdata, b->bitmap, b->w, b->h, stride, b->stride);
        fill_padding_1(pdata, b->w, b->h, stride, padding);

        b->bitmap = pdata;
        b->stride = stride;
    }

    return true;
}

static bool pack_rgba(struct mp_sub_packer *p, struct sub_bitmaps *res, int num_scaled)
{
    struct mp_rect bb_list[MP_SUB_BB_LIST_MAX];
    int num_bb = mp_get_sub_bb_list(res, bb_list, MP_SUB_BB_LIST_MAX - num_scaled);

    struct sub_bitmaps imgs = {
        .change_id = res->change_id,
        .format = SUBBITMAP_BGRA,
        .parts = p->rgba_imgs,
        .num_parts = num_scaled + num_bb,
        .video_color_space = res->video_color_space,
    };

    for (int n = 0; n < num_bb; n++) {
        imgs.parts[num_scaled + n].w = bb_list[n].x1 - bb_list[n].x0;
        imgs.parts[num_scaled + n].h = bb_list[n].y1 - bb_list[n].y0;
    }

    if (!pack(p, &imgs, IMGFMT_BGRA))
        return false;

    int padding = p->packer->padding;
    uint8_t *base = imgs.packed->planes[0];
    int stride = imgs.packed->stride[0];

    for (int n = 0; n < num_scaled; n++) {
        struct sub_bitmap *b = &imgs.parts[n];
        uint8_t *dst = base + stride * b->src_y + b->src_x * 4;
        memcpy_pic(dst, b->bitmap, b->w * 4, b->h, stride, b->stride);
        fill_padding_4(dst, b->w, b->h, stride, padding);
        b->bitmap = dst;
        b->stride = stride;
    }

    for (int n = 0; n < num_bb; n++) {
        struct mp_rect bb = bb_list[n];
        struct sub_bitmap *b = &imgs.parts[num_scaled + n];

        b->x = bb.x0;
        b->y = bb.y0;
        b->w = b->dw = mp_rect_w(bb);
        b->h = b->dh = mp_rect_h(bb);
        b->stride = stride;
        b->bitmap = base + b->stride * b->src_y + b->src_x * 4;
        memset_pic(b->bitmap, 0, b->w * 4, b->h, b->stride);

        for (int i = 0; i < res->num_parts; i++) {
            struct sub_bitmap *s = &res->parts[i];

            // Assume mp_get_sub_bb_list() never splits sub bitmaps
            // So we don't clip/adjust the size of the sub bitmap
            if (s->x >= b->x + b->w || s->x + s->w <= b->x ||
                s->y >= b->y + b->h || s->y + s->h <= b->y)
                continue;

            draw_ass_rgba(s->bitmap, s->w, s->h, s->stride,
                          b->bitmap, b->stride,
                          s->x - b->x, s->y - b->y,
                          s->libass.color);
        }
        fill_padding_4(b->bitmap, b->w, b->h, b->stride, padding);
    }

    *res = imgs;
    return true;
}

#if HAVE_ASS_PICTURES
static void add_images(struct mp_sub_packer *p, struct sub_bitmaps *res, ASS_Image *img)
{
    for (; img; img = img->next) {
        if (img->w == 0 || img->h == 0)
            continue;
        MP_TARRAY_GROW(p, p->cached_parts, res->num_parts);
        res->parts = p->cached_parts;
        struct sub_bitmap *b = &res->parts[res->num_parts];
        b->bitmap = img->bitmap;
        b->stride = img->stride;
        b->libass.color = img->color;
        b->dw = b->w = img->w;
        b->dh = b->h = img->h;
        b->x = img->dst_x;
        b->y = img->dst_y;
        res->num_parts++;
    }
}
#endif

// Pack the contents of image_lists[0] to image_lists[num_image_lists-1] into
// a single image, and make *out point to it. *out is completely overwritten.
// If libass reported any change, image_lists_changed must be set (it then
// repacks all images). preferred_osd_format can be set to a desired
// sub_bitmap_format. Currently, only SUBBITMAP_LIBASS is supported.
void mp_sub_packer_pack_ass(struct mp_sub_packer *p, ASS_Image **image_lists,
                        int num_image_lists, bool image_lists_changed, bool video_color_space,
                        int preferred_osd_format, struct sub_bitmaps *out)
{
    int format = preferred_osd_format == SUBBITMAP_BGRA ? SUBBITMAP_BGRA
                                                        : SUBBITMAP_LIBASS;

    if (p->cached_subs_valid && !image_lists_changed &&
        p->cached_subs.format == format)
    {
        *out = p->cached_subs;
        return;
    }

    if (p->reuse && format == SUBBITMAP_LIBASS && p->cached_subs_valid &&
        p->cached_subs.format == SUBBITMAP_LIBASS &&
        p->cached_subs.video_color_space == video_color_space &&
        same_bitmaps(p, image_lists, num_image_lists))
    {
        // The same bitmaps as the packed picture already holds (a fade, a
        // colour change, a move by whole pixels): only the positions and
        // colours change, and the picture is shared instead of copied again.
        int n = 0;
        for (int l = 0; l < num_image_lists; l++) {
            for (struct ass_image *img = image_lists[l]; img; img = img->next) {
                if (img->w == 0 || img->h == 0)
                    continue;
                struct packed_src *s = &p->srcs[n++];
                for (int i = s->first; i < s->first + s->num; i++) {
                    struct sub_bitmap *b = &p->cached_parts[i];
                    b->libass.color = img->color;
                    b->x += img->dst_x - s->x;
                    b->y += img->dst_y - s->y;
                }
                s->x = img->dst_x;
                s->y = img->dst_y;
            }
        }
        p->cached_subs.parts = p->cached_parts;
        *out = p->cached_subs;
        out->change_id = 1;
        return;
    }

    *out = (struct sub_bitmaps){.change_id = 1};
    p->cached_subs_valid = false;

    struct sub_bitmaps res = {
        .change_id = image_lists_changed,
        .format = SUBBITMAP_LIBASS,
        .parts = p->cached_parts,
        .video_color_space = video_color_space,
    };
    bool sparse = p->sparse && p->sparse_ok && format == SUBBITMAP_LIBASS;
    p->num_srcs = 0;

    for (int n = 0; n < num_image_lists; n++) {
        for (struct ass_image *img = image_lists[n]; img; img = img->next) {
            if (img->w == 0 || img->h == 0)
                continue;
            struct packed_src src = {
                .id = image_id(img), .w = img->w, .h = img->h,
                .x = img->dst_x, .y = img->dst_y, .first = res.num_parts,
            };
            if (sparse)
                add_sparse(p, &res, img);
            else
                add_run(p, &res, img, (struct sparse_run){0, img->w, 0, img->h, 2});
            src.num = res.num_parts - src.first;
            MP_TARRAY_APPEND(p, p->srcs, p->num_srcs, src);
        }
    }
    res.parts = p->cached_parts;

    bool r = false;
    if (format == SUBBITMAP_BGRA) {
        r = pack_rgba(p, &res, 0);
    } else {
        r = pack_libass(p, &res);
    }

    if (!r) {
        p->lost += res.num_parts > 0;
        return;
    }

    *out = res;
    p->cached_subs = res;
    p->cached_subs.change_id = 0;
    p->cached_subs_valid = true;
}

#ifdef ASS_NV_SPLIT
struct nv_split_ref {
    unsigned long long key;
    int idx;
};

static int nv_split_cmp(const void *pa, const void *pb)
{
    const struct nv_split_ref *a = pa, *b = pb;
    if (a->key != b->key)
        return a->key < b->key ? -1 : 1;
    return a->idx - b->idx; // stable: keep libass's order within a key
}

void mp_sub_packer_pack_ass_split(struct mp_sub_packer *p, ASS_Image *sharp,
                                  ASS_Image *soft, int k, bool changed,
                                  bool video_color_space, struct sub_bitmaps *out)
{
    if (p->cached_subs_valid && !changed &&
        p->cached_subs.format == SUBBITMAP_LIBASS)
    {
        *out = p->cached_subs;
        return;
    }

    *out = (struct sub_bitmaps){.change_id = 1};
    p->cached_subs_valid = false;

    int count = 0;
    for (int pass = 0; pass < 2; pass++) {
        for (ASS_Image *img = pass ? soft : sharp; img; img = img->next)
            count += img->w && img->h;
    }

    struct sub_bitmaps res = {
        .change_id = changed,
        .format = SUBBITMAP_LIBASS,
        .video_color_space = video_color_space,
    };
    struct nv_split_ref *refs = talloc_array(NULL, struct nv_split_ref, MPMAX(count, 1));
    struct sub_bitmap *tmp = talloc_array(refs, struct sub_bitmap, MPMAX(count, 1));
    int n = 0;
    for (int pass = 0; pass < 2; pass++) {
        int s = pass ? k : 1;
        for (ASS_Image *img = pass ? soft : sharp; img; img = img->next) {
            if (!img->w || !img->h)
                continue;
            tmp[n] = (struct sub_bitmap){
                .bitmap = img->bitmap,
                .stride = img->stride,
                .libass.color = img->color,
                .w = img->w, .h = img->h,
                .dw = img->w * s, .dh = img->h * s,
                .x = img->dst_x * s, .y = img->dst_y * s,
                .id = image_id(img),
            };
            refs[n] = (struct nv_split_ref){ass_nv_image_key(img), n};
            n++;
        }
    }
    qsort(refs, n, sizeof(refs[0]), nv_split_cmp);

    MP_TARRAY_GROW(p, p->cached_parts, n);
    for (int i = 0; i < n; i++)
        p->cached_parts[i] = tmp[refs[i].idx];
    res.parts = p->cached_parts;
    res.num_parts = n;
    talloc_free(refs);

    if (!pack_libass(p, &res))
        return;

    *out = res;
    p->cached_subs = res;
    p->cached_subs.change_id = 0;
    p->cached_subs_valid = true;
}
#endif

#ifdef ASS_NV_SPLIT
void mp_sub_packer_pack_nv(struct mp_sub_packer *p, const struct nv_part *parts,
                           int num_parts, bool changed, bool video_color_space,
                           struct sub_bitmaps *out)
{
    if (p->cached_subs_valid && !changed &&
        p->cached_subs.format == SUBBITMAP_LIBASS)
    {
        *out = p->cached_subs;
        return;
    }

    *out = (struct sub_bitmaps){.change_id = 1};
    p->cached_subs_valid = false;

    MP_TARRAY_GROW(p, p->cached_parts, num_parts);
    for (int i = 0; i < num_parts; i++) {
        const struct nv_part *s = &parts[i];
        p->cached_parts[i] = (struct sub_bitmap){
            .bitmap = (void *)s->bitmap,
            .stride = s->stride,
            .libass.color = s->color,
            .w = s->w, .h = s->h,
            .dw = s->dw, .dh = s->dh,
            .x = s->x, .y = s->y,
        };
    }
    struct sub_bitmaps res = {
        .change_id = changed,
        .format = SUBBITMAP_LIBASS,
        .video_color_space = video_color_space,
        .parts = p->cached_parts,
        .num_parts = num_parts,
    };

    if (!pack_libass(p, &res))
        return;

    *out = res;
    p->cached_subs = res;
    p->cached_subs.change_id = 0;
    p->cached_subs_valid = true;
}
#endif

#if HAVE_ASS_PICTURES
void mp_sub_packer_pack_pictures(struct mp_sub_packer *p, ASS_Picture *pictures,
                                 ASS_Image *images, bool changed, bool video_color_space,
                                 struct sub_bitmaps *out)
{
    if (p->cached_subs_valid && !changed && p->cached_subs.format == SUBBITMAP_BGRA) {
        *out = p->cached_subs;
        return;
    }

    *out = (struct sub_bitmaps){.change_id = 1};
    p->cached_subs_valid = false;

    int num = 0;
    for (ASS_Picture *pic = pictures; pic && num < MP_SUB_BB_LIST_MAX / 2; pic = pic->next) {
        p->rgba_imgs[num++] = (struct sub_bitmap){
            .bitmap = (void *)pic->pixels, .stride = pic->stride * 4,
            .w = pic->w, .h = pic->h,
            .x = pic->dst_x, .y = pic->dst_y, .dw = pic->dst_w, .dh = pic->dst_h,
        };
    }

    struct sub_bitmaps res = {
        .change_id = 1,
        .format = SUBBITMAP_LIBASS,
        .parts = p->cached_parts,
        .video_color_space = video_color_space,
    };
    add_images(p, &res, images);
    if (!pack_rgba(p, &res, num))
        return;

    *out = res;
    p->cached_subs = res;
    p->cached_subs.change_id = 0;
    p->cached_subs_valid = true;
}
#endif

#if HAVE_SUBRANDR
// Pack the images in `res` into a BGRA8 atlas and populate `res->parts`
// with instances of the images as described by `pass`.
static bool pack_subrandr(struct mp_sub_packer *p, struct sub_bitmaps *res,
                          struct sbr_instanced_raster_pass *pass)
{
    if (!pack(p, res, IMGFMT_BGRA))
        return false;

    int padding = p->packer->padding;
    sbr_bgra8 *base = (sbr_bgra8 *)res->packed->planes[0];
    int byte_stride = res->packed->stride[0];
    int pixel_stride = byte_stride / 4;
    struct sbr_output_instance *instances = sbr_instanced_raster_pass_get_instances(pass);

    for (int n = 0; n < res->num_parts; n++) {
        struct sub_bitmap *b = &res->parts[n];
        sbr_output_image_rasterize_into(b->subrandr.image, pass, b->src_x, b->src_y,
                                        base, res->packed_w, res->packed_h, pixel_stride);

        void *pdata = base + b->src_y * pixel_stride + b->src_x;
        fill_padding_4(pdata, b->w, b->h, byte_stride, padding);
        b->bitmap = pdata;
    }

    res->parts = NULL;
    res->num_parts = 0;
    res->format = SUBBITMAP_BGRA;
    for (struct sbr_output_instance *instance = instances; instance; instance = instance->next) {
        if (!instance->base->user_data)
            continue;

        MP_TARRAY_GROW(p, p->cached_parts, res->num_parts);
        res->parts = p->cached_parts;
        struct sub_bitmap *inst_b = &res->parts[res->num_parts];
        struct sub_bitmap *image_b = &p->cached_subrandr_images[(size_t)instance->base->user_data - 1];

        *inst_b = (struct sub_bitmap){
            .x = instance->dst_x,      .y = instance->dst_y,
            .dw = instance->dst_width, .dh = instance->dst_height,
            .w = instance->src_width,  .h = instance->src_height,
            .src_x = image_b->src_x + instance->src_off_x,
            .src_y = image_b->src_y + instance->src_off_y,
            .bitmap = (sbr_bgra8 *)image_b->bitmap
                      + pixel_stride * instance->src_off_y + instance->src_off_x,
            .stride = byte_stride,
        };
        res->num_parts++;
    }

    return true;
}

// Pack the images in `pass` into a single image, make `out` point to it,
// and populate `out->parts` to correctly describe all instances in `pass`.
void mp_sub_packer_pack_sbr(struct mp_sub_packer *p, sbr_instanced_raster_pass *pass,
                            struct sub_bitmaps *out)
{
    *out = (struct sub_bitmaps){.change_id = 1};
    p->cached_subs_valid = false;

    struct sub_bitmaps res = {
        .change_id = (unsigned)p->cached_subs.change_id + 1,
        .format = SUBBITMAP_SUBRANDR,
        .parts = p->cached_parts,
        .video_color_space = false,
    };

    struct sbr_output_instance *instances = sbr_instanced_raster_pass_get_instances(pass);
    for (struct sbr_output_instance *instance = instances; instance; instance = instance->next) {
        // If `user_data` is non-null then this base image was already appended.
        if (instance->base->user_data)
            continue;

        MP_TARRAY_GROW(p, p->cached_subrandr_images, res.num_parts);
        res.parts = p->cached_subrandr_images;
        struct sub_bitmap *b = &res.parts[res.num_parts];
        b->subrandr.image = instance->base;
        b->w = instance->base->width, b->h = instance->base->height;
        // Store the index of the `sub_bitmap` for this output image into `user_data`.
        // This index is incremented by one to differentiate index `0` from an absent index.
        // Will be read in `pack_subrandr` after packing to determine where each image
        // was actually packed to in the atlas.
        instance->base->user_data = (void *)(uintptr_t)(res.num_parts + 1);
        res.num_parts++;
    }

    if (!pack_subrandr(p, &res, pass))
        return;

    *out = res;
    p->cached_subs = res;
    p->cached_subs_valid = true;
}

const struct sub_bitmaps *mp_sub_packer_get_cached(struct mp_sub_packer *p) {
    if (p->cached_subs_valid)
        return &p->cached_subs;
    return NULL;
}
#endif
