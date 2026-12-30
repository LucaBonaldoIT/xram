/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Luca Bonaldo */
/* How well does the memory of real programs compress, and how fast? Samples the
 * private memory of all running processes (run as administrator) and compares
 * zstd settings. Nothing is written to disk. */
#include <windows.h>
#include <tlhelp32.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define ZSTD_STATIC_LINKING_ONLY
#include "zstd.h"
#include "zdict.h"

#define PAGE 4096u
#define GROUP 16u               /* neighbouring pages sampled together */
#define MAX_PAGES (96u << 10)

static BYTE *g_page;
static DWORD *g_proc;           /* process of each group */
static size_t g_n;
static size_t g_fill, g_seen;

static double seconds(void) { LARGE_INTEGER f, c; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c); return (double)c.QuadPart / f.QuadPart; }

static int is_fill(const BYTE *p) { return !memcmp(p, p + 8, PAGE - 8); }

static void sample(DWORD pid, size_t most)
{
    HANDLE h = OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_INFORMATION, FALSE, pid);
    MEMORY_BASIC_INFORMATION m;
    BYTE *p = NULL;
    size_t total = 0, step, at = 0, got = 0;
    if (!h) return;
    for (; VirtualQueryEx(h, p, &m, sizeof m) == sizeof m; p = (BYTE *)m.BaseAddress + m.RegionSize)
        if (m.State == MEM_COMMIT && m.Type == MEM_PRIVATE && !(m.Protect & (PAGE_NOACCESS | PAGE_GUARD))) total += m.RegionSize / (PAGE * GROUP);
    step = total / most + 1;
    for (p = NULL; VirtualQueryEx(h, p, &m, sizeof m) == sizeof m; p = (BYTE *)m.BaseAddress + m.RegionSize) {
        SIZE_T o, r;
        if (m.State != MEM_COMMIT || m.Type != MEM_PRIVATE || (m.Protect & (PAGE_NOACCESS | PAGE_GUARD))) continue;
        for (o = 0; o + PAGE * GROUP <= m.RegionSize; o += PAGE * GROUP) {
            unsigned i, fill = 0;
            if (at++ % step || g_n + GROUP > MAX_PAGES || got >= most) continue;
            if (!ReadProcessMemory(h, (BYTE *)m.BaseAddress + o, g_page + g_n * PAGE, PAGE * GROUP, &r)) continue;
            for (i = 0; i < GROUP; i++) fill += is_fill(g_page + (g_n + i) * PAGE);
            g_seen += GROUP;
            g_fill += fill;
            if (fill) continue;         /* those cost nothing */
            g_proc[g_n / GROUP] = pid;
            g_n += GROUP;
            got++;
        }
    }
    CloseHandle(h);
}

/* xram stores objects in 32-byte size steps; more than 3/4 of a page is kept as is. */
static size_t cost(size_t c, size_t raw) { c = (c + 4 + 31) & ~(size_t)31; return c > raw / 4 * 3 + 256 ? raw : c; }

static void test(const char *name, int level, unsigned group, const void *dict, size_t dict_n, size_t from)
{
    ZSTD_CCtx *c = ZSTD_createCCtx();
    ZSTD_DCtx *d = ZSTD_createDCtx();
    static BYTE out[ZSTD_COMPRESSBOUND(PAGE * GROUP)], back[PAGE * GROUP];
    size_t raw = PAGE * group, i, sum = 0, n = 0, incompressible = 0;
    double tc = 0, td = 0, t;
    ZSTD_CDict *cd = NULL;
    ZSTD_DDict *dd = NULL;
    ZSTD_compressionParameters cp = ZSTD_getCParams(level, raw, dict_n);
    ZSTD_CCtx_setCParams(c, cp);
    ZSTD_CCtx_setParameter(c, ZSTD_c_format, ZSTD_f_zstd1_magicless);
    ZSTD_CCtx_setParameter(c, ZSTD_c_contentSizeFlag, 0);
    ZSTD_CCtx_setParameter(c, ZSTD_c_dictIDFlag, 0);
    ZSTD_DCtx_setParameter(d, ZSTD_d_format, ZSTD_f_zstd1_magicless);
    if (dict) {
        cd = ZSTD_createCDict_advanced(dict, dict_n, ZSTD_dlm_byRef, ZSTD_dct_auto, cp, ZSTD_defaultCMem);
        dd = ZSTD_createDDict(dict, dict_n);
        ZSTD_CCtx_refCDict(c, cd);
        ZSTD_DCtx_refDDict(d, dd);
    }
    for (i = from; i + group <= g_n; i += group) {
        size_t z, k;
        t = seconds();
        z = ZSTD_compress2(c, out, sizeof out, g_page + i * PAGE, raw);
        tc += seconds() - t;
        if (ZSTD_isError(z)) { printf("%s: %s\n", name, ZSTD_getErrorName(z)); return; }
        k = cost(z, raw);
        sum += k;
        n += raw;
        if (k == raw) { incompressible++; continue; }
        t = seconds();
        k = ZSTD_decompressDCtx(d, back, raw, out, z);
        td += seconds() - t;
        if (k != raw || memcmp(back, g_page + i * PAGE, raw)) { printf("%s: WRONG DATA\n", name); return; }
    }
    printf("%-26s ratio %.2f  incompressible %4.1f%%  compress %5.0f MB/s  decompress %5.0f MB/s (%.1f us per read)\n", name, (double)n / sum,
           100.0 * incompressible * raw / n, n / 1e6 / tc, (n - incompressible * raw) / 1e6 / td, td * 1e6 / (n / raw - incompressible));
    ZSTD_freeCCtx(c); ZSTD_freeDCtx(d); ZSTD_freeCDict(cd); ZSTD_freeDDict(dd);
}

static int by_hash(const void *a, const void *b) { uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b; return x < y ? -1 : x > y; }

/* Pages with the same contents as another one, in the same or another program. */
static void duplicates(void)
{
    uint64_t *h = (uint64_t *)malloc(g_n * sizeof *h);
    size_t i, k, same = 0;
    for (i = 0; i < g_n; i++) { const uint64_t *p = (const uint64_t *)(g_page + i * PAGE); h[i] = 14695981039346656037ull; for (k = 0; k < PAGE / 8; k++) h[i] = (h[i] ^ p[k]) * 1099511628211ull, h[i] ^= h[i] >> 29; }
    qsort(h, g_n, sizeof *h, by_hash);
    for (i = 1; i < g_n; i++) same += h[i] == h[i - 1];
    printf("identical to another sampled page: %.1f%% (a lower limit: only a part of memory is sampled)\n", 100.0 * same / g_n);
    free(h);
}

/* What is worth doing with memory that has been out for a while? Trains on every
 * second group and measures on the others, as a dictionary renewed while the
 * same programs run; "early" is trained on the first processes only. */
static void ideas(void)
{
    BYTE *all = g_page, *a = (BYTE *)VirtualAlloc(NULL, g_n * PAGE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE), *b;
    size_t n = g_n, half = n / GROUP / 2 * GROUP, early, i, d, d2, cap = 64 << 10, *sizes = (size_t *)malloc(n * sizeof *sizes), train;
    void *renewed = malloc(cap), *first = malloc(cap), *big = malloc(110 << 10);
    if (!a || !sizes || !renewed || !first || !big) return;
    b = a + half * PAGE;
    for (i = 0; i < half; i++) {
        size_t g = i / GROUP * 2 * GROUP + i % GROUP;
        memcpy(a + i * PAGE, all + g * PAGE, PAGE);
        memcpy(b + i * PAGE, all + (g + GROUP) * PAGE, PAGE);
    }
    for (i = 0; i < n; i++) sizes[i] = PAGE;
    for (early = GROUP; early < n / 4; early += GROUP) {}
    train = min(half, 16384);
    /* spread over all of the training half */
    { BYTE *t = (BYTE *)VirtualAlloc(NULL, train * PAGE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE); if (!t) return;
      for (i = 0; i < train; i++) memcpy(t + i * PAGE, a + i * half / train * PAGE, PAGE);
      d = ZDICT_trainFromBuffer(renewed, 16 << 10, t, sizes, (unsigned)train);
      d2 = ZDICT_trainFromBuffer(big, 110 << 10, t, sizes, (unsigned)train);
      VirtualFree(t, 0, MEM_RELEASE); }
    i = ZDICT_trainFromBuffer(first, 16 << 10, all, sizes, (unsigned)min(early, 6144));
    if (ZDICT_isError(d) || ZDICT_isError(d2) || ZDICT_isError(i)) { printf("training failed\n"); return; }
    printf("early: %zu pages of the first processes; renewed: %zu pages of all\n", (size_t)min(early, 6144), train);
    g_page = b; g_n = min(half, 24576);
    test("1, none", 1, 1, NULL, 0, 0);
    test("1, early 16 KB", 1, 1, first, i, 0);
    test("1, renewed 16 KB", 1, 1, renewed, d, 0);
    test("1, renewed 110 KB", 1, 1, big, d2, 0);
    test("3, renewed 16 KB", 3, 1, renewed, d, 0);
    test("3, renewed 110 KB", 3, 1, big, d2, 0);
    test("1, 16 KB pieces", 1, 4, renewed, d, 0);
    test("3, 16 KB pieces, 110 KB", 3, 4, big, d2, 0);
    test("1, 64 KB pieces", 1, 16, renewed, d, 0);
    test("3, 64 KB pieces, 110 KB", 3, 16, big, d2, 0);
    g_n = min(half, 8192);
    test("(fewer pages) 1, renewed", 1, 1, renewed, d, 0);
    test("9, renewed 110 KB", 9, 1, big, d2, 0);
    test("15, renewed 110 KB", 15, 1, big, d2, 0);
    test("9, 64 KB pieces, 110 KB", 9, 16, big, d2, 0);
    g_page = all; g_n = n;
}

int main(int argc, char **argv)
{
    HANDLE s, t;
    TOKEN_PRIVILEGES p = { 1 };
    PROCESSENTRY32 e = { sizeof e };
    size_t most = argc > 1 ? strtoull(argv[1], NULL, 10) : 400, half, i, k;
    size_t *sizes, dn[3] = { 16 << 10, 64 << 10, 110 << 10 };
    int levels[] = { -5, -3, -1, 1, 2, 3, 6, 9, 15 };
    char name[64];
    g_page = (BYTE *)VirtualAlloc(NULL, (size_t)MAX_PAGES * PAGE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    g_proc = (DWORD *)calloc(MAX_PAGES, sizeof *g_proc);
    if (!g_page || !g_proc) return 1;
    OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &t);
    p.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    LookupPrivilegeValueA(NULL, "SeDebugPrivilege", &p.Privileges[0].Luid);
    AdjustTokenPrivileges(t, FALSE, &p, 0, NULL, NULL);
    if (argc > 1 && !most) {        /* a file made by "xramtest sample", so that builds can be compared */
        FILE *f = fopen(argv[1], "rb");
        BYTE *b = g_page;
        if (!f) return 1;
        while (g_n < MAX_PAGES && fread(b, PAGE, 1, f) == 1) {
            g_seen++;
            if (is_fill(b)) { g_fill++; continue; }
            if (g_n % GROUP == 0) g_proc[g_n / GROUP] = (DWORD)(g_seen / 120);
            g_n++;
            b += PAGE;
        }
        fclose(f);
        g_n -= g_n % GROUP;
        s = INVALID_HANDLE_VALUE;
    } else s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (Process32First(s, &e)) do if (e.th32ProcessID != GetCurrentProcessId()) sample(e.th32ProcessID, most); while (Process32Next(s, &e));
    /* Train on one half of the processes, measure on the other. */
    half = g_n / 2 / GROUP * GROUP;
    while (half < g_n && half && g_proc[half / GROUP] == g_proc[half / GROUP - 1]) half += GROUP;
    printf("%zu pages, %.0f%% of all sampled are filled with one value\n", g_n, 100.0 * g_fill / (g_seen ? g_seen : 1));
    if (argc > 2 && !strcmp(argv[2], "ideas")) { if (g_n < 16384) return 1; duplicates(); ideas(); return 0; }
    if (half < 1024 || g_n - half < 1024) return 1;
    for (i = 0; i < ARRAYSIZE(levels); i++) { sprintf(name, "level %d", levels[i]); test(name, levels[i], 1, NULL, 0, half); }
    test("level 1, 8 KB", 1, 2, NULL, 0, half);
    test("level 1, 16 KB", 1, 4, NULL, 0, half);
    test("level 3, 16 KB", 3, 4, NULL, 0, half);
    sizes = (size_t *)malloc(half * sizeof *sizes);
    for (i = 0; i < half; i++) sizes[i] = PAGE;
    for (k = 0; k < 3; k++) {
        void *dict = malloc(dn[k]);
        size_t train = min(half, 16384), n = ZDICT_trainFromBuffer(dict, dn[k], g_page + (half - train) * PAGE, sizes, (unsigned)train);
        if (ZDICT_isError(n)) { printf("dictionary: %s\n", ZDICT_getErrorName(n)); continue; }
        sprintf(name, "level 1, %zu KB dictionary", dn[k] >> 10); test(name, 1, 1, dict, n, half);
        sprintf(name, "level 3, %zu KB dictionary", dn[k] >> 10); test(name, 3, 1, dict, n, half);
        sprintf(name, "level -1, %zu KB dictionary", dn[k] >> 10); test(name, -1, 1, dict, n, half);
    }
    return 0;
}
