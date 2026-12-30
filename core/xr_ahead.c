/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Luca Bonaldo */
#include "xr_ahead.h"

/* What a place holds, and for which page: page << 3 | state. */
enum { EMPTY, FILLING, READY, TAKING, SPOILED /* being filled with what is old by now */ };
#define TAG(page, state) ((LONG64)((page) << 3 | (state)))

#define STREAMS 8u
typedef struct { uint64_t next, filled; uint32_t length, used; } stream;

struct xr_ahead {
    xr_store *z;
    volatile LONG64 tag[XR_AHEAD_PAGES];
    xr_lock_t lock;                 /* for what follows */
    stream s[STREAMS];
    uint32_t clock, rest;
    int64_t filled0, hits0;
    volatile LONG64 filled, hits, pauses;
    __declspec(align(64)) uint8_t data[XR_AHEAD_PAGES][XR_PAGE];
};

xr_ahead *xr_ahead_create(xr_store *z)
{
    xr_ahead *a = (xr_ahead *)xr_big_alloc(sizeof *a);
    uint32_t i;
    if (!a) return NULL;
    memset(a, 0, sizeof *a);
    a->z = z;
    xr_lock_init(&a->lock);
    for (i = 0; i < STREAMS; i++) a->s[i].next = ~0ull;
    return a;
}
void xr_ahead_destroy(xr_ahead *a) { if (a) xr_big_free(a, sizeof *a); }

static int swap(volatile LONG64 *t, LONG64 from, LONG64 to) { return InterlockedCompareExchange64(t, to, from) == from; }

int xr_ahead_take(xr_ahead *a, uint64_t page, void *dst)
{
    uint32_t i = (uint32_t)(page % XR_AHEAD_PAGES);
    if (!swap(&a->tag[i], TAG(page, READY), TAG(page, TAKING))) return 0;
    memcpy(dst, a->data[i], XR_PAGE);
    InterlockedExchange64(&a->tag[i], EMPTY);   /* pages are rarely read twice */
    InterlockedIncrement64(&a->hits);
    return 1;
}

/* The store has the new contents already. A fill that began before that has
 * published its tag before it read the store, so it is seen here; one that
 * begins later reads the new contents. The barrier keeps it that way. */
void xr_ahead_kill(xr_ahead *a, uint64_t page, uint64_t count)
{
    uint64_t k, n = count < XR_AHEAD_PAGES ? count : XR_AHEAD_PAGES;
    MemoryBarrier();
    for (k = 0; k < n; k++) {
        volatile LONG64 *t = &a->tag[(page + k) % XR_AHEAD_PAGES];
        for (;;) {
            LONG64 v = *t;
            uint64_t p = (uint64_t)v >> 3;
            uint32_t s = (uint32_t)v & 7;
            if (p < page || p - page >= count || (s != READY && s != FILLING)) break;
            if (swap(t, v, s == READY ? EMPTY : TAG(p, SPOILED))) break;
        }
    }
}

void xr_ahead_fill(xr_ahead *a, xr_worker *w, uint64_t page)
{
    uint32_t i = (uint32_t)(page % XR_AHEAD_PAGES);
    LONG64 v = a->tag[i];
    uint32_t s = (uint32_t)v & 7;
    if (s == FILLING || s == TAKING || s == SPOILED || v == TAG(page, READY)) return;
    if (xr_is_dropped(a->z, page) || !swap(&a->tag[i], v, TAG(page, FILLING))) return;
    if (xr_load_page(a->z, w, page, a->data[i]) == XR_OK && swap(&a->tag[i], TAG(page, FILLING), TAG(page, READY))) {
        InterlockedIncrement64(&a->filled);
        return;
    }
    InterlockedExchange64(&a->tag[i], EMPTY);   /* spoiled, or nothing there */
}

/* Returns how many pages to fill, from *from on. Only for reads that go on where
 * an earlier one ended, or shortly after it, for the third time in a row. */
uint32_t xr_ahead_note(xr_ahead *a, uint64_t page, uint32_t count, uint64_t *from)
{
    uint64_t end = page + count, to;
    uint32_t i, best = 0, n = 0;
    xr_irql_t q = xr_lock(&a->lock);
    stream *s = NULL;
    a->clock++;
    for (i = 0; i < STREAMS; i++) {
        if (page >= a->s[i].next && page - a->s[i].next <= 16) { s = &a->s[i]; break; }
        if (a->clock - a->s[i].used > a->clock - a->s[best].used) best = i;
    }
    if (!s) {
        s = &a->s[best];
        s->length = 0;
        s->filled = 0;
    } else if (s->length < 100) s->length++;
    s->next = end;
    s->used = a->clock;
    if (a->rest) {                      /* it did not pay off lately */
        if (!--a->rest) { a->filled0 = a->filled; a->hits0 = a->hits; }
    } else if (a->filled - a->filled0 >= 2048) {
        if (a->hits - a->hits0 < 1024) { a->rest = 4096; a->pauses++; }
        a->filled0 = a->filled;
        a->hits0 = a->hits;
    }
    if (s->length >= 2 && !a->rest) {
        if (s->filled < end) s->filled = end;
        to = end + XR_AHEAD_WINDOW;
        if (to - s->filled >= XR_AHEAD_WINDOW / 4) {    /* in batches */
            *from = s->filled;
            n = (uint32_t)(to - s->filled);
            s->filled = to;
        }
    }
    xr_unlock(&a->lock, q);
    return n;
}

void xr_ahead_get_stats(xr_ahead *a, xr_ahead_stats *s) { s->filled = a->filled; s->hits = a->hits; s->pauses = a->pauses; }
