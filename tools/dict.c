/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Luca Bonaldo */
/* A page is too small for zstd to learn much from. A dictionary tells it in
 * advance what memory usually looks like, which mostly makes it faster. */
#include "swap.h"
#include "dict.h"
#include <tlhelp32.h>
#include <stdlib.h>
#include <zdict.h>

#define SAMPLES 6144u           /* 24 MB for a moment */
#define PER_PROGRAM 96u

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

size_t dict_make(void *out, size_t cap)
{
    BYTE *pages = (BYTE *)VirtualAlloc(NULL, SAMPLES * XR_PAGE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    size_t *sizes = (size_t *)malloc(SAMPLES * sizeof *sizes), r = 0;
    PROCESSENTRY32W e = { sizeof e };
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    unsigned n = 0, i;
    enable_privilege(L"SeDebugPrivilege");
    if (pages && sizes && s != INVALID_HANDLE_VALUE) {
        if (Process32FirstW(s, &e)) do {
            if (n < SAMPLES && e.th32ProcessID != GetCurrentProcessId()) n += sample(e.th32ProcessID, pages + n * XR_PAGE, min(PER_PROGRAM, SAMPLES - n));
        } while (Process32NextW(s, &e));
        for (i = 0; i < n; i++) sizes[i] = XR_PAGE;
        if (n >= 1024) r = ZDICT_trainFromBuffer(out, cap, pages, sizes, n);
        if (ZDICT_isError(r)) r = 0;
    }
    if (s != INVALID_HANDLE_VALUE) CloseHandle(s);
    if (pages) { SecureZeroMemory(pages, SAMPLES * XR_PAGE); VirtualFree(pages, 0, MEM_RELEASE); }
    free(sizes);
    return r;
}
