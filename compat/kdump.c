/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Luca Bonaldo */
#include "kdump.h"
#include <sddl.h>
#include "../tools/symbols.h"
#include <psapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef LONG(NTAPI *debug_control_t)(ULONG, PVOID, ULONG, PVOID, ULONG, PULONG);

typedef struct {                        /* SYSDBG_LIVEDUMP_CONTROL, version 1 */
    ULONG version, code;
    ULONG_PTR p[4];
    HANDLE file, cancel;
    ULONG flags;                        /* 8: give up if memory is short */
    ULONG add;
} dump_control;

typedef struct {
    HANDLE f, m;
    const uint8_t *v;
    uint64_t bytes, first, pages, cr3;  /* first: offset of the first page; pages: bits in the bitmap */
    const uint64_t *bits;
    uint32_t *before;                   /* pages present before each 64-bit word */
} dump;

static const uint8_t *phys(const dump *d, uint64_t pa)
{
    uint64_t pfn = pa >> 12, w, at;
    if (pfn >= d->pages) return NULL;
    w = d->bits[pfn / 64];
    if (!(w >> (pfn % 64) & 1)) return NULL;
    at = d->first + ((uint64_t)d->before[pfn / 64] + __popcnt64(w & ((1ull << (pfn % 64)) - 1))) * 4096 + (pa & 4095);
    return at < d->bytes ? d->v + at : NULL;
}

static const uint8_t *virt(const dump *d, uint64_t va)
{
    uint64_t t = d->cr3 & 0xFFFFFFFFFF000ull, e;
    int shift;
    for (shift = 39; shift >= 12; shift -= 9) {
        const uint8_t *p = phys(d, t + (va >> shift & 511) * 8);
        if (!p) return NULL;
        memcpy(&e, p, 8);
        if (!(e & 1)) return NULL;
        if (shift > 12 && shift < 39 && (e & 0x80)) return phys(d, (e & 0xFFFFFFFFFF000ull & ~((1ull << shift) - 1)) + (va & ((1ull << shift) - 1)));
        t = e & 0xFFFFFFFFFF000ull;
    }
    return phys(d, t + (va & 4095));
}

static int get(const dump *d, uint64_t va, void *out, size_t n)
{
    uint8_t *o = (uint8_t *)out;
    while (n) {
        size_t k = min(n, 4096 - (va & 4095));
        const uint8_t *p = virt(d, va);
        if (!p) return 0;
        memcpy(o, p, k);
        o += k; va += k; n -= k;
    }
    return 1;
}

static int open_dump(dump *d)
{
    LARGE_INTEGER n;
    uint64_t i, sum = 0;
    if (!GetFileSizeEx(d->f, &n) || n.QuadPart < 0x3000) return 0;
    d->bytes = n.QuadPart;
    d->m = CreateFileMappingW(d->f, NULL, PAGE_READONLY, 0, 0, NULL);
    d->v = d->m ? (const uint8_t *)MapViewOfFile(d->m, FILE_MAP_READ, 0, 0, 0) : NULL;
    if (!d->v || memcmp(d->v, "PAGEDU64", 8) || memcmp(d->v + 0x2004, "DUMP", 4)) return 0;
    memcpy(&d->cr3, d->v + 0x10, 8);
    memcpy(&d->first, d->v + 0x2020, 8);
    memcpy(&d->pages, d->v + 0x2030, 8);
    d->bits = (const uint64_t *)(d->v + 0x2038);
    if (d->first >= d->bytes || d->pages / 8 + 0x2038 > d->first) return 0;
    d->before = (uint32_t *)VirtualAlloc(NULL, (d->pages / 64 + 1) * 4, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!d->before) return 0;
    for (i = 0; i < d->pages / 64; i++) { d->before[i] = (uint32_t)sum; sum += __popcnt64(d->bits[i]); }
    return 1;
}


static const char *read_maps(const dump *d, const wchar_t *tail, kd_result *r)
{
    void *base = NULL;
    static kd_layout known;
    const kd_layout *l = &known;
    DWORD need;
    uint64_t part, f = 0, b, buf;
    uint8_t h[4096];
    uint32_t n, i, pe, words, bits, free_count, *resv;
    size_t t = wcslen(tail);
    if (!EnumDeviceDrivers(&base, sizeof base, &need) || !base) return "the kernel's address is not available";
    if (!get(d, (uint64_t)base, h, sizeof h)) return "the kernel's header is not in the dump";
    memcpy(&pe, h + 0x3C, 4);
    if (pe > 4096 - 0x100) return "the kernel has an unexpected header";
    if (!known.time && !layout_known(&known)) return "the layout of this build of Windows is not known (see: xramctl symbols)";
    if (memcmp(h + pe + 8, &known.time, 4) || memcmp(h + pe + 0x50, &known.image_size, 4)) return "the kernel is not the one on disk: restart Windows";
    part = (uint64_t)base + l->partition;
    if (!get(d, part + l->count, &n, 4) || !n || n > 16) return "unexpected structures (count)";
    for (i = 0; i < n && !f; i++) {
        uint64_t p, s;
        uint16_t len, flags;
        wchar_t name[512];
        if (!get(d, part + l->files + i * 8, &p, 8) || !get(d, p + l->flags, &flags, 2) || !get(d, p + l->name, &len, 2) || !get(d, p + l->name + 8, &s, 8)) return "unexpected structures (file)";
        if ((flags & l->special) || len / 2 < t || len >= sizeof name) continue;
        if (get(d, s, name, len) && !_wcsnicmp(name + len / 2 - t, tail, t)) f = p;
    }
    if (!f) return "pagefile not found";
    if (!get(d, f + l->size, &r->size, 4) || !get(d, f + l->free, &free_count, 4) || !get(d, f + l->bitmaps, &b, 8) || !r->size) return "unexpected structures (sizes)";
    words = (r->size + 31) / 32;
    r->free_count = free_count;
    r->map = (uint32_t *)VirtualAlloc(NULL, words * 8ull, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!r->map) return "no memory";
    resv = r->map + words;
    if (!get(d, b + l->allocated, &bits, 4) || bits < r->size || !get(d, b + l->allocated + 8, &buf, 8) || !get(d, buf, r->map, words * 4ull)) return "unexpected structures (map)";
    if (!get(d, b + l->reserved, &bits, 4) || bits < r->size || !get(d, b + l->reserved + 8, &buf, 8) || !get(d, buf, resv, words * 4ull)) return "unexpected structures (map 2)";
    for (i = 0; i < r->size; i++) {
        uint32_t bit = 1u << (i % 32);
        if (!(r->map[i / 32] & bit)) { r->map_free++; r->usable += !(resv[i / 32] & bit); }
    }
    for (i = 0; i < words; i++) r->map[i] |= resv[i];
    return r->map_free == r->free_count ? NULL : "the map disagrees with Windows' count";
}

int kd_read_maps(const wchar_t *file, const wchar_t *tail, int forced, kd_result *r)
{
    static char err[96];
    debug_control_t control = (debug_control_t)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSystemDebugControl");
    dump d = { 0 };
    dump_control c = { 1, 0x161 /* LIVE_SYSTEM_DUMP */ };
    LARGE_INTEGER fr, a, b;
    SECURITY_ATTRIBUTES sa = { sizeof sa };
    ULONG n;
    LONG st;
    memset(r, 0, sizeof *r);
    r->error = "cannot create the dump file";
    /* It holds kernel memory, which only administrators may read. A file left
     * over from before could have other permissions, so it must be a new one. */
    DeleteFileW(file);
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;FA;;;SY)(A;;FA;;;BA)", SDDL_REVISION_1, &sa.lpSecurityDescriptor, NULL)) return 0;
    d.f = CreateFileW(file, GENERIC_READ | GENERIC_WRITE | DELETE, FILE_SHARE_READ, &sa, CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, NULL);
    LocalFree(sa.lpSecurityDescriptor);
    if (d.f == INVALID_HANDLE_VALUE || !control) return 0;
    c.file = d.f;
    c.flags = forced ? 0 : 8;           /* 8: give up when memory is short */
    QueryPerformanceFrequency(&fr);
    QueryPerformanceCounter(&a);
    st = control(37 /* SysDbgGetLiveKernelDump */, &c, sizeof c, NULL, 0, &n);
    QueryPerformanceCounter(&b);
    r->dump_ms = (b.QuadPart - a.QuadPart) * 1000.0 / fr.QuadPart;
    if (st < 0) {
        r->short_of_memory = st == (LONG)0xC0000240;    /* STATUS_REQUEST_ABORTED */
        sprintf(err, "Windows did not write the dump (0x%08lX)", (unsigned long)st);
        r->error = err;
    } else if (!open_dump(&d)) {
        r->error = "the dump has an unexpected format";
    } else {
        r->dump_bytes = d.bytes;
        r->error = read_maps(&d, tail, r);
        QueryPerformanceCounter(&a);
        r->read_ms = (a.QuadPart - b.QuadPart) * 1000.0 / fr.QuadPart;
    }
    if (d.before) VirtualFree(d.before, 0, MEM_RELEASE);
    if (d.v) UnmapViewOfFile(d.v);
    if (d.m) CloseHandle(d.m);
    CloseHandle(d.f);
    if (r->error && r->map) { VirtualFree(r->map, 0, MEM_RELEASE); r->map = NULL; }
    return r->error == NULL;
}
