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

enum { XR_OK = 0, XR_NOMEM = 1, XR_CORRUPT = 2, XR_RANGE = 3 };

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

/* Maintenance, from a background thread. */
int xr_refill(xr_store *z);              /* returns 1 if the reserve is full */
uint64_t xr_compact(xr_store *z);        /* returns the number of blocks released */

void xr_get_stats(xr_store *z, xr_stats *out);

#ifdef XR_TEST
int xr_test_flip(xr_store *z, uint64_t page, uint32_t bit); /* damage stored data */
int xr_test_check(xr_store *z);                             /* full consistency check */
#endif

#endif
