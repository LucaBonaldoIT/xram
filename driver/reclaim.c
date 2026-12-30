/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Luca Bonaldo */
/* Finds pagefile pages that Windows no longer uses.
 *
 * Linux tells zram when a swapped page is freed. Windows has no such message
 * for pagefiles, so without this xram would keep dead data until a restart.
 * Windows does keep a map of its pagefile in memory, with one bit per page for
 * "allocated" and one for "reserved". Its place differs between builds, and
 * reading it wrongly would destroy live data. Therefore:
 *
 * - it is only read on builds listed below, recognised by the kernel image;
 * - it is copied under Windows' own lock for it, together with the free count;
 * - the copy must agree with that count exactly, or nothing is released;
 * - a page must be neither allocated nor reserved;
 * - a page written since the scan began is left alone (xr_drop).
 *
 * Offsets come from Microsoft's public symbols for each build. */
#include "reclaim.h"

NTSYSAPI PVOID NTAPI RtlPcToFileHeader(PVOID pc, PVOID *base);

typedef struct {
    ULONG time, image_size;             /* from the PE header of the kernel */
    ULONG partition;                    /* MiSystemPartition */
    ULONG count, files;                 /* Vp.NumberOfPagingFiles, Vp.PagingFile */
    ULONG size, free, name, bitmaps, flags, lock;   /* in _MMPAGING_FILE */
    USHORT special;                     /* flags of files that are not plain pagefiles */
    ULONG allocated, reserved;          /* _RTL_BITMAP in _MI_PAGING_FILE_SPACE_BITMAPS */
} layout;

static const layout g_layouts[] = {
    /* 10.0.26100.9457 */
    { 0xFDA9ED74, 0x01450000, 0xE38D40, 0x4858, 0x4860, 0x00, 0x0C, 0x40, 0x50, 0xAC, 0xC8, 0x0850, 0x08, 0x18 },
};

static const layout *find_layout(UCHAR **base, xram_reclaim *r)
{
    UNICODE_STRING us = RTL_CONSTANT_STRING(L"MmGetSystemRoutineAddress");
    PVOID fn = MmGetSystemRoutineAddress(&us), b = NULL;
    ULONG pe, i;
    if (!fn || !RtlPcToFileHeader(fn, &b) || !b) return NULL;
    *base = (UCHAR *)b;
    pe = *(ULONG *)(*base + 0x3C);
    if (pe > PAGE_SIZE - 0x100) return NULL;
    r->kernel_time = *(ULONG *)(*base + pe + 8);
    r->kernel_size = *(ULONG *)(*base + pe + 0x50);
    for (i = 0; i < RTL_NUMBER_OF(g_layouts); i++)
        if (g_layouts[i].time == r->kernel_time && g_layouts[i].image_size == r->kernel_size) return &g_layouts[i];
    return NULL;
}

static int readable(const void *p, SIZE_T n)
{
    const UCHAR *c = (const UCHAR *)p;
    return (ULONG_PTR)p >= (ULONG_PTR)MmSystemRangeStart && !((ULONG_PTR)p & 3) && n &&
           MmIsAddressValid((PVOID)c) && MmIsAddressValid((PVOID)(c + n - 1));
}

/* PASSIVE_LEVEL: names are in paged memory. That also makes them slow to reach
 * when memory is short, so the file found first is remembered. Callers are
 * serialised by the adapter's map_lock. */
static UCHAR *find_file(const layout *l, UCHAR *base, const UNICODE_STRING *name, xram_reclaim *r)
{
    static UCHAR *known;
    UCHAR *part = base + l->partition;
    ULONG n = *(volatile ULONG *)(part + l->count), i;
    r->result = XRAM_RECLAIM_LAYOUT;
    if (!n || n > 16) return NULL;
    for (i = 0; i < n; i++) {
        UCHAR *f = *(UCHAR *volatile *)(part + l->files + i * sizeof(void *));
        const UNICODE_STRING *s;
        if (!readable(f, l->lock + 4)) return NULL;
        if (f == known) return f;
        if (known) continue;
        s = (const UNICODE_STRING *)(f + l->name);
        if (*(USHORT *)(f + l->flags) & l->special) continue;
        if (s->Length > s->MaximumLength || (s->Length & 1) || s->Length > 1024) return NULL;
        if (s->Length != name->Length) continue;
        if ((ULONG_PTR)s->Buffer < (ULONG_PTR)MmSystemRangeStart) return NULL;
        if (RtlEqualUnicodeString(s, name, TRUE)) return known = f;
    }
    r->result = XRAM_RECLAIM_NOT_FOUND;
    return NULL;
}

/* Copies both maps, and the free count that belongs to them. */
static int copy_maps(const layout *l, UCHAR *f, uint64_t disk_pages, ULONG *map, xram_reclaim *r, ULONG *words)
{
    EX_SPIN_LOCK *lock = (EX_SPIN_LOCK *)(f + l->lock);
    int ok = 0;
    KIRQL q = ExAcquireSpinLockExclusive(lock);
    UCHAR *b = *(UCHAR **)(f + l->bitmaps);
    ULONG size = *(ULONG *)(f + l->size);
    if (readable(b, l->reserved + sizeof(RTL_BITMAP))) {
        const RTL_BITMAP *alloc = (const RTL_BITMAP *)(b + l->allocated), *resv = (const RTL_BITMAP *)(b + l->reserved);
        ULONG n = (size + 31) / 32;
        if (size && size <= disk_pages && alloc->SizeOfBitMap >= size && resv->SizeOfBitMap >= size &&
            readable(alloc->Buffer, (SIZE_T)n * 4) && readable(resv->Buffer, (SIZE_T)n * 4)) {
            RtlCopyMemory(map, alloc->Buffer, (SIZE_T)n * 4);
            RtlCopyMemory(map + n, resv->Buffer, (SIZE_T)n * 4);
            r->size = size;
            r->free_count = *(ULONG *)(f + l->free);
            *words = n;
            ok = 1;
        }
    }
    ExReleaseSpinLockExclusive(lock, q);
    return ok;
}

/* Where the pagefile was at the last scan. A pagefile, once made, stays until
 * Windows shuts down. */
static struct { const layout *l; UCHAR *f; ULONG runs; xram_run run[XRAM_MAX_RUNS]; } g_last;
static EX_SPIN_LOCK g_last_lock;

static void remember(const layout *l, UCHAR *f, const xram_reclaim *r)
{
    KIRQL q = ExAcquireSpinLockExclusive(&g_last_lock);
    g_last.l = l;
    g_last.f = f;
    g_last.runs = r->runs;
    RtlCopyMemory(g_last.run, r->run, r->runs * sizeof(xram_run));
    ExReleaseSpinLockExclusive(&g_last_lock, q);
}

int reclaim_in_use(uint64_t disk_page)
{
    const layout *l;
    UCHAR *f, *b;
    uint64_t p = 0;
    ULONG i;
    int in_use = -1;
    KIRQL q = ExAcquireSpinLockShared(&g_last_lock);
    l = g_last.l;
    f = g_last.f;
    for (i = 0; i < g_last.runs; i++)
        if (disk_page >= g_last.run[i].disk_page && disk_page - g_last.run[i].disk_page < g_last.run[i].count) {
            p = g_last.run[i].file_page + (disk_page - g_last.run[i].disk_page);
            break;
        }
    if (i == g_last.runs) l = NULL;
    ExReleaseSpinLockShared(&g_last_lock, q);
    if (!l) return -1;
    q = ExAcquireSpinLockExclusive((EX_SPIN_LOCK *)(f + l->lock));
    b = *(UCHAR **)(f + l->bitmaps);
    if (p < *(ULONG *)(f + l->size)) {
        const ULONG *alloc = ((const RTL_BITMAP *)(b + l->allocated))->Buffer, *resv = ((const RTL_BITMAP *)(b + l->reserved))->Buffer;
        in_use = ((alloc[p / 32] | resv[p / 32]) >> (p % 32)) & 1;
    }
    ExReleaseSpinLockExclusive((EX_SPIN_LOCK *)(f + l->lock), q);
    return in_use;
}

void reclaim(xr_store *z, uint64_t disk_pages, ULONG *map, xram_reclaim *r)
{
    UCHAR *base, *f;
    UNICODE_STRING name;
    const layout *l = find_layout(&base, r);
    ULONG words, i;

    r->released = 0;
    r->size = r->free_count = r->map_free = r->map_usable = 0;
    if (!l) { r->result = XRAM_RECLAIM_KERNEL; return; }
    if (r->op == XRAM_RECLAIM_BEGIN) { r->scan = xr_scan_begin(z); r->result = XRAM_RECLAIM_OK; return; }

    name.Buffer = r->name;
    name.Length = name.MaximumLength = (USHORT)r->name_bytes;
    f = find_file(l, base, &name, r);
    if (!f) return;
    r->result = XRAM_RECLAIM_LAYOUT;
    if (!copy_maps(l, f, disk_pages, map, r, &words)) return;

    for (i = 0; i < r->size; i++) {
        ULONG bit = 1u << (i % 32);
        if (map[i / 32] & bit) continue;
        r->map_free++;
        if (!(map[words + i / 32] & bit)) r->map_usable++;
    }
    if (r->map_free != r->free_count) { r->result = XRAM_RECLAIM_COUNT; return; }
    r->result = XRAM_RECLAIM_OK;
    if (r->op != XRAM_RECLAIM_RELEASE) return;
    remember(l, f, r);

    for (i = 0; i < r->runs; i++) {
        const xram_run *u = &r->run[i];
        uint64_t k;
        for (k = 0; k < u->count && u->file_page + k < r->size; k++) {
            ULONG p = (ULONG)(u->file_page + k);
            if (!((map[p / 32] | map[words + p / 32]) & (1u << (p % 32)))) r->released += xr_drop(z, r->scan, u->disk_page + k);
        }
    }
}
