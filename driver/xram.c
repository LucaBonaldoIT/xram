/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Luca Bonaldo */
/* xram driver: a StorPort virtual miniport exposing one 4 KiB-sector disk whose
 * contents live in the xram engine.
 *
 * Writes, unmaps and large reads are queued to worker threads. Small reads are
 * done at once, wherever StorPort calls us: a program is waiting for them, and
 * switching to a worker and back takes longer than the work itself. StorPort may
 * call us at DISPATCH_LEVEL. Nothing on these paths allocates working memory or
 * touches pageable code or data: it has to work while Windows is out of memory. */
#include "../core/xr_core.h"
#include <storport.h>
#include <ntddscsi.h>
#include "xram_ioctl.h"
#include "reclaim.h"

#define MB (1024ull * 1024)
#define MAX_WORKERS 32u
#define MAX_TRANSFER (1024u * 1024)
#define MAX_UNMAP_BLOCKS 65536u
#define RETRY_MS 50
#define RETRY_COUNT 600         /* 30 s, well below the 60 s disk timeout */
#define FULL_MS 1000            /* no gain for this long means memory is full */
#define STASH_MAX_MB 256u       /* given back to Windows when memory is full: 1/32 of RAM, at most this */
#define STASH_STEP (4u * 16)    /* 4 MB at a time, */
#define STASH_STEP_MS 40        /* and not faster than this: else the program that is being
                                   closed uses it all up while it still runs */
#define DIRECT_PAGES 16u        /* largest read done in the caller */
#define DIRECT_STACK 7168u      /* bytes of stack that must be left for it */
#define PENDING 0xFF            /* not an SRB status: the write was set aside */

typedef struct {
    LIST_ENTRY link;
    PSCSI_REQUEST_BLOCK srb;
    uint32_t done;              /* pages already written */
    ULONGLONG deadline;         /* 0 until the first time memory ran out */
} srb_ext;

typedef struct adapter adapter;

typedef struct {
    adapter *a;
    xr_worker *w;
    PETHREAD thread;
} worker_t;

struct adapter {
    xr_store *store;
    uint64_t pages;
    KSPIN_LOCK qlock;
    LIST_ENTRY queue;
    LIST_ENTRY waiting;         /* writes that found no memory; retried by maint_main */
    KSEMAPHORE qsem;
    KEVENT maint;
    PKEVENT full;               /* tells the xram service to free memory */
    HANDLE full_handle;
    PKEVENT low;                /* Windows' own low memory signal */
    HANDLE low_handle;
    void *stash;                /* free blocks, linked through their first bytes */
    ULONG stash_n, stash_max;
    volatile LONG stop;
    ULONG nworkers;
    worker_t workers[MAX_WORKERS];
    xr_worker *direct[MAX_WORKERS];     /* one per processor, used at DISPATCH_LEVEL only */
    PETHREAD maint_thread;
    ULONG *map;                 /* copy of Windows' pagefile maps, for reclaim */
    KMUTEX map_lock;
};

static struct { ULONG percent, size_mb, limit_mb, reserve_mb, level; } g_cfg = { 100, 0, 0, 64, 1 };

DRIVER_INITIALIZE DriverEntry;

/* ---- engine platform layer ---------------------------------------------- */

void *xr_big_alloc(size_t n) { return ExAllocatePool2(POOL_FLAG_NON_PAGED | POOL_FLAG_CACHE_ALIGNED, n, XR_TAG); }
void xr_big_free(void *p, size_t n) { UNREFERENCED_PARAMETER(n); ExFreePoolWithTag(p, XR_TAG); }

/* Only the maintenance thread takes memory from Windows; the write path, which
 * calls this with a lock held, has to make do with the reserve. */
void *xr_block_alloc(void)
{
    if (KeGetCurrentIrql() > PASSIVE_LEVEL) return NULL;
    return ExAllocatePool2(POOL_FLAG_NON_PAGED | POOL_FLAG_UNINITIALIZED, XR_BLOCK, XR_TAG);
}
void xr_block_free(void *p) { ExFreePoolWithTag(p, XR_TAG); }
void xr_panic(const char *why, uint64_t a, uint64_t b) { KeBugCheckEx(0x5852414D /* XRAM */, (ULONG_PTR)why, (ULONG_PTR)a, (ULONG_PTR)b, 0); }

/* zstd refers to these, but static contexts never call them. */
void *__cdecl malloc(size_t n) { UNREFERENCED_PARAMETER(n); return NULL; }
void *__cdecl calloc(size_t n, size_t m) { UNREFERENCED_PARAMETER(n); UNREFERENCED_PARAMETER(m); return NULL; }
void __cdecl free(void *p) { if (p) xr_panic("free", (uint64_t)(ULONG_PTR)p, 0); }

/* ---- SCSI helpers ------------------------------------------------------- */

static uint32_t be32(const UCHAR *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint64_t be64(const UCHAR *p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }
static void put32(UCHAR *p, uint32_t v) { p[0] = (UCHAR)(v >> 24); p[1] = (UCHAR)(v >> 16); p[2] = (UCHAR)(v >> 8); p[3] = (UCHAR)v; }
static void put64(UCHAR *p, uint64_t v) { put32(p, (uint32_t)(v >> 32)); put32(p + 4, (uint32_t)v); }

static void complete(adapter *a, PSCSI_REQUEST_BLOCK srb, UCHAR status)
{
    srb->SrbStatus = status;
    StorPortNotification(RequestComplete, a, srb);
}

static UCHAR sense(PSCSI_REQUEST_BLOCK srb, UCHAR key, UCHAR asc, UCHAR ascq)
{
    UCHAR s[18] = { 0 };
    srb->DataTransferLength = 0;
    srb->ScsiStatus = SCSISTAT_CHECK_CONDITION;
    if (!srb->SenseInfoBuffer || !srb->SenseInfoBufferLength) return SRB_STATUS_ERROR;
    s[0] = 0x70; s[2] = key; s[7] = 10; s[12] = asc; s[13] = ascq;
    if (srb->SenseInfoBufferLength > sizeof s) srb->SenseInfoBufferLength = sizeof s;
    RtlCopyMemory(srb->SenseInfoBuffer, s, srb->SenseInfoBufferLength);
    return SRB_STATUS_ERROR | SRB_STATUS_AUTOSENSE_VALID;
}

static UCHAR bad_cdb(PSCSI_REQUEST_BLOCK srb) { return sense(srb, 5, 0x24, 0); }

/* Copy a small response, truncated to what the caller has room for. */
static UCHAR reply(PSCSI_REQUEST_BLOCK srb, const void *data, ULONG n)
{
    if (!srb->DataBuffer) return bad_cdb(srb);
    if (n > srb->DataTransferLength) n = srb->DataTransferLength;
    RtlCopyMemory(srb->DataBuffer, data, n);
    srb->DataTransferLength = n;
    return SRB_STATUS_SUCCESS;
}

static UCHAR inquiry(PSCSI_REQUEST_BLOCK srb)
{
    UCHAR b[64] = { 0 };
    ULONG n;
    if (!(srb->Cdb[1] & 1)) {
        b[2] = 6;                               /* SPC-4 */
        b[3] = 2;
        b[4] = 31;
        b[7] = 2;                               /* command queueing */
        RtlCopyMemory(b + 8, XRAM_VENDOR XRAM_PRODUCT "0001", 28);
        return reply(srb, b, 36);
    }
    b[1] = srb->Cdb[2];
    switch (srb->Cdb[2]) {
    case 0x00: { static const UCHAR pages[] = { 0x00, 0x80, 0x83, 0xB0, 0xB1, 0xB2 };
                 n = sizeof pages; RtlCopyMemory(b + 4, pages, n); break; }
    case 0x80: n = 8; RtlCopyMemory(b + 4, "XRAM0001", n); break;
    case 0x83: b[4] = 2; b[5] = 1; b[7] = 16; RtlCopyMemory(b + 8, XRAM_VENDOR "disk0001", 16); n = 20; break;
    case 0xB0: put32(b + 20, MAX_UNMAP_BLOCKS); put32(b + 24, 256); put32(b + 28, 1); n = 60; break;
    case 0xB1: b[5] = 1; n = 60; break;         /* not a rotating disk */
    case 0xB2: b[5] = 0x84; b[6] = 2; n = 4; break; /* UNMAP; unmapped reads as zero; thin */
    default: return bad_cdb(srb);
    }
    b[3] = (UCHAR)n;
    return reply(srb, b, n + 4);
}

static UCHAR io_control(adapter *a, PSCSI_REQUEST_BLOCK srb)
{
    SRB_IO_CONTROL *c = (SRB_IO_CONTROL *)srb->DataBuffer;
    if (!c || srb->DataTransferLength < sizeof *c) return SRB_STATUS_INVALID_REQUEST;
    if (RtlCompareMemory(c->Signature, XRAM_SIGNATURE, 8) != 8) return SRB_STATUS_INVALID_REQUEST;
    if (c->ControlCode != XRAM_CTL_STATS || srb->DataTransferLength < sizeof *c + sizeof(xr_stats)) {
        c->ReturnCode = 1;
        return SRB_STATUS_INVALID_REQUEST;
    }
    xr_get_stats(a->store, (xr_stats *)(c + 1));
    c->Length = sizeof(xr_stats);
    c->ReturnCode = 0;
    srb->DataTransferLength = sizeof *c + sizeof(xr_stats);
    return SRB_STATUS_SUCCESS;
}

/* Reads of released pages, by kind, and the first ones that should not happen. */
static volatile LONG64 g_reads[4];
static volatile LONG g_odd_n;
static struct { unsigned int page, count, first, last; } g_odd[4];

/* Called in the context of the program that sent the request. */
static VOID process_service(PVOID ext, PVOID irp_)
{
    adapter *a = (adapter *)ext;
    PIRP irp = (PIRP)irp_;
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    xram_reclaim *r = (xram_reclaim *)irp->AssociatedIrp.SystemBuffer;
    LUID may = RtlConvertLongToLuid(SE_CREATE_PAGEFILE_PRIVILEGE);
    NTSTATUS st = STATUS_INVALID_PARAMETER;
    ULONG i;

    irp->IoStatus.Information = 0;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL || !a->store) { st = STATUS_INVALID_DEVICE_STATE; goto out; }
    if (!SeSinglePrivilegeCheck(may, irp->RequestorMode)) { st = STATUS_PRIVILEGE_NOT_HELD; goto out; }
    if (r && sp->Parameters.DeviceIoControl.InputBufferLength == sizeof(xram_dict) &&
        sp->Parameters.DeviceIoControl.OutputBufferLength == sizeof(xram_dict)) {
        xram_dict *d = (xram_dict *)r;
        if (d->magic != XRAM_DICT_MAGIC || d->bytes > XRAM_DICT_MAX) goto out;
        KeWaitForSingleObject(&a->map_lock, Executive, KernelMode, FALSE, NULL);
        d->result = (ULONG)xr_set_dict(a->store, 1, 0, d->data, d->bytes);
        KeReleaseMutex(&a->map_lock, FALSE);
        irp->IoStatus.Information = sizeof *d;
        st = STATUS_SUCCESS;
        goto out;
    }
    if (!r || sp->Parameters.DeviceIoControl.InputBufferLength != sizeof *r ||
        sp->Parameters.DeviceIoControl.OutputBufferLength != sizeof *r || r->magic != XRAM_RECLAIM_MAGIC ||
        r->op < XRAM_RECLAIM_BEGIN || r->op > XRAM_RECLAIM_RELEASE) goto out;
    if (r->runs > XRAM_MAX_RUNS || r->name_bytes > sizeof r->name || (r->name_bytes & 1)) goto out;
    for (i = 0; i < r->runs; i++)
        if (r->run[i].disk_page >= a->pages || r->run[i].count > a->pages - r->run[i].disk_page || r->run[i].file_page >= a->pages) goto out;
    KeWaitForSingleObject(&a->map_lock, Executive, KernelMode, FALSE, NULL);
    reclaim(a->store, a->pages, a->map, r);
    for (i = 0; i < 4; i++) r->reads[i] = (ULONG64)g_reads[i];
    RtlCopyMemory(r->odd, g_odd, sizeof r->odd);
    KeReleaseMutex(&a->map_lock, FALSE);
    if (r->released) KeSetEvent(&a->maint, 0, FALSE);
    irp->IoStatus.Information = sizeof *r;
    st = STATUS_SUCCESS;
out:
    irp->IoStatus.Status = st;
    StorPortCompleteServiceIrp(a, irp);
}


/* A read found pages first..last of a request released. Windows reads nearby
 * pages together and ignores what it gets for the gaps, but it never begins or
 * ends a request with a gap. Returns 0 if a page in use has been lost. */
static int released_read(adapter *a, uint64_t lba, uint32_t count, uint32_t first, uint32_t last)
{
    int used;
    if (first > 0 && last < count - 1) { InterlockedIncrement64(&g_reads[0]); return 1; }
    used = reclaim_in_use(lba + (first ? last : first));
    if (used == 0 && !first && last && last == count - 1) used = reclaim_in_use(lba + last);
    InterlockedIncrement64(&g_reads[used == 0 ? 1 : used == 1 ? 2 : 3]);
    if (used == 0) return 1;
    {
        LONG n = InterlockedIncrement(&g_odd_n) - 1;
        if (n < 4) { g_odd[n].page = (ULONG)lba; g_odd[n].count = count; g_odd[n].first = first; g_odd[n].last = last; }
    }
    xr_count_lost(a->store);
    return 0;
}

/* ---- data path (worker threads, PASSIVE_LEVEL) -------------------------- */

static void sleep_ms(LONG ms)
{
    LARGE_INTEGER t;
    t.QuadPart = -10000ll * ms;
    KeDelayExecutionThread(KernelMode, FALSE, &t);
}

static UCHAR do_rw(adapter *a, xr_worker *w, PSCSI_REQUEST_BLOCK srb, uint64_t lba, uint32_t count, int write)
{
    UCHAR *va = NULL;
    srb_ext *x = (srb_ext *)srb->SrbExtension;
    uint32_t i, tries = 0, first = MAXULONG, last = 0;
    int r;

    if (lba > a->pages || count > a->pages - lba) return sense(srb, 5, 0x21, 0);
    if ((uint64_t)count * XR_PAGE > srb->DataTransferLength) return bad_cdb(srb);
    srb->DataTransferLength = count * XR_PAGE;
    if (!count) return SRB_STATUS_SUCCESS;
    /* Mapping the buffer can fail for a moment when memory is short. */
    while (StorPortGetSystemAddress(a, srb, (PVOID *)&va) != STOR_STATUS_SUCCESS || !va) {
        if (++tries > RETRY_COUNT) return sense(srb, 4, 0x44, 0);
        sleep_ms(RETRY_MS);
    }
    for (i = write ? x->done : 0; i < count; i++) {
        UCHAR *p = va + (size_t)i * XR_PAGE;
        if (!write) {
            r = xr_load_page(a->store, w, lba + i, p);
            if (r == XR_DROPPED) {
                RtlZeroMemory(p, XR_PAGE);
                if (first == MAXULONG) first = i;
                last = i;
                continue;
            }
            if (r != XR_OK) return sense(srb, 3, 0x11, 0);
            continue;
        }
        r = xr_store_page(a->store, w, lba + i, p);
        if (r == XR_NOMEM) {
            /* Never wait here: the workers must stay free for reads, which is
             * how Windows gets to finish work and release memory. */
            ULONGLONG now = KeQueryInterruptTime();
            if (!x->deadline) x->deadline = now + RETRY_MS * RETRY_COUNT * 10000ull;
            if (now < x->deadline) { x->done = i; return PENDING; }
        }
        /* A hardware error, so that crash codes tell it from a failed read
         * (0xC0000185 and 0xC000009C). Not "space allocation failed" (7/27/07): Windows
         * answers that by taking the disk offline, pagefile included. */
        if (r != XR_OK) return sense(srb, 4, 0x44, 0);
    }
    if (first != MAXULONG && !released_read(a, lba, count, first, last)) return sense(srb, 3, 0x11, 0);
    if (write) KeSetEvent(&a->maint, 0, FALSE);
    return SRB_STATUS_SUCCESS;
}

/* A small read, done by whoever asked for it. Returns PENDING if it has to go
 * to a worker after all; nothing is lost then, as reading can be repeated. */
static UCHAR direct_read(adapter *a, PSCSI_REQUEST_BLOCK srb, uint64_t lba, uint32_t count)
{
    UCHAR *va = NULL;
    uint32_t i, first = MAXULONG, last = 0;
    if (!count || count > DIRECT_PAGES || lba > a->pages || count > a->pages - lba || (uint64_t)count * XR_PAGE > srb->DataTransferLength) return PENDING;
    if (IoGetRemainingStackSize() < DIRECT_STACK) return PENDING;
    if (StorPortGetSystemAddress(a, srb, (PVOID *)&va) != STOR_STATUS_SUCCESS || !va) return PENDING;
    for (i = 0; i < count; i++) {
        KIRQL q;
        ULONG cpu;
        int r;
        KeRaiseIrql(DISPATCH_LEVEL, &q);        /* stay on this processor, for one page at a time */
        cpu = KeGetCurrentProcessorNumberEx(NULL);
        if (cpu >= MAX_WORKERS || !a->direct[cpu]) { KeLowerIrql(q); return PENDING; }
        r = xr_load_page(a->store, a->direct[cpu], lba + i, va + (size_t)i * XR_PAGE);
        KeLowerIrql(q);
        if (r == XR_DROPPED) {
            RtlZeroMemory(va + (size_t)i * XR_PAGE, XR_PAGE);
            if (first == MAXULONG) first = i;
            last = i;
        } else if (r != XR_OK) return sense(srb, 3, 0x11, 0);
    }
    if (first != MAXULONG && !released_read(a, lba, count, first, last)) return sense(srb, 3, 0x11, 0);
    srb->DataTransferLength = count * XR_PAGE;
    return SRB_STATUS_SUCCESS;
}

static UCHAR do_unmap(adapter *a, PSCSI_REQUEST_BLOCK srb)
{
    UCHAR *p = (UCHAR *)srb->DataBuffer;
    ULONG n, off;
    if (srb->DataTransferLength < 8 || !p) return bad_cdb(srb);
    if (StorPortGetSystemAddress(a, srb, (PVOID *)&p) != STOR_STATUS_SUCCESS || !p) return sense(srb, 4, 0x44, 0);
    n = (ULONG)p[2] << 8 | p[3];
    if (n > srb->DataTransferLength - 8) return bad_cdb(srb);
    for (off = 8; off + 16 <= n + 8; off += 16)
        if (xr_discard(a->store, be64(p + off), be32(p + off + 8)) != XR_OK) return sense(srb, 5, 0x21, 0);
    return SRB_STATUS_SUCCESS;
}

static UCHAR execute(adapter *a, xr_worker *w, PSCSI_REQUEST_BLOCK srb)
{
    const UCHAR *c = srb->Cdb;
    switch (c[0]) {
    case SCSIOP_READ:    return do_rw(a, w, srb, be32(c + 2), (uint32_t)c[7] << 8 | c[8], 0);
    case SCSIOP_WRITE:   return do_rw(a, w, srb, be32(c + 2), (uint32_t)c[7] << 8 | c[8], 1);
    case SCSIOP_READ12:  return do_rw(a, w, srb, be32(c + 2), be32(c + 6), 0);
    case SCSIOP_WRITE12: return do_rw(a, w, srb, be32(c + 2), be32(c + 6), 1);
    case SCSIOP_READ16:  return do_rw(a, w, srb, be64(c + 2), be32(c + 10), 0);
    case SCSIOP_WRITE16: return do_rw(a, w, srb, be64(c + 2), be32(c + 10), 1);
    case SCSIOP_UNMAP:   return do_unmap(a, srb);
    }
    return bad_cdb(srb);
}

static PSCSI_REQUEST_BLOCK dequeue(adapter *a)
{
    PSCSI_REQUEST_BLOCK srb = NULL;
    KIRQL q;
    KeAcquireSpinLock(&a->qlock, &q);
    if (!IsListEmpty(&a->queue)) srb = CONTAINING_RECORD(RemoveHeadList(&a->queue), srb_ext, link)->srb;
    KeReleaseSpinLock(&a->qlock, q);
    return srb;
}

static KSTART_ROUTINE worker_main;
static VOID worker_main(PVOID ctx)
{
    worker_t *me = (worker_t *)ctx;
    adapter *a = me->a;
    PSCSI_REQUEST_BLOCK srb;
    KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY + 1);
    for (;;) {
        KeWaitForSingleObject(&a->qsem, Executive, KernelMode, FALSE, NULL);
        srb = dequeue(a);
        if (srb) {
            UCHAR st = execute(a, me->w, srb);
            if (st != PENDING) {
                complete(a, srb, st);
            } else {
                KIRQL q;
                KeAcquireSpinLock(&a->qlock, &q);
                InsertTailList(&a->waiting, &((srb_ext *)srb->SrbExtension)->link);
                KeReleaseSpinLock(&a->qlock, q);
            }
        } else if (a->stop) {
            break;
        }
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* Queue the writes that were set aside again. Returns how many there were. */
static LONG requeue_waiting(adapter *a)
{
    LONG n = 0;
    KIRQL q;
    KeAcquireSpinLock(&a->qlock, &q);
    while (!IsListEmpty(&a->waiting)) { InsertTailList(&a->queue, RemoveHeadList(&a->waiting)); n++; }
    KeReleaseSpinLock(&a->qlock, q);
    if (n) KeReleaseSemaphore(&a->qsem, 0, n, FALSE);
    return n;
}

/* Closing a program takes some free memory, and so does everything else Windows
 * has to do for that. The stash provides it when there is none left. */
static void stash_release(adapter *a, ULONG n)
{
    while (n-- && a->stash) {
        void *p = a->stash;
        a->stash = *(void **)p;
        a->stash_n--;
        ExFreePoolWithTag(p, XR_TAG);
    }
}

static void stash_fill(adapter *a, ULONG n)
{
    while (n-- && a->stash_n < a->stash_max) {
        void **p = (void **)xr_block_alloc();
        if (!p) return;
        *p = a->stash;
        a->stash = p;
        a->stash_n++;
    }
}

/* Keeps the reserve full, retries writes that found no memory, and compacts
 * when blocks are poorly filled. */
static KSTART_ROUTINE maint_main;
static VOID maint_main(PVOID ctx)
{
    adapter *a = (adapter *)ctx;
    LARGE_INTEGER t;
    int64_t last_nomem = 0;
    int64_t base = 0;
    ULONGLONG next = 0, retry = 0, dry = 0, released = 0;
    t.QuadPart = -10000ll * RETRY_MS;
    KeSetPriorityThread(KeGetCurrentThread(), LOW_REALTIME_PRIORITY);
    while (!a->stop) {
        xr_stats st;
        ULONGLONG now;
        int64_t gain;
        int full;
        KeWaitForSingleObject(&a->maint, Executive, KernelMode, FALSE, &t);
        if (KeReadStateEvent(a->full) && a->stash) {
            now = KeQueryInterruptTime();
            if (now - released >= STASH_STEP_MS * 10000ull) { stash_release(a, STASH_STEP); released = now; }
            full = 0;                   /* leave that memory to Windows */
        } else {
            /* Also once the stash is spent: a program cannot finish closing
             * while writes of its pages are still waiting for memory. */
            full = xr_refill(a->store);
            if (full && !KeReadStateEvent(a->full) && !KeReadStateEvent(a->low)) stash_fill(a, STASH_STEP);
        }
        now = KeQueryInterruptTime();
        xr_get_stats(a->store, &st);
        /* Low memory alone is normal while swapping. It is only hopeless when
         * the reserve does not grow back and storing pages no longer frees
         * more memory than it takes, because the data does not compress. */
        gain = (st.pages_zstd + st.pages_raw + st.pages_fill) * XR_PAGE - (st.mem_bytes - st.reserve_bytes);
        if (full || st.reserve_bytes > (int64_t)(g_cfg.reserve_mb * MB / 2) || !dry || gain > base + 4 * (int64_t)MB) {
            dry = now;
            base = gain;
        } else if (now - dry > FULL_MS * 10000ull) {
            KeSetEvent(a->full, 0, FALSE);
        }
        if (now >= retry || st.reserve_bytes > (int64_t)MB) { requeue_waiting(a); retry = now + RETRY_MS * 10000ull; }
        if (now < next) continue;
        if (st.err_nomem != last_nomem ||
            st.mem_bytes - st.reserve_bytes > st.compr_bytes + st.compr_bytes / 4 + 16 * (int64_t)MB) {
            xr_compact(a->store);
            last_nomem = st.err_nomem;
            next = now + 2500000;               /* at most every 250 ms */
        }
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* ---- adapter life cycle -------------------------------------------------- */

static void adapter_stop(adapter *a)
{
    ULONG i;
    if (!a->store) return;
    InterlockedExchange(&a->stop, 1);
    KeReleaseSemaphore(&a->qsem, 0, MAX_WORKERS, FALSE);
    KeSetEvent(&a->maint, 0, FALSE);
    for (i = 0; i < MAX_WORKERS; i++) {
        if (a->workers[i].thread) {
            KeWaitForSingleObject(a->workers[i].thread, Executive, KernelMode, FALSE, NULL);
            ObDereferenceObject(a->workers[i].thread);
        }
        xr_worker_destroy(a->workers[i].w);
        xr_worker_destroy(a->direct[i]);
    }
    if (a->maint_thread) {
        KeWaitForSingleObject(a->maint_thread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(a->maint_thread);
    }
    xr_destroy(a->store);
    stash_release(a, MAXULONG);
    if (a->map) ExFreePoolWithTag(a->map, XR_TAG);
    if (a->full_handle) ZwClose(a->full_handle);
    if (a->low_handle) ZwClose(a->low_handle);
    RtlZeroMemory(a, sizeof *a);
}

static PETHREAD start_thread(PKSTART_ROUTINE fn, void *ctx)
{
    HANDLE h;
    PETHREAD t = NULL;
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    if (!NT_SUCCESS(PsCreateSystemThread(&h, THREAD_ALL_ACCESS, &oa, NULL, NULL, fn, ctx))) return NULL;
    ObReferenceObjectByHandle(h, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (PVOID *)&t, NULL);
    ZwClose(h);
    return t;
}

static uint64_t ram_bytes(void)
{
    uint64_t total = 0;
    PPHYSICAL_MEMORY_RANGE r = MmGetPhysicalMemoryRanges();
    ULONG i;
    if (!r) return 0;
    for (i = 0; r[i].BaseAddress.QuadPart || r[i].NumberOfBytes.QuadPart; i++) total += r[i].NumberOfBytes.QuadPart;
    ExFreePool(r);
    return total;
}

static ULONG find_adapter(PVOID ext, PVOID hw, PVOID bus, PVOID lower, PCHAR arg, PPORT_CONFIGURATION_INFORMATION ci, PBOOLEAN again)
{
    adapter *a = (adapter *)ext;
    uint64_t bytes;
    ULONG i;
    UNICODE_STRING full = RTL_CONSTANT_STRING(XRAM_FULL_EVENT);
    UNICODE_STRING low = RTL_CONSTANT_STRING(L"\\KernelObjects\\LowMemoryCondition");
    UNREFERENCED_PARAMETER(hw); UNREFERENCED_PARAMETER(bus); UNREFERENCED_PARAMETER(lower); UNREFERENCED_PARAMETER(arg);

    *again = FALSE;
    ci->VirtualDevice = TRUE;
    ci->MaximumTransferLength = MAX_TRANSFER;
    ci->NumberOfPhysicalBreaks = MAX_TRANSFER / PAGE_SIZE + 1;
    ci->AlignmentMask = FILE_LONG_ALIGNMENT;
    ci->NumberOfBuses = 1;
    ci->MaximumNumberOfTargets = 1;
    ci->MaximumNumberOfLogicalUnits = 1;
    ci->ScatterGather = TRUE;
    ci->Master = TRUE;
    ci->CachesData = FALSE;
    ci->SynchronizationModel = StorSynchronizeFullDuplex;
    if (a->store) return SP_RETURN_FOUND;       /* restarted: keep the contents */

    bytes = g_cfg.size_mb ? g_cfg.size_mb * MB : ram_bytes() / 100 * g_cfg.percent;
    bytes -= bytes % MB;
    if (bytes < 32 * MB) return SP_RETURN_ERROR;
    KeInitializeSpinLock(&a->qlock);
    InitializeListHead(&a->queue);
    InitializeListHead(&a->waiting);
    KeInitializeSemaphore(&a->qsem, 0, MAXLONG);
    KeInitializeEvent(&a->maint, SynchronizationEvent, FALSE);
    a->pages = bytes / XR_PAGE;
    a->stash_max = (ULONG)(min(ram_bytes() / 32 / MB, STASH_MAX_MB) * (MB / XR_BLOCK));
    if (xr_create(&a->store, a->pages, g_cfg.limit_mb * MB, g_cfg.reserve_mb * MB) != XR_OK) { a->store = NULL; return SP_RETURN_ERROR; }
    a->full = IoCreateNotificationEvent(&full, &a->full_handle);
    if (!a->full) a->full_handle = NULL;
    a->low = IoCreateNotificationEvent(&low, &a->low_handle);
    if (!a->low) a->low_handle = NULL;
    if (!a->full || !a->low) { adapter_stop(a); return SP_RETURN_ERROR; }
    KeClearEvent(a->full);
    KeInitializeMutex(&a->map_lock, 0);
    a->map = (ULONG *)ExAllocatePool2(POOL_FLAG_NON_PAGED, (a->pages + 31) / 32 * 8, XR_TAG);
    if (!a->map) { adapter_stop(a); return SP_RETURN_ERROR; }

    a->nworkers = KeQueryActiveProcessorCountEx(ALL_PROCESSOR_GROUPS);
    if (a->nworkers > MAX_WORKERS) a->nworkers = MAX_WORKERS;
    for (i = 0; i < a->nworkers; i++) {
        worker_t *w = &a->workers[i];
        w->a = a;
        w->w = xr_worker_create((int)g_cfg.level);
        if (w->w) w->thread = start_thread(worker_main, w);
        if (!w->thread) { adapter_stop(a); return SP_RETURN_ERROR; }
    }
    for (i = 0; i < a->nworkers; i++) if ((a->direct[i] = xr_worker_create((int)g_cfg.level)) == NULL) { adapter_stop(a); return SP_RETURN_ERROR; }
    a->maint_thread = start_thread(maint_main, a);
    if (!a->maint_thread) { adapter_stop(a); return SP_RETURN_ERROR; }
    return SP_RETURN_FOUND;
}

static BOOLEAN hw_initialize(PVOID ext) { UNREFERENCED_PARAMETER(ext); return TRUE; }

/* Fail what is still queued; requests already with a worker finish by themselves. */
static BOOLEAN hw_reset(PVOID ext, ULONG path)
{
    adapter *a = (adapter *)ext;
    PSCSI_REQUEST_BLOCK srb;
    UNREFERENCED_PARAMETER(path);
    if (!a->store) return TRUE;
    requeue_waiting(a);
    while ((srb = dequeue(a)) != NULL) complete(a, srb, SRB_STATUS_BUS_RESET);
    return TRUE;
}

static BOOLEAN hw_start_io(PVOID ext, PSCSI_REQUEST_BLOCK srb)
{
    adapter *a = (adapter *)ext;
    UCHAR b[32] = { 0 }, st;
    srb_ext *x;
    KIRQL q;

    srb->ScsiStatus = SCSISTAT_GOOD;
    switch (srb->Function) {
    case SRB_FUNCTION_EXECUTE_SCSI: break;
    case SRB_FUNCTION_IO_CONTROL: complete(a, srb, io_control(a, srb)); return TRUE;
    case SRB_FUNCTION_RESET_BUS:
    case SRB_FUNCTION_RESET_DEVICE:
    case SRB_FUNCTION_RESET_LOGICAL_UNIT: hw_reset(ext, 0); complete(a, srb, SRB_STATUS_SUCCESS); return TRUE;
    case SRB_FUNCTION_FLUSH:
    case SRB_FUNCTION_SHUTDOWN:
    case SRB_FUNCTION_PNP:
    case SRB_FUNCTION_POWER: complete(a, srb, SRB_STATUS_SUCCESS); return TRUE;
    default: complete(a, srb, SRB_STATUS_INVALID_REQUEST); return TRUE;
    }
    if (srb->PathId || srb->TargetId || srb->Lun) { complete(a, srb, SRB_STATUS_NO_DEVICE); return TRUE; }

    switch (srb->Cdb[0]) {
    case SCSIOP_READ: case SCSIOP_WRITE: case SCSIOP_READ12: case SCSIOP_WRITE12:
    case SCSIOP_READ16: case SCSIOP_WRITE16: case SCSIOP_UNMAP:
        x = (srb_ext *)srb->SrbExtension;
        x->srb = srb;
        x->done = 0;
        x->deadline = 0;
        st = PENDING;
        if (srb->Cdb[0] == SCSIOP_READ) st = direct_read(a, srb, be32(srb->Cdb + 2), (uint32_t)srb->Cdb[7] << 8 | srb->Cdb[8]);
        else if (srb->Cdb[0] == SCSIOP_READ16) st = direct_read(a, srb, be64(srb->Cdb + 2), be32(srb->Cdb + 10));
        if (st != PENDING) break;
        KeAcquireSpinLock(&a->qlock, &q);
        InsertTailList(&a->queue, &x->link);
        KeReleaseSpinLock(&a->qlock, q);
        KeReleaseSemaphore(&a->qsem, IO_DISK_INCREMENT, 1, FALSE);
        return TRUE;
    case SCSIOP_TEST_UNIT_READY: case SCSIOP_START_STOP_UNIT: case SCSIOP_MEDIUM_REMOVAL:
    case SCSIOP_SYNCHRONIZE_CACHE: case SCSIOP_SYNCHRONIZE_CACHE16:
    case SCSIOP_VERIFY: case SCSIOP_VERIFY16:
        srb->DataTransferLength = 0;
        st = SRB_STATUS_SUCCESS;
        break;
    case SCSIOP_INQUIRY: st = inquiry(srb); break;
    case SCSIOP_READ_CAPACITY:
        put32(b, a->pages - 1 > 0xFFFFFFFE ? 0xFFFFFFFF : (uint32_t)(a->pages - 1));
        put32(b + 4, XR_PAGE);
        st = reply(srb, b, 8);
        break;
    case SCSIOP_READ_CAPACITY16:
        put64(b, a->pages - 1);
        put32(b + 8, XR_PAGE);
        b[14] = 0xC0;                           /* thin; unmapped reads as zero */
        st = reply(srb, b, 32);
        break;
    case SCSIOP_MODE_SENSE:   b[0] = 3; st = reply(srb, b, 4); break;
    case SCSIOP_MODE_SENSE10: b[1] = 6; st = reply(srb, b, 8); break;
    case SCSIOP_REPORT_LUNS:  b[3] = 8; st = reply(srb, b, 16); break;
    default: st = sense(srb, 5, 0x20, 0);
    }
    complete(a, srb, st);
    return TRUE;
}

/* Contents are only released on removal, never on a power change. */
static SCSI_ADAPTER_CONTROL_STATUS hw_control(PVOID ext, SCSI_ADAPTER_CONTROL_TYPE type, PVOID param)
{
    UNREFERENCED_PARAMETER(ext);
    if (type == ScsiQuerySupportedControlTypes) {
        PSCSI_SUPPORTED_CONTROL_TYPE_LIST l = (PSCSI_SUPPORTED_CONTROL_TYPE_LIST)param;
        if (l->MaxControlType > ScsiQuerySupportedControlTypes) l->SupportedTypeList[ScsiQuerySupportedControlTypes] = TRUE;
        if (l->MaxControlType > ScsiStopAdapter) l->SupportedTypeList[ScsiStopAdapter] = TRUE;
        if (l->MaxControlType > ScsiRestartAdapter) l->SupportedTypeList[ScsiRestartAdapter] = TRUE;
    }
    return ScsiAdapterControlSuccess;
}

static VOID hw_free(PVOID ext) { adapter_stop((adapter *)ext); }

static void read_config(PUNICODE_STRING path)
{
    static const struct { PCWSTR name; ULONG *v, lo, hi; } p[] = {
        { L"SizePercent", &g_cfg.percent, 1, 400 }, { L"SizeMB", &g_cfg.size_mb, 0, 1024 * 1024 },
        { L"LimitMB", &g_cfg.limit_mb, 0, 1024 * 1024 }, { L"ReserveMB", &g_cfg.reserve_mb, 1, 4096 },
        { L"Level", &g_cfg.level, 1, 3 },
    };
    OBJECT_ATTRIBUTES oa;
    HANDLE svc, h;
    UNICODE_STRING sub = RTL_CONSTANT_STRING(L"Parameters");
    ULONG i;
    InitializeObjectAttributes(&oa, path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (!NT_SUCCESS(ZwOpenKey(&svc, KEY_READ, &oa))) return;
    InitializeObjectAttributes(&oa, &sub, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, svc, NULL);
    if (NT_SUCCESS(ZwOpenKey(&h, KEY_READ, &oa))) {
        for (i = 0; i < RTL_NUMBER_OF(p); i++) {
            UCHAR buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + 8];
            KEY_VALUE_PARTIAL_INFORMATION *v = (KEY_VALUE_PARTIAL_INFORMATION *)buf;
            UNICODE_STRING name;
            ULONG n;
            RtlInitUnicodeString(&name, p[i].name);
            if (NT_SUCCESS(ZwQueryValueKey(h, &name, KeyValuePartialInformation, v, sizeof buf, &n)) &&
                v->Type == REG_DWORD && v->DataLength == 4) {
                ULONG x = *(ULONG UNALIGNED *)v->Data;
                if (x >= p[i].lo && x <= p[i].hi) *p[i].v = x;
            }
        }
        ZwClose(h);
    }
    ZwClose(svc);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING path)
{
    VIRTUAL_HW_INITIALIZATION_DATA d;
    read_config(path);
    RtlZeroMemory(&d, sizeof d);
    d.HwInitializationDataSize = sizeof d;
    d.AdapterInterfaceType = Internal;
    d.HwInitialize = hw_initialize;
    d.HwStartIo = hw_start_io;
    d.HwFindAdapter = find_adapter;
    d.HwResetBus = hw_reset;
    d.HwAdapterControl = hw_control;
    d.HwFreeAdapterResources = hw_free;
    d.HwProcessServiceRequest = process_service;
    d.DeviceExtensionSize = sizeof(adapter);
    d.SrbExtensionSize = sizeof(srb_ext);
    d.MapBuffers = STOR_MAP_NON_READ_WRITE_BUFFERS;
    d.TaggedQueuing = TRUE;
    d.AutoRequestSense = TRUE;
    d.MultipleRequestPerLu = TRUE;
    return StorPortInitialize(drv, path, (PHW_INITIALIZATION_DATA)&d, NULL);
}
