/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Luca Bonaldo */
/* Reading ahead: pages that are likely to be read next are decompressed early,
 * on another processor, into a small cache.
 *
 *   xr_ahead_take    a read: 1 if the page was there (it is then gone from here)
 *   xr_ahead_kill    after every store or discard of pages, before it is reported
 *                    as done; without this, old contents could be read
 *   xr_ahead_note    tells of a read, and says which pages to fill, if any
 *   xr_ahead_fill    decompresses one page into the cache
 * All can be called at the same time, from any thread, at DISPATCH_LEVEL too. */
#ifndef XR_AHEAD_H
#define XR_AHEAD_H
#include "xr_core.h"

#define XR_AHEAD_PAGES 1024u        /* 4 MB */
#define XR_AHEAD_WINDOW 64u         /* how far ahead of a reader */

typedef struct xr_ahead xr_ahead;
typedef struct { int64_t filled, hits, pauses; } xr_ahead_stats;

xr_ahead *xr_ahead_create(xr_store *z);
void xr_ahead_destroy(xr_ahead *a);
int xr_ahead_take(xr_ahead *a, uint64_t page, void *dst);
void xr_ahead_kill(xr_ahead *a, uint64_t page, uint64_t count);
uint32_t xr_ahead_note(xr_ahead *a, uint64_t page, uint32_t count, uint64_t *from);
void xr_ahead_fill(xr_ahead *a, xr_worker *w, uint64_t page);
void xr_ahead_get_stats(xr_ahead *a, xr_ahead_stats *s);
#endif
