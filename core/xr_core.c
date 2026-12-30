/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Luca Bonaldo */
/* xram engine. See xr_core.h for the contract.
 *
 * Storage: 64 KiB blocks, each split into equal slots of one size class.
 * Compressed slots start with a 4-byte owner (page number), which lets the
 * compactor find the page table entry. Raw pages use all 4096 bytes, so their
 * owners live in the block descriptor.
 *
 * Lock order: class lock -> stripe lock (try only) ; class lock -> pool lock.
 * Stripe and class locks are never waited for while holding a stripe lock.
 * No lock is held while compressing or decompressing.
 */
#define ZSTD_STATIC_LINKING_ONLY
#include "xr_core.h"
#include "../third_party/zstd/zstd.h"
#include "../third_party/zstd/common/xxhash.h"

#define NONE 0xFFFFFFFFu
#define NOSLOT 0xFFFFu
#define HDR 4u
#define STEP 16u
#define MIN_SLOT 32u
#define MAX_SLOT 3840u                    /* 17 per block */
#define XR_MAX_OBJ (MAX_SLOT - HDR)
#define RAW_SLOTS (XR_BLOCK / XR_PAGE)
#define MAX_CLASSES 128u
#define GROUPS 4u
#define STRIPES 1024u

#define DICTS XR_DICTS
/* ST_ZDICT + n: compressed with dictionary n. */
enum { ST_EMPTY = 0, ST_FILL, ST_ZSTD, ST_RAW, ST_DROPPED, ST_ZDICT };

/* States whose data is in a block. */
static int is_object(uint32_t state) { return state == ST_ZSTD || state == ST_RAW || state >= ST_ZDICT; }

enum { FL_COLD = 1, FL_DONE = 2 };      /* not read since the last look; recompressed already */

typedef struct {
    union {
        struct { uint32_t block; uint16_t slot; uint16_t size; } o;
        uint64_t fill;
    } u;
    uint32_t csum;
    uint8_t state, flags;
    uint16_t scan;              /* low bits of the scan count when written */
} entry_t;

/* Pages keep the dictionary they were compressed with, so one that was replaced
 * stays until no page needs it. users: threads that may be about to use it. */
typedef struct {
    const ZSTD_CDict *c, *strong;       /* for the fast level, and for recompressing */
    const ZSTD_DDict *d;
    void *mem;                          /* NULL: free */
    size_t bytes;
    uint32_t serial;
    volatile LONG users;
    volatile LONG64 pages;
} dict_t;

typedef struct {
    uint8_t *mem;               /* NULL while the descriptor is free */
    uint32_t next, prev;        /* list within the class; next also links free ids */
    uint16_t free_head, used;
    uint8_t cls, group;         /* group == GROUPS: on no list */
    uint32_t raw_owner[RAW_SLOTS];
} block_t;

typedef struct {
    xr_lock_t lock;
    uint32_t size, slots;
    uint32_t head[GROUPS];      /* partial blocks, by fullness */
    uint64_t free_slots;
} class_t;

struct xr_store {
    uint64_t pages, max_blocks, limit_blocks;
    entry_t *table;
    block_t *blocks;
    xr_lock_t stripe[STRIPES];
    class_t cls[MAX_CLASSES];
    volatile LONG scan;
    uint32_t ncls, raw_cls;
    uint8_t size_to_cls[MAX_SLOT / STEP + 1];

    xr_lock_t pool;             /* guards the fields below */
    uint32_t free_id;
    void *reserve;              /* free blocks, linked through their first bytes */
    uint64_t reserve_n, reserve_target, held_blocks;

    size_t table_bytes, blocks_bytes;

    dict_t dict[DICTS];
    volatile LONG dict_now;             /* the one for new pages, or -1 */
    uint32_t dict_serial;
    xr_stats st;
};

struct xr_worker {
    ZSTD_CCtx *cctx;
    ZSTD_DCtx *dctx;
    size_t cbytes, dbytes;
    void *cmem, *dmem;
    uint32_t serial;            /* the dictionary cctx refers to, 0 for none */
    uint32_t strong;            /* compresses with the slower level */
    uint64_t unused;            /* keeps the size a multiple of 16 */
    __declspec(align(16)) uint8_t page[XR_PAGE];
    __declspec(align(16)) uint8_t obj[XR_PAGE];
};

static uint32_t rd32(const void *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static void wr32(void *p, uint32_t v) { memcpy(p, &v, 4); }
static uint16_t rd16(const void *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static void wr16(void *p, uint16_t v) { memcpy(p, &v, 2); }

static uint32_t checksum(const void *data, uint64_t page)
{
    uint64_t h = XXH64(data, XR_PAGE, page);
    return (uint32_t)(h ^ (h >> 32));
}

static xr_lock_t *stripe_of(xr_store *z, uint64_t page) { return &z->stripe[page % STRIPES]; }

/* ---- blocks ------------------------------------------------------------ */

static uint8_t *slot_ptr(xr_store *z, const block_t *b, uint32_t slot)
{
    return b->mem + (size_t)slot * z->cls[b->cls].size;
}

static uint32_t owner_get(xr_store *z, const block_t *b, uint32_t slot)
{
    return b->cls == z->raw_cls ? b->raw_owner[slot] : rd32(slot_ptr(z, b, slot));
}

static void owner_set(xr_store *z, block_t *b, uint32_t slot, uint32_t page)
{
    if (b->cls == z->raw_cls) b->raw_owner[slot] = page;
    else wr32(slot_ptr(z, b, slot), page);
}

/* A free slot holds the index of the next free slot after the owner field. */
static uint8_t *link_ptr(xr_store *z, const block_t *b, uint32_t slot)
{
    return slot_ptr(z, b, slot) + HDR;
}

static uint32_t block_get(xr_store *z)
{
    void *mem = NULL;
    uint32_t id;
    xr_irql_t q = 0;

    (void)q;
    xr_lock_nested(&z->pool);
    id = z->free_id;
    if (id != NONE) {
        if (z->reserve) {
            mem = z->reserve;
            memcpy(&z->reserve, mem, sizeof(void *));
            z->reserve_n--;
        } else if (!z->limit_blocks || z->held_blocks < z->limit_blocks) {
            mem = xr_block_alloc();
            if (mem) z->held_blocks++;
        }
        if (mem) {
            z->free_id = z->blocks[id].next;
            z->blocks[id].mem = (uint8_t *)mem;
        }
    }
    xr_unlock_nested(&z->pool);
    return mem ? id : NONE;
}

static void block_put(xr_store *z, uint32_t id)
{
    block_t *b = &z->blocks[id];
    void *mem = b->mem;

    xr_lock_nested(&z->pool);
    b->mem = NULL;
    b->next = z->free_id;
    z->free_id = id;
    if (z->reserve_n < z->reserve_target) {
        memcpy(mem, &z->reserve, sizeof(void *));
        z->reserve = mem;
        z->reserve_n++;
        mem = NULL;
    } else {
        z->held_blocks--;
    }
    xr_unlock_nested(&z->pool);
    if (mem) xr_block_free(mem);
}

static void list_remove(xr_store *z, class_t *c, uint32_t id)
{
    block_t *b = &z->blocks[id];
    if (b->group >= GROUPS) return;
    if (b->prev != NONE) z->blocks[b->prev].next = b->next;
    else c->head[b->group] = b->next;
    if (b->next != NONE) z->blocks[b->next].prev = b->prev;
    b->group = GROUPS;
}

static void list_place(xr_store *z, class_t *c, uint32_t id)
{
    block_t *b = &z->blocks[id];
    uint32_t g = b->used == c->slots ? GROUPS : b->used * GROUPS / c->slots;
    if (g == b->group) return;
    list_remove(z, c, id);
    if (g == GROUPS) return;
    b->group = (uint8_t)g;
    b->prev = NONE;
    b->next = c->head[g];
    if (b->next != NONE) z->blocks[b->next].prev = id;
    c->head[g] = id;
}

/* ---- slots (class lock held) ------------------------------------------- */

static int slot_alloc(xr_store *z, uint32_t ci, uint32_t page, uint32_t *id_out, uint32_t *slot_out)
{
    class_t *c = &z->cls[ci];
    uint32_t id = NONE, s;
    int g;
    block_t *b;

    for (g = GROUPS - 1; g >= 0 && id == NONE; g--) id = c->head[g]; /* fullest first */
    if (id == NONE) {
        id = block_get(z);
        if (id == NONE) return 0;
        b = &z->blocks[id];
        b->cls = (uint8_t)ci;
        b->group = GROUPS;
        b->used = 0;
        b->free_head = 0;
        for (s = 0; s < c->slots; s++) {
            owner_set(z, b, s, NONE);
            wr16(link_ptr(z, b, s), (uint16_t)(s + 1 < c->slots ? s + 1 : NOSLOT));
        }
        c->free_slots += c->slots;
    }
    b = &z->blocks[id];
    s = b->free_head;
    if (s >= c->slots || owner_get(z, b, s) != NONE) xr_panic("free list", id, s);
    b->free_head = rd16(link_ptr(z, b, s));
    owner_set(z, b, s, page);
    b->used++;
    c->free_slots--;
    list_place(z, c, id);
    *id_out = id;
    *slot_out = s;
    return 1;
}

static void slot_free(xr_store *z, uint32_t ci, uint32_t id, uint32_t s, uint32_t page, int keep_block)
{
    class_t *c = &z->cls[ci];
    block_t *b = &z->blocks[id];

    if (!b->mem || b->cls != ci || !b->used || owner_get(z, b, s) != page) xr_panic("slot owner", id, s);
    owner_set(z, b, s, NONE);
    wr16(link_ptr(z, b, s), b->free_head);
    b->free_head = (uint16_t)s;
    b->used--;
    c->free_slots++;
    if (keep_block) return; /* the compactor has it off the lists */
    if (b->used) {
        list_place(z, c, id);
    } else {
        list_remove(z, c, id);
        c->free_slots -= c->slots;
        block_put(z, id);
    }
}

/* ---- page table -------------------------------------------------------- */

static uint32_t entry_cls(xr_store *z, const entry_t *e)
{
    return e->state == ST_RAW ? z->raw_cls : z->size_to_cls[(e->u.o.size + HDR + STEP - 1) / STEP];
}

static void entry_count(xr_store *z, const entry_t *e, int64_t d)
{
    switch (e->state) {
    case ST_FILL: xr_add64(&z->st.pages_fill, d); break;
    case ST_RAW:  xr_add64(&z->st.pages_raw, d); xr_add64(&z->st.compr_bytes, d * XR_PAGE); break;
    case ST_EMPTY:
    case ST_DROPPED: break;
    default:
        if (e->state >= ST_ZDICT) xr_add64(&z->dict[e->state - ST_ZDICT].pages, d);
        xr_add64(&z->st.pages_zstd, d);
        xr_add64(&z->st.compr_bytes, d * e->u.o.size);
    }
}

/* ---- dictionaries ------------------------------------------------------ */

/* The current dictionary, safe to use until dict_leave. */
static int dict_enter(xr_store *z)
{
    for (;;) {
        LONG i = InterlockedCompareExchange(&z->dict_now, 0, 0);
        if (i < 0) return -1;
        InterlockedIncrement(&z->dict[i].users);
        if (InterlockedCompareExchange(&z->dict_now, 0, 0) == i) return i;
        InterlockedDecrement(&z->dict[i].users);        /* replaced in the meantime */
    }
}
static void dict_leave(xr_store *z, int i) { if (i >= 0) InterlockedDecrement(&z->dict[i].users); }

/* May dictionary i go? Writers enter only the current one, and count their page
 * before they leave. Readers enter while a page that needs it exists. So: no
 * writer left, then no page left, then no reader left. */
static int dict_unused(xr_store *z, int i)
{
    dict_t *d = &z->dict[i];
    return InterlockedCompareExchange(&z->dict_now, 0, 0) != i && !InterlockedCompareExchange(&d->users, 0, 0) &&
           !InterlockedCompareExchange64(&d->pages, 0, 0) && !InterlockedCompareExchange(&d->users, 0, 0);
}

/* Compress w->page into w->obj. Returns the state, and the size in *n. */
static uint8_t compress(xr_store *z, xr_worker *w, int dict, size_t *n)
{
    uint32_t serial = dict < 0 ? 0 : z->dict[dict].serial;
    if (w->serial != serial) {
        ZSTD_CCtx_refCDict(w->cctx, dict < 0 ? NULL : w->strong && z->dict[dict].strong ? z->dict[dict].strong : z->dict[dict].c);
        w->serial = serial;
    }
    *n = ZSTD_compress2(w->cctx, w->obj, XR_MAX_OBJ, w->page, XR_PAGE);
    if (!ZSTD_isError(*n) && *n) return (uint8_t)(dict < 0 ? ST_ZSTD : ST_ZDICT + dict);
    *n = XR_PAGE;
    return ST_RAW;
}

/* Release what an entry that was just replaced referred to. Until then, the
 * old slot still names this page but the entry no longer points at it; the
 * compactor recognises that and leaves the slot alone. */
static void entry_release(xr_store *z, uint64_t page, const entry_t *old)
{
    entry_count(z, old, -1);
    if (is_object(old->state)) {
        uint32_t ci = entry_cls(z, old);
        xr_irql_t q = xr_lock(&z->cls[ci].lock);
        slot_free(z, ci, old->u.o.block, old->u.o.slot, (uint32_t)page, 0);
        xr_unlock(&z->cls[ci].lock, q);
    }
}

static void entry_replace(xr_store *z, uint64_t page, const entry_t *e)
{
    xr_lock_t *l = stripe_of(z, page);
    xr_irql_t q = xr_lock(l);
    entry_t old = z->table[page];
    z->table[page] = *e;
    z->table[page].scan = (uint16_t)z->scan;    /* read under the lock: see xr_drop */
    xr_unlock(l, q);

    entry_count(z, e, 1);
    entry_release(z, page, &old);
}

/* ---- public: pages ----------------------------------------------------- */

int xr_store_page(xr_store *z, xr_worker *w, uint64_t page, const void *src)
{
    entry_t e;
    uint64_t first;
    uint32_t i, ci, id, slot;
    size_t n;
    const uint8_t *data;
    uint8_t *dst;
    xr_irql_t q;
    int ok, dict;

    if (page >= z->pages) return XR_RANGE;
    xr_add64(&z->st.stores, 1);
    memcpy(w->page, src, XR_PAGE); /* the source may change under us */
    memset(&e, 0, sizeof e);
    e.csum = checksum(w->page, page);

    memcpy(&first, w->page, 8);
    for (i = 8; i < XR_PAGE && !memcmp(w->page + i, &first, 8); i += 8) {}
    if (i == XR_PAGE) {
        e.state = ST_FILL;
        e.u.fill = first;
        entry_replace(z, page, &e);
        return XR_OK;
    }

    dict = dict_enter(z);
    e.state = compress(z, w, dict, &n);
    data = e.state == ST_RAW ? w->page : w->obj;
    xr_add64(&z->st.new_pages, 1);
    xr_add64(&z->st.new_bytes, (int64_t)n);
    e.u.o.size = (uint16_t)n;
    ci = entry_cls(z, &e);

    q = xr_lock(&z->cls[ci].lock);
    ok = slot_alloc(z, ci, (uint32_t)page, &id, &slot);
    xr_unlock(&z->cls[ci].lock, q);
    if (!ok) {
        dict_leave(z, dict);
        xr_add64(&z->st.err_nomem, 1);
        return XR_NOMEM;
    }
    e.u.o.block = id;
    e.u.o.slot = (uint16_t)slot;
    dst = slot_ptr(z, &z->blocks[id], slot);
    if (e.state != ST_RAW) dst += HDR;
    memcpy(dst, data, n);
    entry_replace(z, page, &e);
    dict_leave(z, dict);
    return XR_OK;
}

/* Copy the stored data of an entry out (stripe lock held). Its dictionary, if
 * any, is entered: decompress leaves it. */
static void copy_out(xr_store *z, xr_worker *w, uint64_t page, const entry_t *e)
{
    const block_t *b;
    const uint8_t *p;
    if (!is_object(e->state)) return;
    if (e->u.o.block >= z->max_blocks) xr_panic("entry", page, e->u.o.block);
    b = &z->blocks[e->u.o.block];
    if (!b->mem || b->cls != entry_cls(z, e) || e->u.o.slot >= z->cls[b->cls].slots ||
        owner_get(z, b, e->u.o.slot) != (uint32_t)page)
        xr_panic("entry owner", page, e->u.o.block);
    p = slot_ptr(z, b, e->u.o.slot);
    if (e->state != ST_RAW) memcpy(w->obj, p + HDR, e->u.o.size);
    else memcpy(w->page, p, XR_PAGE);
    if (e->state >= ST_ZDICT) InterlockedIncrement(&z->dict[e->state - ST_ZDICT].users);
}

/* From w->obj into w->page. Returns 0 if the data is damaged. */
static int decompress(xr_store *z, xr_worker *w, uint64_t page, const entry_t *e)
{
    size_t n = XR_PAGE;
    if (e->state == ST_ZSTD) n = ZSTD_decompressDCtx(w->dctx, w->page, XR_PAGE, w->obj, e->u.o.size);
    else if (e->state >= ST_ZDICT) {
        n = ZSTD_decompress_usingDDict(w->dctx, w->page, XR_PAGE, w->obj, e->u.o.size, z->dict[e->state - ST_ZDICT].d);
        dict_leave(z, e->state - ST_ZDICT);
    }
    return n == XR_PAGE && checksum(w->page, page) == e->csum;
}

int xr_recompress(xr_store *z, xr_worker *w, uint64_t page, int retire)
{
    xr_lock_t *l;
    entry_t e, old, *t;
    xr_irql_t q;
    uint32_t ci, id, slot;
    size_t n;
    int dict, had, ok;

    if (page >= z->pages) return 0;
    t = &z->table[page];
    if (!is_object(t->state) || (retire < 0 && (t->flags & FL_DONE))) return 0;
    l = stripe_of(z, page);
    q = xr_lock(l);
    e = *t;
    if (retire < 0 && is_object(e.state) && !(e.flags & FL_COLD)) {     /* first see whether it stays unused */
        t->flags |= FL_COLD;
        xr_unlock(l, q);
        return 0;
    }
    if (!is_object(e.state) || (retire < 0 ? (e.flags & FL_DONE) != 0 : e.state != ST_ZDICT + retire)) { xr_unlock(l, q); return 0; }
    copy_out(z, w, page, &e);
    xr_unlock(l, q);
    if (!decompress(z, w, page, &e)) return 0;          /* whoever reads it gets the error */

    old = e;
    dict = dict_enter(z);
    e.state = compress(z, w, dict, &n);
    e.u.o.size = (uint16_t)n;
    e.flags |= FL_DONE;
    ci = entry_cls(z, &e);
    if (retire < 0 && z->cls[ci].size >= z->cls[entry_cls(z, &old)].size) {
        /* no gain: only remember that it was tried */
        q = xr_lock(l);
        if (!memcmp(t, &old, sizeof old)) t->flags |= FL_DONE;
        xr_unlock(l, q);
        dict_leave(z, dict);
        return 0;
    }
    q = xr_lock(&z->cls[ci].lock);
    ok = slot_alloc(z, ci, (uint32_t)page, &id, &slot);
    xr_unlock(&z->cls[ci].lock, q);
    if (!ok) { dict_leave(z, dict); return 0; }
    e.u.o.block = id;
    e.u.o.slot = (uint16_t)slot;
    memcpy(slot_ptr(z, &z->blocks[id], slot) + (e.state != ST_RAW ? HDR : 0), e.state == ST_RAW ? w->page : w->obj, n);

    /* Only if the page was not written, dropped or moved meanwhile. e.scan is
     * that of the original write, because xr_drop goes by the data's age. */
    q = xr_lock(l);
    had = !memcmp(t, &old, sizeof old);
    if (had) *t = e;
    xr_unlock(l, q);
    if (had) {
        entry_count(z, &e, 1);
        entry_release(z, page, &old);
        xr_add64(&z->st.recompressed, 1);
    } else {
        q = xr_lock(&z->cls[ci].lock);
        slot_free(z, ci, id, slot, (uint32_t)page, 0);
        xr_unlock(&z->cls[ci].lock, q);
    }
    dict_leave(z, dict);
    return had ? (int)old.u.o.size - (int)n : 0;
}

int xr_load_page(xr_store *z, xr_worker *w, uint64_t page, void *dst)
{
    xr_lock_t *l;
    entry_t e;
    xr_irql_t q;
    uint32_t i;

    if (page >= z->pages) return XR_RANGE;
    xr_add64(&z->st.loads, 1);
    l = stripe_of(z, page);
    q = xr_lock(l);
    z->table[page].flags &= ~FL_COLD;
    e = z->table[page];
    copy_out(z, w, page, &e);
    xr_unlock(l, q);

    switch (e.state) {
    case ST_EMPTY:
        memset(dst, 0, XR_PAGE);
        return XR_OK;
    case ST_DROPPED:
        xr_add64(&z->st.dropped_reads, 1);
        return XR_DROPPED;
    case ST_FILL:
        for (i = 0; i < XR_PAGE; i += 8) memcpy(w->page + i, &e.u.fill, 8);
        break;
    default:
        if (e.state >= ST_ZDICT + DICTS) xr_panic("entry state", page, e.state);
    }
    if (!decompress(z, w, page, &e)) {
        xr_add64(&z->st.err_corrupt, 1);
        return XR_CORRUPT;
    }
    memcpy(dst, w->page, XR_PAGE);
    return XR_OK;
}

int xr_discard(xr_store *z, uint64_t page, uint64_t count)
{
    entry_t e;
    if (page > z->pages || count > z->pages - page) return XR_RANGE;
    memset(&e, 0, sizeof e);
    xr_add64(&z->st.discards, count);
    for (; count; count--, page++) entry_replace(z, page, &e);
    return XR_OK;
}

void xr_count_lost(xr_store *z) { xr_add64(&z->st.err_dropped, 1); }

int xr_is_dropped(const xr_store *z, uint64_t page) { return page < z->pages && z->table[page].state == ST_DROPPED; }

uint32_t xr_scan_begin(xr_store *z) { return (uint32_t)InterlockedIncrement(&z->scan); }

/* If the page was reused after the caller saw it free, that write came after
 * xr_scan_begin and carries the new count. Counts wrap at 16 bits, which can
 * only make a stale page wait for the next scan. */
int xr_drop(xr_store *z, uint32_t scan, uint64_t page)
{
    xr_lock_t *l;
    entry_t old;
    xr_irql_t q;

    if (page >= z->pages) return 0;
    if (z->table[page].state == ST_EMPTY || z->table[page].state == ST_DROPPED) return 0;
    l = stripe_of(z, page);
    q = xr_lock(l);
    old = z->table[page];
    if (old.state == ST_EMPTY || old.state == ST_DROPPED || (uint32_t)z->scan != scan || old.scan == (uint16_t)scan) {
        xr_unlock(l, q);
        return 0;
    }
    memset(&z->table[page], 0, sizeof old);
    z->table[page].state = ST_DROPPED;
    xr_unlock(l, q);
    entry_release(z, page, &old);
    xr_add64(&z->st.dropped, 1);
    return 1;
}

/* ---- maintenance ------------------------------------------------------- */

int xr_refill(xr_store *z)
{
    for (;;) {
        void *mem;
        int want;
        xr_irql_t q = xr_lock(&z->pool);
        want = z->reserve_n < z->reserve_target && (!z->limit_blocks || z->held_blocks < z->limit_blocks);
        if (want) z->held_blocks++;
        xr_unlock(&z->pool, q);
        if (!want) return z->reserve_n >= z->reserve_target;

        mem = xr_block_alloc();
        q = xr_lock(&z->pool);
        if (mem) {
            memcpy(mem, &z->reserve, sizeof(void *));
            z->reserve = mem;
            z->reserve_n++;
        } else {
            z->held_blocks--;
        }
        xr_unlock(&z->pool, q);
        if (!mem) return 0;
    }
}

/* Empty one sparse block of a class into the others. Returns 1 if released. */
static int compact_one(xr_store *z, uint32_t ci)
{
    class_t *c = &z->cls[ci];
    uint32_t src = NONE, id, g, s, n;
    int released = 0;
    block_t *b;
    xr_irql_t q = xr_lock(&c->lock);

    if (c->free_slots < c->slots) goto out;
    for (g = 0; g < GROUPS && src == NONE; g++)
        for (id = c->head[g], n = 0; id != NONE && n < 16; id = z->blocks[id].next, n++)
            if (src == NONE || z->blocks[id].used < z->blocks[src].used) src = id;
    if (src == NONE) goto out;
    b = &z->blocks[src];
    list_remove(z, c, src);

    for (s = 0; s < c->slots && b->used; s++) {
        uint32_t page = owner_get(z, b, s), nid, ns;
        xr_lock_t *l;
        entry_t *e;
        if (page == NONE) continue;
        l = stripe_of(z, page);
        if (!xr_trylock_nested(l)) continue;
        e = &z->table[page];
        if ((is_object(e->state)) && e->u.o.block == src && e->u.o.slot == s) {
            /* Room elsewhere is certain: free_slots >= slots, and the class is locked. */
            if (!slot_alloc(z, ci, page, &nid, &ns)) xr_panic("compact", src, s);
            memcpy(slot_ptr(z, &z->blocks[nid], ns), slot_ptr(z, b, s), c->size);
            e->u.o.block = nid;
            e->u.o.slot = (uint16_t)ns;
            slot_free(z, ci, src, s, page, 1);
        }
        xr_unlock_nested(l);
    }
    if (b->used) {
        list_place(z, c, src);
    } else {
        c->free_slots -= c->slots;
        block_put(z, src);
        released = 1;
    }
out:
    xr_unlock(&c->lock, q);
    return released;
}

uint64_t xr_compact(xr_store *z)
{
    uint64_t total = 0;
    uint32_t ci;
    for (ci = 0; ci < z->ncls; ci++)
        while (compact_one(z, ci)) total++;
    xr_add64(&z->st.compacted, total);
    return total;
}

void xr_get_stats(xr_store *z, xr_stats *out)
{
    xr_irql_t q;
    *out = z->st;
    out->disk_pages = (int64_t)z->pages;
    out->limit_bytes = (int64_t)(z->limit_blocks * XR_BLOCK);
    out->meta_bytes = (int64_t)(z->table_bytes + z->blocks_bytes + sizeof *z);
    q = xr_lock(&z->pool);
    out->mem_bytes = (int64_t)(z->held_blocks * XR_BLOCK);
    out->reserve_bytes = (int64_t)(z->reserve_n * XR_BLOCK);
    xr_unlock(&z->pool, q);
}

/* ---- setup ------------------------------------------------------------- */

static void class_add(xr_store *z, uint32_t size)
{
    class_t *c = &z->cls[z->ncls++];
    uint32_t g;
    xr_lock_init(&c->lock);
    c->size = size;
    c->slots = XR_BLOCK / size;
    for (g = 0; g < GROUPS; g++) c->head[g] = NONE;
}

int xr_create(xr_store **out, uint64_t pages, uint64_t limit_bytes, uint64_t reserve_bytes)
{
    xr_store *z;
    uint32_t i, size;

    *out = NULL;
    if (!pages || pages >= NONE) return XR_RANGE;
    z = (xr_store *)xr_big_alloc(sizeof *z);
    if (!z) return XR_NOMEM;
    z->pages = pages;
    z->dict_now = -1;
    /* Enough for every page stored raw, plus 25% for partly filled blocks. */
    z->max_blocks = pages / RAW_SLOTS * 5 / 4 + 1024;
    z->limit_blocks = limit_bytes / XR_BLOCK;
    if (limit_bytes && !z->limit_blocks) z->limit_blocks = 1;
    z->reserve_target = reserve_bytes / XR_BLOCK;
    if (z->limit_blocks && z->reserve_target > z->limit_blocks) z->reserve_target = z->limit_blocks;
    z->table_bytes = (size_t)pages * sizeof(entry_t);
    z->blocks_bytes = (size_t)z->max_blocks * sizeof(block_t);
    xr_lock_init(&z->pool);
    for (i = 0; i < STRIPES; i++) xr_lock_init(&z->stripe[i]);

    /* Sizes that give the same number of slots per block share a class. */
    for (size = MIN_SLOT; size <= MAX_SLOT; size += STEP) {
        if (size < MAX_SLOT && XR_BLOCK / (size + STEP) == XR_BLOCK / size) continue;
        if (z->ncls >= MAX_CLASSES - 1) xr_panic("classes", size, 0);
        class_add(z, size);
    }
    for (i = 0, size = 0; size <= MAX_SLOT; size += STEP) {
        if (size > z->cls[i].size) i++;
        z->size_to_cls[size / STEP] = (uint8_t)i;
    }
    z->raw_cls = z->ncls;
    class_add(z, XR_PAGE);

    z->table = (entry_t *)xr_big_alloc(z->table_bytes);
    z->blocks = (block_t *)xr_big_alloc(z->blocks_bytes);
    if (!z->table || !z->blocks) { xr_destroy(z); return XR_NOMEM; }
    for (i = 0; i < z->max_blocks; i++) z->blocks[i].next = i + 1 < z->max_blocks ? i + 1 : NONE;
    z->free_id = 0;
    if (!xr_refill(z)) { xr_destroy(z); return XR_NOMEM; }
    *out = z;
    return XR_OK;
}

/* Try the dictionary on a page before anything relies on it. */
static int dict_works(xr_worker *w, const ZSTD_CDict *c, const ZSTD_DDict *d, const uint8_t *dict, size_t n)
{
    size_t i, k;
    for (i = 0; i < XR_PAGE; i++) w->page[i] = dict[(i * 7) % n];
    if (ZSTD_isError(ZSTD_CCtx_refCDict(w->cctx, c))) return 0;
    k = ZSTD_compress2(w->cctx, w->obj, XR_MAX_OBJ, w->page, XR_PAGE);
    if (ZSTD_isError(k)) return 0;
    memset(w->page, 0, XR_PAGE);
    if (ZSTD_decompress_usingDDict(w->dctx, w->page, XR_PAGE, w->obj, k, d) != XR_PAGE) return 0;
    for (i = 0; i < XR_PAGE; i++) if (w->page[i] != dict[(i * 7) % n]) return 0;
    return 1;
}

int xr_set_dict(xr_store *z, int level, int strong, const void *dict, uint32_t n)
{
    ZSTD_compressionParameters cp = ZSTD_getCParams(level, XR_PAGE, n), sp = ZSTD_getCParams(strong ? strong : level, XR_PAGE, n);
    size_t cb = ZSTD_estimateCDictSize_advanced(n, cp, ZSTD_dlm_byRef), db = ZSTD_estimateDDictSize(n, ZSTD_dlm_byRef), copy = (n + 63) & ~63u;
    size_t sb = strong ? ZSTD_estimateCDictSize_advanced(n, sp, ZSTD_dlm_byRef) : 0;
    dict_t t = { 0 };
    xr_worker *w;
    uint8_t *m;
    int ok, i;
    /* A raw buffer would be accepted as well, but bring next to nothing. */
    if (n < 1024 || n > XR_MAX_DICT || ZSTD_getDictID_fromDict(dict, n) == 0) return XR_RANGE;
    xr_dicts(z);
    for (i = 0; i < DICTS && z->dict[i].mem; i++) {}
    if (i == DICTS) return XR_BUSY;
    cb = (cb + 63) & ~(size_t)63;
    sb = (sb + 63) & ~(size_t)63;
    t.bytes = copy + cb + sb + db;
    t.mem = m = (uint8_t *)xr_big_alloc(t.bytes);
    if (!m) return XR_NOMEM;
    memcpy(m, dict, n);
    t.c = ZSTD_initStaticCDict(m + copy, cb, m, n, ZSTD_dlm_byRef, ZSTD_dct_fullDict, cp);
    if (strong) t.strong = ZSTD_initStaticCDict(m + copy + cb, sb, m, n, ZSTD_dlm_byRef, ZSTD_dct_fullDict, sp);
    t.d = ZSTD_initStaticDDict(m + copy + cb + sb, db, m, n, ZSTD_dlm_byRef, ZSTD_dct_fullDict);
    w = xr_worker_create(level);
    ok = t.c && t.d && w && dict_works(w, t.c, t.d, m, n);
    if (w) xr_worker_destroy(w);
    if (ok && strong) {
        w = xr_worker_create(strong);
        ok = t.strong && w && dict_works(w, t.strong, t.d, m, n);
        if (w) xr_worker_destroy(w);
    }
    if (!ok) { xr_big_free(m, t.bytes); return XR_CORRUPT; }
    t.serial = ++z->dict_serial;
    z->dict[i] = t;
    InterlockedExchange(&z->dict_now, i);
    return XR_OK;
}

int xr_dicts(xr_store *z)
{
    int i, n = 0;
    for (i = 0; i < DICTS; i++) {
        dict_t *d = &z->dict[i];
        if (!d->mem) continue;
        if (dict_unused(z, i)) { xr_big_free(d->mem, d->bytes); memset(d, 0, sizeof *d); }
        else n++;
    }
    return n;
}

int xr_oldest_dict(const xr_store *z)
{
    int i, best = -1;
    for (i = 0; i < DICTS; i++)
        if (z->dict[i].mem && i != z->dict_now && (best < 0 || z->dict[i].serial < z->dict[best].serial)) best = i;
    return best;
}

void xr_destroy(xr_store *z)
{
    uint64_t i;
    if (!z) return;
    if (z->blocks) {
        for (i = 0; i < z->max_blocks; i++)
            if (z->blocks[i].mem) xr_block_free(z->blocks[i].mem);
        xr_big_free(z->blocks, z->blocks_bytes);
    }
    while (z->reserve) {
        void *mem = z->reserve;
        memcpy(&z->reserve, mem, sizeof(void *));
        xr_block_free(mem);
    }
    for (i = 0; i < DICTS; i++) if (z->dict[i].mem) xr_big_free(z->dict[i].mem, z->dict[i].bytes);
    if (z->table) xr_big_free(z->table, z->table_bytes);
    xr_big_free(z, sizeof *z);
}

xr_worker *xr_worker_create(int level)
{
    ZSTD_compressionParameters cp = ZSTD_getCParams(level, XR_PAGE, 0);
    xr_worker *w = (xr_worker *)xr_big_alloc(sizeof *w);
    size_t r;
    if (!w) return NULL;
    w->cbytes = ZSTD_estimateCCtxSize_usingCParams(cp);
    {   /* with a dictionary, zstd picks larger tables */
        size_t n = ZSTD_estimateCCtxSize_usingCParams(ZSTD_getCParams(level, XR_PAGE, XR_MAX_DICT));
        if (n > w->cbytes) w->cbytes = n;
    }
    w->dbytes = ZSTD_estimateDCtxSize();
    w->cmem = xr_big_alloc(w->cbytes);
    w->dmem = xr_big_alloc(w->dbytes);
    if (!w->cmem || !w->dmem) goto fail;
    w->cctx = ZSTD_initStaticCCtx(w->cmem, w->cbytes);
    w->dctx = ZSTD_initStaticDCtx(w->dmem, w->dbytes);
    if (!w->cctx || !w->dctx) goto fail;
    r = ZSTD_CCtx_setCParams(w->cctx, cp);
    if (ZSTD_isError(r)) goto fail;
    /* We know the size and keep our own checksum: use the smallest frame. */
    if (ZSTD_isError(ZSTD_CCtx_setParameter(w->cctx, ZSTD_c_format, ZSTD_f_zstd1_magicless)) ||
        ZSTD_isError(ZSTD_CCtx_setParameter(w->cctx, ZSTD_c_contentSizeFlag, 0)) ||
        ZSTD_isError(ZSTD_CCtx_setParameter(w->cctx, ZSTD_c_checksumFlag, 0)) ||
        ZSTD_isError(ZSTD_CCtx_setParameter(w->cctx, ZSTD_c_dictIDFlag, 0)) ||
        ZSTD_isError(ZSTD_DCtx_setParameter(w->dctx, ZSTD_d_format, ZSTD_f_zstd1_magicless)))
        goto fail;
    /* A context that is too small would silently store everything raw. */
    memset(w->page, 0, XR_PAGE);
    r = ZSTD_compress2(w->cctx, w->obj, XR_MAX_OBJ, w->page, XR_PAGE);
    if (ZSTD_isError(r)) goto fail;
    return w;
fail:
    xr_worker_destroy(w);
    return NULL;
}

void xr_worker_strong(xr_worker *w) { w->strong = 1; }

void xr_worker_destroy(xr_worker *w)
{
    if (!w) return;
    if (w->cmem) xr_big_free(w->cmem, w->cbytes);
    if (w->dmem) xr_big_free(w->dmem, w->dbytes);
    xr_big_free(w, sizeof *w);
}

#ifdef XR_TEST
int xr_test_flip(xr_store *z, uint64_t page, uint32_t bit)
{
    entry_t *e = &z->table[page];
    uint8_t *p;
    if (e->state == ST_FILL) { e->u.fill ^= 1ull << (bit % 64); return 1; }
    if (!is_object(e->state)) return 0;
    p = slot_ptr(z, &z->blocks[e->u.o.block], e->u.o.slot) + (e->state != ST_RAW ? HDR : 0);
    bit %= e->u.o.size * 8u;
    p[bit / 8] ^= (uint8_t)(1u << (bit % 8));
    return 1;
}

/* Only valid while no other thread uses the store. */
int xr_test_check(xr_store *z)
{
    uint64_t i, used = 0, live = 0, held = 0, freeslots = 0, clsfree = 0;
    uint32_t s;
    for (i = 0; i < z->pages; i++) {
        const entry_t *e = &z->table[i];
        if (!is_object(e->state)) continue;
        live++;
        if (owner_get(z, &z->blocks[e->u.o.block], e->u.o.slot) != (uint32_t)i) return 0;
    }
    for (i = 0; i < z->max_blocks; i++) {
        const block_t *b = &z->blocks[i];
        uint32_t n = 0;
        if (!b->mem) continue;
        held++;
        for (s = 0; s < z->cls[b->cls].slots; s++) n += owner_get(z, b, s) != NONE;
        if (n != b->used || !n) return 0;
        used += n;
        freeslots += z->cls[b->cls].slots - n;
    }
    for (i = 0; i < z->ncls; i++) clsfree += z->cls[i].free_slots;
    clsfree += z->cls[z->raw_cls].free_slots * (z->raw_cls >= z->ncls);
    return used == live && held + z->reserve_n == z->held_blocks && freeslots == clsfree;
}
#endif
