/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Luca Bonaldo */
/* Engine tests. Usage: core_test [seconds for the threaded test] [corpus files...] */
#include "../core/xr_core.h"
#include "../core/xr_ahead.h"
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include "../third_party/zstd/zdict.h"

static volatile LONG64 g_live;      /* bytes allocated and not freed */
static volatile LONG g_fail_blocks; /* nonzero: block allocations fail */

void *xr_big_alloc(size_t n) { void *p = _aligned_malloc(n, 64); if (p) { memset(p, 0, n); InterlockedAdd64(&g_live, (LONG64)n); } return p; }
void xr_big_free(void *p, size_t n) { InterlockedAdd64(&g_live, -(LONG64)n); _aligned_free(p); }
void *xr_block_alloc(void)
{
    void *p = g_fail_blocks ? NULL : _aligned_malloc(XR_BLOCK, 4096);
    if (p) { memset(p, 0xCD, XR_BLOCK); InterlockedAdd64(&g_live, XR_BLOCK); }
    return p;
}
void xr_block_free(void *p) { InterlockedAdd64(&g_live, -(LONG64)XR_BLOCK); _aligned_free(p); }
void xr_panic(const char *why, uint64_t a, uint64_t b)
{
    printf("PANIC %s %llu %llu\n", why, a, b); fflush(stdout); _exit(3);
}

#define CHECK(x) do { if (!(x)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); fflush(stdout); _exit(1); } } while (0)

static uint64_t rnd(uint64_t *s) { uint64_t x = *s; x ^= x << 13; x ^= x >> 7; x ^= x << 17; return *s = x; }

/* Page contents are a pure function of the seed, so they can be re-created. */
static void gen(uint8_t *p, uint64_t seed)
{
    uint64_t s = seed * 0x9E3779B97F4A7C15ull + 1, i, kind = seed % 8;
    uint64_t *q = (uint64_t *)p;
    if (!s) s = 1;
    rnd(&s); rnd(&s);
    if (kind == 0) { for (i = 0; i < 512; i++) q[i] = rnd(&s); return; }          /* random */
    if (kind == 1) { uint64_t v = seed & 8 ? 0 : rnd(&s); for (i = 0; i < 512; i++) q[i] = v; return; } /* fill */
    for (i = 0; i < 512; i++) {                                                  /* mixed */
        uint64_t r = rnd(&s);
        q[i] = (r & 15) < kind ? r >> 40 : (r & 16 ? 0 : 0x00007FF600000000ull + (r >> 48 << 4));
    }
}

static void t_basic(void)
{
    LONG64 base = g_live;
    xr_store *z; xr_worker *w = xr_worker_create(1);
    static uint8_t a[4096], b[4096];
    uint64_t i; xr_stats st;
    CHECK(w); CHECK(xr_create(&z, 20000, 0, 1 << 20) == XR_OK);
    CHECK(xr_load_page(z, w, 5, b) == XR_OK); memset(a, 0, 4096); CHECK(!memcmp(a, b, 4096));
    CHECK(xr_load_page(z, w, 20000, b) == XR_RANGE);
    CHECK(xr_discard(z, 19999, 2) == XR_RANGE);
    for (i = 0; i < 20000; i++) { gen(a, i); CHECK(xr_store_page(z, w, i, a) == XR_OK); }
    for (i = 0; i < 20000; i++) { gen(a, i); CHECK(xr_load_page(z, w, i, b) == XR_OK); CHECK(!memcmp(a, b, 4096)); }
    CHECK(xr_test_check(z));
    xr_get_stats(z, &st);
    printf("basic: zstd %lld raw %lld fill %lld, payload %lld KB in %lld KB\n", st.pages_zstd, st.pages_raw, st.pages_fill, st.compr_bytes >> 10, st.mem_bytes >> 10);
    CHECK(st.pages_zstd > 10000 && st.pages_raw >= 2000 && st.pages_fill >= 2000);

    /* sparse discards, then compaction must give memory back and keep data */
    for (i = 0; i < 20000; i++) if (i % 5) CHECK(xr_discard(z, i, 1) == XR_OK);
    { int64_t before; xr_get_stats(z, &st); before = st.mem_bytes; xr_compact(z); xr_get_stats(z, &st);
      printf("compact: %lld KB -> %lld KB\n", before >> 10, st.mem_bytes >> 10); CHECK(st.mem_bytes < before * 2 / 3); }
    CHECK(xr_test_check(z));
    for (i = 0; i < 20000; i++) { gen(a, i); if (i % 5) memset(a, 0, 4096); CHECK(xr_load_page(z, w, i, b) == XR_OK); CHECK(!memcmp(a, b, 4096)); }
    CHECK(xr_discard(z, 0, 20000) == XR_OK);
    xr_get_stats(z, &st);
    CHECK(st.mem_bytes == st.reserve_bytes && !st.compr_bytes && !st.pages_zstd && !st.pages_raw && !st.pages_fill);
    xr_destroy(z); xr_worker_destroy(w); CHECK(g_live == base);
}

/* Pages stored before and after the dictionary, together. */
static void t_dict(void)
{
    LONG64 base = g_live;
    xr_store *z; xr_worker *w = xr_worker_create(1), *w2 = xr_worker_create(1);
    static uint8_t a[4096], b[4096], dict[16384], junk[4096];
    static uint8_t train[2048 * 4096];
    static size_t sizes[2048];
    uint64_t i; size_t n; xr_stats s0, s1;
    for (i = 0; i < 2048; i++) { gen(train + i * 4096, i * 8 + 3 + i % 5); sizes[i] = 4096; }
    n = ZDICT_trainFromBuffer(dict, sizeof dict, train, sizes, 2048);
    CHECK(!ZDICT_isError(n));
    CHECK(w && w2); CHECK(xr_create(&z, 20000, 0, 1 << 20) == XR_OK);
    for (i = 0; i < 10000; i++) { gen(a, i); CHECK(xr_store_page(z, w, i, a) == XR_OK); }
    memset(junk, 'x', sizeof junk);
    CHECK(xr_set_dict(z, 1, junk, sizeof junk) != XR_OK);       /* not a dictionary */
    CHECK(xr_set_dict(z, 1, dict, 100) != XR_OK);
    CHECK(xr_set_dict(z, 1, dict, 60000) != XR_OK);
    for (i = 0; i < 64; i++) junk[i] = dict[i];
    CHECK(xr_set_dict(z, 1, junk, sizeof junk) != XR_OK);       /* damaged */
    CHECK(xr_set_dict(z, 1, dict, (uint32_t)n) == XR_OK);
    CHECK(xr_set_dict(z, 1, dict, (uint32_t)n) != XR_OK);       /* only once */
    xr_get_stats(z, &s0);
    for (i = 10000; i < 20000; i++) { gen(a, i); CHECK(xr_store_page(z, i & 1 ? w : w2, i, a) == XR_OK); }
    xr_get_stats(z, &s1);
    CHECK(s1.pages_raw - s0.pages_raw < 1400);                  /* only the random ones */
    printf("dictionary of %zu bytes: payload %lld KB without, %lld KB with\n", n, s0.compr_bytes >> 10, (s1.compr_bytes - s0.compr_bytes) >> 10);
    for (i = 0; i < 20000; i++) { gen(a, i); CHECK(xr_load_page(z, i % 3 ? w : w2, i, b) == XR_OK); CHECK(!memcmp(a, b, 4096)); }
    for (i = 0; i < 20000; i++) if (i % 5) CHECK(xr_discard(z, i, 1) == XR_OK);
    xr_compact(z);
    CHECK(xr_test_check(z));
    for (i = 0; i < 20000; i += 5) { gen(a, i); CHECK(xr_load_page(z, w, i, b) == XR_OK); CHECK(!memcmp(a, b, 4096)); }
    for (i = 10005; i < 11000; i += 5) if (i % 8 > 1) { CHECK(xr_test_flip(z, i, 77)); CHECK(xr_load_page(z, w, i, b) == XR_CORRUPT); }
    CHECK(xr_discard(z, 0, 20000) == XR_OK);
    xr_get_stats(z, &s1);
    CHECK(!s1.compr_bytes && !s1.pages_zstd && s1.mem_bytes == s1.reserve_bytes);
    xr_destroy(z); xr_worker_destroy(w); xr_worker_destroy(w2); CHECK(g_live == base);
}

static void t_nomem(void)
{
    xr_store *z; xr_worker *w = xr_worker_create(1);
    static uint8_t a[4096], b[4096];
    uint64_t i, ok = 0;
    /* limit: a refused store keeps the old contents */
    CHECK(xr_create(&z, 4096, 4 << 20, 1 << 20) == XR_OK);
    for (i = 0; i < 4096; i++) { gen(a, i * 8 + 2); CHECK(xr_store_page(z, w, i, a) == (XR_OK) || i > 100); }
    for (i = 0; i < 4096; i++) {
        int before, after;
        before = xr_load_page(z, w, i, b); CHECK(before == XR_OK); memcpy(a, b, 4096);
        { static uint8_t r[4096]; gen(r, i * 8); after = xr_store_page(z, w, i, r);
          CHECK(xr_load_page(z, w, i, b) == XR_OK); CHECK(!memcmp(b, after == XR_OK ? r : a, 4096)); ok += after == XR_OK; }
    }
    CHECK(ok < 4096); CHECK(xr_test_check(z));
    /* freeing pages makes room again, also for a different size class */
    CHECK(xr_discard(z, 0, 2048) == XR_OK); xr_compact(z);
    for (i = 0; i < 128; i++) { gen(a, i * 8); CHECK(xr_store_page(z, w, i, a) == XR_OK); CHECK(xr_load_page(z, w, i, b) == XR_OK); CHECK(!memcmp(a, b, 4096)); }
    CHECK(xr_test_check(z)); xr_destroy(z);
    /* the reserve carries stores while the system has no memory at all */
    CHECK(xr_create(&z, 4096, 0, 4 << 20) == XR_OK);
    g_fail_blocks = 1;
    for (i = 0; i < 1024; i++) { gen(a, i * 8); CHECK(xr_store_page(z, w, i, a) == XR_OK); }
    gen(a, 0); CHECK(xr_store_page(z, w, 2000, a) == XR_NOMEM); CHECK(!xr_refill(z));
    g_fail_blocks = 0; CHECK(xr_refill(z)); CHECK(xr_store_page(z, w, 2000, a) == XR_OK);
    CHECK(xr_test_check(z)); xr_destroy(z); xr_worker_destroy(w);
    printf("nomem: ok\n");
}

static void t_corrupt(void)
{
    xr_store *z; xr_worker *w = xr_worker_create(1);
    static uint8_t a[4096], b[4096], keep[4096];
    uint64_t i, s = 77, caught = 0, harmless = 0;
    CHECK(xr_create(&z, 256, 0, 0) == XR_OK);
    memset(keep, 0x5A, 4096);
    for (i = 0; i < 200000; i++) {
        uint64_t p = i % 256; int r;
        gen(a, i); CHECK(xr_store_page(z, w, p, a) == XR_OK);
        CHECK(xr_test_flip(z, p, (uint32_t)rnd(&s)));
        memcpy(b, keep, 4096);
        r = xr_load_page(z, w, p, b);
        if (r == XR_CORRUPT) { CHECK(!memcmp(b, keep, 4096)); caught++; }
        else { CHECK(r == XR_OK && !memcmp(a, b, 4096)); harmless++; } /* e.g. an unused header bit */
    }
    printf("corrupt: %llu flips caught, %llu had no effect, 0 wrong data\n", caught, harmless);
    xr_destroy(z); xr_worker_destroy(w);
}

/* Threads share stripes and classes but own separate pages, with a compactor. */
#define TPAGES 60000u
static xr_store *g_z; static volatile LONG g_stop; static volatile LONG64 g_ops;
static DWORD WINAPI hammer(void *arg)
{
    uint64_t id = (uint64_t)(uintptr_t)arg, s = id * 1234567 + 99, i;
    uint64_t *ver = calloc(TPAGES / 8 + 1, 8);
    xr_worker *w = xr_worker_create(1);
    uint8_t *a = _aligned_malloc(8192, 64), *b = a + 4096;
    CHECK(ver && w && a);
    while (!g_stop) {
        for (i = 0; i < 256; i++) {
            uint64_t k = rnd(&s) % (TPAGES / 8), page = k * 8 + id, op = rnd(&s) % 16;
            if (op < 8) { uint64_t v = rnd(&s) | 1; gen(a, v); CHECK(xr_store_page(g_z, w, page, a) == XR_OK); ver[k] = v; }
            else if (op == 8) { CHECK(xr_discard(g_z, page, 1) == XR_OK); ver[k] = 0; }
            else { if (ver[k]) gen(a, ver[k]); else memset(a, 0, 4096);
                   CHECK(xr_load_page(g_z, w, page, b) == XR_OK); CHECK(!memcmp(a, b, 4096)); }
        }
        InterlockedAdd64(&g_ops, 256);
    }
    _aligned_free(a); xr_worker_destroy(w); free(ver);
    return 0;
}
static DWORD WINAPI compactor(void *arg) { (void)arg; while (!g_stop) { xr_compact(g_z); xr_refill(g_z); Sleep(1); } return 0; }

static void t_threads(int seconds)
{
    HANDLE h[9]; int i; xr_stats st;
    CHECK(xr_create(&g_z, TPAGES, 0, 1 << 20) == XR_OK);
    for (i = 0; i < 8; i++) h[i] = CreateThread(0, 0, hammer, (void *)(uintptr_t)i, 0, 0);
    h[8] = CreateThread(0, 0, compactor, 0, 0, 0);
    Sleep(seconds * 1000); g_stop = 1;
    WaitForMultipleObjects(9, h, TRUE, INFINITE);
    CHECK(xr_test_check(g_z)); xr_get_stats(g_z, &st);
    CHECK(!st.err_corrupt && !st.err_nomem);
    printf("threads: %lld ops in %d s, %lld blocks compacted, no wrong data\n", g_ops, seconds, st.compacted);
    xr_destroy(g_z);
}

/* Deepest stack use, found by painting the stack below a call. */
static __declspec(noinline) void paint(void) { volatile uint8_t x[40000]; int i; for (i = 0; i < 40000; i++) x[i] = 0xA7; }
static __declspec(noinline) int depth(void) { volatile uint8_t x[40000]; int i; for (i = 0; i < 40000 && x[i] == 0xA7; i++) {} return 40000 - i; }
static void t_stack(void)
{
#ifndef __SANITIZE_ADDRESS__
    xr_store *z; xr_worker *w = xr_worker_create(1); static uint8_t a[4096], b[4096]; int i, ds = 0, dl = 0, d;
    CHECK(xr_create(&z, 64, 0, 0) == XR_OK);
    for (i = 0; i < 2000; i++) {
        gen(a, i);
        paint(); xr_store_page(z, w, i % 64, a); d = depth(); if (d > ds) ds = d;
        paint(); xr_load_page(z, w, i % 64, b); d = depth(); if (d > dl) dl = d;
    }
    printf("stack: store %d bytes, load %d bytes (kernel stacks are 24 KB)\n", ds, dl);
    CHECK(ds < 12000 && dl < 12000);
    xr_destroy(z); xr_worker_destroy(w);
#endif
}

/* Reading ahead: each page has one owner that writes and reads it, while others
 * decompress it early all the time. A read must never give older contents. */
#define APAGES (2 * XR_AHEAD_PAGES)
#define OWNERS 4
static xr_ahead *g_a;
static volatile LONG64 g_early;

static DWORD WINAPI owner(void *arg)
{
    uint64_t me = (uintptr_t)arg, s = me + 77, seed[APAGES] = { 0 }, n = 0, early = 0;
    xr_worker *w = xr_worker_create(1);
    uint8_t *a = _aligned_malloc(8192, 64), *b = a + 4096;
    CHECK(w && a);
    while (!g_stop) {
        uint64_t r = rnd(&s), p = (r >> 8) % (APAGES / OWNERS) * OWNERS + me;
        if (r % 64 == 0) { CHECK(xr_discard(g_z, p, 1) == XR_OK); xr_ahead_kill(g_a, p, 1); seed[p] = 0; }
        else if (r % 4 == 0) { seed[p] = r | 1; gen(a, seed[p]); CHECK(xr_store_page(g_z, w, p, a) == XR_OK); xr_ahead_kill(g_a, p, 1); }
        else {
            if (xr_ahead_take(g_a, p, b)) early++; else CHECK(xr_load_page(g_z, w, p, b) == XR_OK);
            if (seed[p]) gen(a, seed[p]); else memset(a, 0, 4096);
            CHECK(!memcmp(a, b, 4096));
        }
        n++;
    }
    InterlockedAdd64(&g_ops, n); InterlockedAdd64(&g_early, early);
    xr_worker_destroy(w); _aligned_free(a);
    return 0;
}
static DWORD WINAPI filler(void *arg)
{
    uint64_t s = (uintptr_t)arg + 999;
    xr_worker *w = xr_worker_create(1);
    CHECK(w);
    while (!g_stop) xr_ahead_fill(g_a, w, rnd(&s) % (APAGES + 8));
    xr_worker_destroy(w);
    return 0;
}
static void t_ahead(int seconds)
{
    HANDLE h[OWNERS + 3]; int i; uint64_t from, p; uint32_t n; xr_worker *w = xr_worker_create(1);
    g_stop = 0; g_ops = 0; g_early = 0;
    CHECK(w && xr_create(&g_z, APAGES, 0, 1 << 20) == XR_OK && (g_a = xr_ahead_create(g_z)) != NULL);
    for (i = 0; i < OWNERS + 3; i++) h[i] = CreateThread(0, 0, i < OWNERS ? owner : filler, (void *)(uintptr_t)i, 0, 0);
    Sleep(seconds * 1000); g_stop = 1;
    WaitForMultipleObjects(OWNERS + 3, h, TRUE, INFINITE);
    CHECK(xr_test_check(g_z) && g_early);
    printf("reading ahead: %lld ops, %lld reads were ready early, none were old\n", g_ops, g_early);
    xr_ahead_destroy(g_a);
    /* What starts it: only reads in order. And it stops when that does not pay off. */
    g_a = xr_ahead_create(g_z); CHECK(g_a);
    CHECK(!xr_ahead_note(g_a, 100, 12, &from) && !xr_ahead_note(g_a, 112, 12, &from));
    n = xr_ahead_note(g_a, 124, 12, &from); CHECK(n == XR_AHEAD_WINDOW && from == 136);
    CHECK(!xr_ahead_note(g_a, 136, 12, &from));
    n = xr_ahead_note(g_a, 148, 12, &from); CHECK(n == 24 && from == 200);
    CHECK(!xr_ahead_note(g_a, 1000, 12, &from) && !xr_ahead_note(g_a, 500, 12, &from));
    for (p = n = 0; p < 1000000 && n < 100; p += 12) {
        uint32_t k = xr_ahead_note(g_a, 5000 + p, 12, &from), j;
        for (j = 0; j < k; j++) xr_ahead_fill(g_a, w, (from + j) % APAGES);
        n = k ? 0 : n + 1;
    }
    CHECK(n == 100);

    xr_ahead_destroy(g_a); xr_destroy(g_z); xr_worker_destroy(w);
}

static void bench(const char *path)
{
    FILE *f = fopen(path, "rb"); long n; uint8_t *d, *o; uint64_t p, pages; xr_store *z; int lvl;
    LARGE_INTEGER t0, t1, t2, fr;
    if (!f) { printf("bench: cannot open %s\n", path); return; }
    fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
    if (n > 256 << 20) n = 256 << 20;
    pages = n / 4096; if (!pages) { fclose(f); return; }
    d = malloc(n); o = _aligned_malloc(4096, 64); CHECK(d && o && fread(d, 1, n, f) == (size_t)n); fclose(f);
    QueryPerformanceFrequency(&fr);
    for (lvl = 1; lvl <= 3; lvl += 2) {
        xr_worker *w = xr_worker_create(lvl); xr_stats st;
        CHECK(w && xr_create(&z, pages, 0, 0) == XR_OK);
        QueryPerformanceCounter(&t0);
        for (p = 0; p < pages; p++) CHECK(xr_store_page(z, w, p, d + p * 4096) == XR_OK);
        QueryPerformanceCounter(&t1);
        for (p = 0; p < pages; p++) { CHECK(xr_load_page(z, w, p, o) == XR_OK); CHECK(!memcmp(o, d + p * 4096, 4096)); }
        QueryPerformanceCounter(&t2);
        xr_get_stats(z, &st);
        printf("bench L%d %s: %.0f MB, ratio %.2f (payload only %.2f), store %.2f us, load %.2f us\n", lvl, strrchr(path, '\\') ? strrchr(path, '\\') + 1 : path,
               n / 1048576.0, (double)pages * 4096 / (st.mem_bytes ? st.mem_bytes : 1), (double)pages * 4096 / (st.compr_bytes ? st.compr_bytes : 1),
               (t1.QuadPart - t0.QuadPart) * 1e6 / fr.QuadPart / pages, (t2.QuadPart - t1.QuadPart) * 1e6 / fr.QuadPart / pages);
        xr_destroy(z); xr_worker_destroy(w);
    }
    free(d); _aligned_free(o);
}

static void t_drop(void)
{
    static uint8_t a[4096], b[4096]; xr_store *z; xr_worker *w; xr_stats st; uint32_t i, s;
    CHECK(xr_create(&z, 4000, 0, 1 << 20) == XR_OK); w = xr_worker_create(1); CHECK(w);
    for (i = 0; i < 3000; i++) { gen(a, i + 1); CHECK(xr_store_page(z, w, i, a) == XR_OK); }
    s = xr_scan_begin(z);
    for (i = 0; i < 3000; i += 3) { gen(a, i + 9000); CHECK(xr_store_page(z, w, i, a) == XR_OK); } /* reused */
    for (i = 0; i < 4000; i++) CHECK(xr_drop(z, s, i) == (i < 3000 && i % 3 != 0));
    CHECK(!xr_drop(z, s, 1) && !xr_drop(z, s, 4000));
    for (i = 0; i < 4000; i++) {
        int r = xr_load_page(z, w, i, b);
        if (i < 3000 && i % 3) { CHECK(r == XR_DROPPED); continue; }
        CHECK(r == XR_OK);
        if (i < 3000) gen(a, i + 9000); else memset(a, 0, 4096);
        CHECK(!memcmp(a, b, 4096));
    }
    xr_get_stats(z, &st);
    CHECK(st.dropped == 2000 && st.dropped_reads == 2000 && !st.err_corrupt && xr_test_check(z));
    gen(a, 5); CHECK(xr_store_page(z, w, 1, a) == XR_OK && xr_load_page(z, w, 1, b) == XR_OK && !memcmp(a, b, 4096));
    CHECK(xr_discard(z, 0, 4000) == XR_OK && xr_load_page(z, w, 2, b) == XR_OK);
    s = xr_scan_begin(z); xr_scan_begin(z);
    CHECK(xr_store_page(z, w, 7, a) == XR_OK && !xr_drop(z, s, 7));    /* an old scan drops nothing */
    xr_worker_destroy(w); xr_destroy(z); printf("drop: ok\n");
}

/* The way Windows uses a pagefile: take a free page, write it, read it back,
 * free it without telling anyone. Meanwhile another thread drops free pages. */
#define DPAGES 20000u
static uint8_t g_used[DPAGES]; static SRWLOCK g_used_lock = SRWLOCK_INIT; static volatile LONG64 g_scans;
static DWORD WINAPI pager(void *arg)
{
    uint64_t s = 0x1234567 + (uintptr_t)arg * 7919; xr_worker *w = xr_worker_create(1);
    static __declspec(thread) uint8_t a[4096], b[4096]; uint32_t page[64], i, n; uint64_t seed[64];
    CHECK(w);
    while (!g_stop) {
        n = 1 + rnd(&s) % 64;
        AcquireSRWLockExclusive(&g_used_lock);
        for (i = 0; i < n; i++) { do page[i] = rnd(&s) % DPAGES; while (g_used[page[i]]); g_used[page[i]] = 1; }
        ReleaseSRWLockExclusive(&g_used_lock);
        for (i = 0; i < n; i++) { seed[i] = rnd(&s); gen(a, seed[i]); CHECK(xr_store_page(g_z, w, page[i], a) == XR_OK); }
        for (i = 0; i < n; i++) { gen(a, seed[i]); CHECK(xr_load_page(g_z, w, page[i], b) == XR_OK && !memcmp(a, b, 4096)); }
        AcquireSRWLockExclusive(&g_used_lock);
        for (i = 0; i < n; i++) g_used[page[i]] = 0;
        ReleaseSRWLockExclusive(&g_used_lock);
        InterlockedAdd64(&g_ops, n);
    }
    xr_worker_destroy(w); return 0;
}
static DWORD WINAPI dropper(void *arg)
{
    static uint8_t map[DPAGES]; uint32_t i, s; (void)arg;
    while (!g_stop) {
        s = xr_scan_begin(g_z);
        AcquireSRWLockExclusive(&g_used_lock); memcpy(map, g_used, DPAGES); ReleaseSRWLockExclusive(&g_used_lock);
        for (i = 0; i < DPAGES; i++) if (!map[i]) xr_drop(g_z, s, i);
        g_scans++;
    }
    return 0;
}
static void t_drop_threads(int seconds)
{
    HANDLE h[8]; int i; xr_stats st;
    g_stop = 0; g_ops = 0;
    CHECK(xr_create(&g_z, DPAGES, 0, 1 << 20) == XR_OK);
    for (i = 0; i < 6; i++) h[i] = CreateThread(0, 0, pager, (void *)(uintptr_t)i, 0, 0);
    h[6] = CreateThread(0, 0, dropper, 0, 0, 0); h[7] = CreateThread(0, 0, compactor, 0, 0, 0);
    Sleep(seconds * 1000); g_stop = 1;
    WaitForMultipleObjects(8, h, TRUE, INFINITE);
    xr_get_stats(g_z, &st);
    CHECK(xr_test_check(g_z) && st.dropped && !st.dropped_reads && !st.err_corrupt);
    printf("drop while in use: %lld pages, %lld scans, %lld dropped, none in use\n", g_ops, g_scans, st.dropped);
    xr_destroy(g_z);
}

int main(int argc, char **argv)
{
    int i;
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc == 3 && !strcmp(argv[1], "drop")) { t_drop(); t_drop_threads(atoi(argv[2])); CHECK(g_live == 0); printf("ALL PASSED\n"); return 0; }
    if (argc == 2 && !strcmp(argv[1], "dict")) { t_dict(); printf("ALL PASSED\n"); return 0; }
    if (argc == 3 && !strcmp(argv[1], "ahead")) { t_ahead(atoi(argv[2])); printf("ALL PASSED\n"); return 0; }
    if (argc >= 3 && !strcmp(argv[1], "bench")) { for (i = 2; i < argc; i++) bench(argv[i]); return 0; }
    t_ahead(argc > 1 ? atoi(argv[1]) : 5);
    t_basic(); t_dict(); t_nomem(); t_corrupt(); t_stack(); t_drop(); t_threads(argc > 1 ? atoi(argv[1]) : 5); t_drop_threads(argc > 1 ? atoi(argv[1]) : 5);
    for (i = 2; i < argc; i++) bench(argv[i]);
    CHECK(g_live == 0);
    printf("ALL PASSED\n");
    return 0;
}
