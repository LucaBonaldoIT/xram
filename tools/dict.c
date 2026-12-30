/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Luca Bonaldo */
/* A page is too small for zstd to learn much from. A dictionary tells it in
 * advance what memory usually looks like, which mostly makes it faster. */
#include "swap.h"
#include "dict.h"
#include <tlhelp32.h>
#include <stdlib.h>
#define ZSTD_STATIC_LINKING_ONLY
#include <zstd.h>
#include <zdict.h>
#include <psapi.h>

#define SAMPLES 6144u           /* 24 MB for a moment */
#define LEAST 8u                /* of each program */
#define KEPT 8u                 /* every 8th page is kept for the comparison */

static int is_fill(const BYTE *p) { return !memcmp(p, p + 8, XR_PAGE - 8); }
static int usable(const MEMORY_BASIC_INFORMATION *m) { return m->State == MEM_COMMIT && m->Type == MEM_PRIVATE && !(m->Protect & (PAGE_NOACCESS | PAGE_GUARD)); }

static unsigned sample(DWORD pid, BYTE *out, unsigned most)
{
    HANDLE h = OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_INFORMATION, FALSE, pid);
    MEMORY_BASIC_INFORMATION m;
    BYTE *p;
    size_t total = 0, step, at = 0;
    unsigned n = 0;
    if (!h) return 0;
    for (p = NULL; VirtualQueryEx(h, p, &m, sizeof m) == sizeof m; p = (BYTE *)m.BaseAddress + m.RegionSize) if (usable(&m)) total += m.RegionSize / XR_PAGE;
    step = total / most + 1;
    for (p = NULL; n < most && VirtualQueryEx(h, p, &m, sizeof m) == sizeof m; p = (BYTE *)m.BaseAddress + m.RegionSize) {
        size_t pages = m.RegionSize / XR_PAGE, i;
        SIZE_T r;
        if (!usable(&m)) continue;
        for (i = (step - at % step) % step; i < pages && n < most; i += step)
            if (ReadProcessMemory(h, (BYTE *)m.BaseAddress + i * XR_PAGE, out + n * XR_PAGE, XR_PAGE, &r) && !is_fill(out + n * XR_PAGE)) n++;
        at += pages;
    }
    CloseHandle(h);
    return n;
}

/* Payload that pages compress to with a dictionary; as is, if that is no use. */
static size_t total(const BYTE *pages, unsigned n, const void *dict, size_t dict_n, int level)
{
    static BYTE obj[ZSTD_COMPRESSBOUND(XR_PAGE)];
    ZSTD_CCtx *c = ZSTD_createCCtx();
    ZSTD_CDict *d = dict_n ? ZSTD_createCDict_advanced(dict, dict_n, ZSTD_dlm_byRef, ZSTD_dct_fullDict, ZSTD_getCParams(level, XR_PAGE, dict_n), ZSTD_defaultCMem) : NULL;
    size_t sum = 0;
    unsigned i;
    if (c && (d || !dict_n)) for (i = 0; i < n; i++) {
        size_t r = d ? ZSTD_compress_usingCDict(c, obj, sizeof obj, pages + (size_t)i * XR_PAGE, XR_PAGE, d) : ZSTD_compressCCtx(c, obj, sizeof obj, pages + (size_t)i * XR_PAGE, XR_PAGE, level);
        sum += ZSTD_isError(r) || r > XR_PAGE ? XR_PAGE : r;
    }
    ZSTD_freeCDict(d);
    ZSTD_freeCCtx(c);
    return sum;
}

/* How many pages to take from a program: by how much memory it uses. */
static uint64_t private_bytes(DWORD pid)
{
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    PROCESS_MEMORY_COUNTERS_EX m = { sizeof m };
    if (!h) return 0;
    if (!GetProcessMemoryInfo(h, (PROCESS_MEMORY_COUNTERS *)&m, sizeof m)) m.PrivateUsage = 0;
    CloseHandle(h);
    return m.PrivateUsage;
}

size_t dict_make(void *out, size_t cap, const void *old, size_t old_n, int level, double *gain)
{
    BYTE *pages = (BYTE *)VirtualAlloc(NULL, SAMPLES * XR_PAGE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    size_t *sizes = (size_t *)malloc(SAMPLES * sizeof *sizes), r = 0;
    PROCESSENTRY32W e = { sizeof e };
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    unsigned n = 0, i, k, t;
    uint64_t all = 0;
    enable_privilege(L"SeDebugPrivilege");
    if (pages && sizes && s != INVALID_HANDLE_VALUE) {
        /* xramd's own memory is the compressed data, and nothing to learn from */
        if (Process32FirstW(s, &e)) do if (_wcsicmp(e.szExeFile, L"xramd.exe")) all += private_bytes(e.th32ProcessID); while (Process32NextW(s, &e));
        if (all && Process32FirstW(s, &e)) do {
            if (n < SAMPLES && _wcsicmp(e.szExeFile, L"xramd.exe")) {
                unsigned most = max(LEAST, (unsigned)(private_bytes(e.th32ProcessID) * SAMPLES / all));
                n += sample(e.th32ProcessID, pages + (size_t)n * XR_PAGE, min(most, SAMPLES - n));
            }
        } while (Process32NextW(s, &e));
        /* Move every 8th page to the end, to compare on. */
        for (t = n, k = 0; k < t; k += KEPT) {
            BYTE x[XR_PAGE];
            if (--t <= k) break;
            memcpy(x, pages + (size_t)k * XR_PAGE, XR_PAGE);
            memcpy(pages + (size_t)k * XR_PAGE, pages + (size_t)t * XR_PAGE, XR_PAGE);
            memcpy(pages + (size_t)t * XR_PAGE, x, XR_PAGE);
        }
        for (i = 0; i < t; i++) sizes[i] = XR_PAGE;
        if (t >= 1024) r = ZDICT_trainFromBuffer(out, cap, pages, sizes, t);
        if (ZDICT_isError(r)) r = 0;
        if (r && gain) {
            size_t before = total(pages + (size_t)t * XR_PAGE, n - t, old, old ? old_n : 0, level), after = total(pages + (size_t)t * XR_PAGE, n - t, out, r, level);
            *gain = before ? 1 - (double)after / before : 0;
        }
    }
    if (s != INVALID_HANDLE_VALUE) CloseHandle(s);
    if (pages) { SecureZeroMemory(pages, SAMPLES * XR_PAGE); VirtualFree(pages, 0, MEM_RELEASE); }
    free(sizes);
    return r;
}
