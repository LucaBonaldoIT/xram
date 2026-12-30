/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Luca Bonaldo */
/* xram engine: an array of 4 KiB pages held zstd-compressed in RAM.
 *
 * - Pages made of one repeated 64-bit value take no storage.
 * - Pages that do not compress below XR_MAX_OBJ are stored raw.
 * - Every load is checked against a checksum seeded with the page number.
 * - A store that fails leaves the previous contents of the page in place.
 */
#ifndef XR_CORE_H
#define XR_CORE_H

#include "xr_port.h"

#define XR_PAGE 4096u
#define XR_BLOCK 65536u

enum { XR_OK = 0, XR_NOMEM = 1, XR_CORRUPT = 2, XR_RANGE = 3, XR_DROPPED = 4, XR_BUSY = 5 };

typedef struct xr_store xr_store;
typedef struct xr_worker xr_worker;

/* Shared with user mode through an ioctl: fixed-width fields only. */
typedef struct {
    int64_t disk_pages;
    int64_t limit_bytes;    /* 0 = no limit, as in zram */
    int64_t mem_bytes;      /* RAM held in blocks, including the reserve */
    int64_t meta_bytes;     /* page table and block descriptors */
    int64_t reserve_bytes;  /* free blocks held ready */
    int64_t pages_zstd;
    int64_t pages_raw;
    int64_t pages_fill;
    int64_t compr_bytes;    /* payload bytes, before rounding to slots */
    int64_t loads;
    int64_t stores;
    int64_t discards;
    int64_t compacted;      /* blocks released by compaction */
    int64_t err_nomem;
    int64_t err_corrupt;
    int64_t dropped;        /* stale pages released by xr_drop */
    int64_t dropped_reads;
    int64_t err_dropped;    /* those that were in use: must stay 0 */
    int64_t new_pages;      /* compressed since the start, and their size: what */
    int64_t new_bytes;      /*   new data compresses to, unlike the totals above */
    int64_t recompressed;
} xr_stats;

/* limit_bytes 0 = unlimited. reserve_bytes is allocated up front. */
int xr_create(xr_store **out, uint64_t pages, uint64_t limit_bytes, uint64_t reserve_bytes);
void xr_destroy(xr_store *z);

/* One worker per thread; holds the zstd contexts, so that storing a page
 * never needs to allocate working memory. */
xr_worker *xr_worker_create(int level);
void xr_worker_destroy(xr_worker *w);

int xr_store_page(xr_store *z, xr_worker *w, uint64_t page, const void *src);
int xr_load_page(xr_store *z, xr_worker *w, uint64_t page, void *dst);
int xr_discard(xr_store *z, uint64_t page, uint64_t count);

/* From now on, compress with this zstd dictionary (made by ZDICT). Pages stored
 * before stay as they are, and keep theirs. strong: level for xr_recompress, or
 * 0. XR_BUSY: all places are taken by dictionaries that pages still need. Only
 * one thread at a time may call this and the next two. */
#define XR_MAX_DICT 32768u
#define XR_DICTS 8
int xr_set_dict(xr_store *z, int level, int strong, const void *dict, uint32_t n);
int xr_dicts(xr_store *z);                      /* frees unused ones; how many are left */
int xr_oldest_dict(const xr_store *z);          /* number of the oldest replaced one, or -1 */

/* Compress a stored page again, with the current dictionary and the worker's
 * level. retire < 0: if it was not read between two calls, and once at most;
 * otherwise: if it still uses that dictionary. Returns the bytes saved. */
int xr_recompress(xr_store *z, xr_worker *w, uint64_t page, int retire);
void xr_worker_strong(xr_worker *w);            /* use the dictionary's strong level */

/* Releasing pages whose owner no longer needs them, but never said so:
 *   scan = xr_scan_begin(z);
 *   ... find out which pages are free ...
 *   xr_drop(z, scan, page);     for each of those
 * A page written after xr_scan_begin is left alone, because it may have been
 * put to use again since. Reading a dropped page gives XR_DROPPED, so that the
 * caller can tell a harmless read from the loss of a page in use. */
uint32_t xr_scan_begin(xr_store *z);
int xr_drop(xr_store *z, uint32_t scan, uint64_t page); /* returns 1 if dropped */
int xr_is_dropped(const xr_store *z, uint64_t page);

void xr_count_lost(xr_store *z);        /* a dropped page turned out to be in use */

/* Maintenance, from a background thread. */
int xr_refill(xr_store *z);              /* returns 1 if the reserve is full */
uint64_t xr_compact(xr_store *z);        /* returns the number of blocks released */

void xr_get_stats(xr_store *z, xr_stats *out);

#ifdef XR_TEST
int xr_test_flip(xr_store *z, uint64_t page, uint32_t bit); /* damage stored data */
int xr_test_check(xr_store *z);                             /* full consistency check */
#endif

#endif
