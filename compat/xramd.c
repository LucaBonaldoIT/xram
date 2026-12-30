/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Luca Bonaldo */
/* xram without a driver of its own, for PCs with Secure Boot.
 *
 * Windows includes a signed iSCSI driver that turns a network service into a
 * disk. This program is that service, on this PC only, and keeps the contents
 * of the disk in the xram engine. The pagefile then goes on that disk.
 *
 * This program must never wait for its own pagefile, so nothing it needs may be
 * paged out: the data is in physical pages that Windows cannot page (AWE), the
 * rest is locked, and all of it is allocated before the disk appears.
 *
 * It runs as two processes. The engine only answers requests: after its start
 * it makes no calls that could load, allocate, log or start threads, as each of
 * those can wait for a paged-out page while holding a lock that the engine
 * needs. The manager does everything else.
 *
 * iSCSI: RFC 7143, one session with several connections. When Windows runs out
 * of memory it can drop a connection, and what it needs to connect again may be
 * paged out, on this very disk. The other connections then still serve it. */
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <mswsock.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include "../tools/swap.h"
#include "../tools/dict.h"
#include "kdump.h"
#include "top.h"
#include <psapi.h>
#include <winioctl.h>
#define ISDSC_STATUS ULONG          /* missing from the SDK header */
#define ISDSC_API __stdcall
#include <iscsidsc.h>
#include <stdlib.h>
#include <io.h>

#define IQN "iqn.2026-01.io.github.lucabonaldoit:xram"
#define IQN_W L"iqn.2026-01.io.github.lucabonaldoit:xram"
#ifndef PORT
#define PORT 3260
#endif
#define SLOTS 32u                   /* more than WINDOW, for what a lost connection leaves */
#define WINDOW 16u                  /* requests Windows may have open; each needs network buffers */
#define XFER (1u << 20)             /* largest request */
#define SEG (256u << 10)            /* largest data segment, and burst */
#define MAX_UNMAP_BLOCKS 65536u
/* A write that finds no memory waits for some, but only few may, and not for
 * long: they take the places of reads, which need no memory, and without which
 * no program can close. Windows keeps the data of a failed write, and retries. */
#define NOMEM_MS 2000
#define NOMEM_WAITING 2

/* ---- settings ------------------------------------------------------------ */

#define SETTINGS L"SOFTWARE\\xram"
/* The first choice, or def, is what holds if nothing was set. Stored plus one,
 * so that 0 means not set. They are read when xramd starts. */
enum { S_LEVEL, S_DICT, S_RELEASE, S_FULL, S_SWAP, S_MESSAGE, S_COUNT };
static const struct { const char *name; const wchar_t *reg; int min, max, def; const char *choices, *help; } g_setting[S_COUNT] = {
    { "level", L"Level", 1, 9, 1, NULL, "zstd level: higher takes less memory, but more time" },
    { "dictionary", L"Dictionary", 0, 1, 1, "off|on", "learn from memory in use, to compress better" },
    { "release", L"Release", 0, 3, 2, "off|relaxed|normal|eager", "how soon memory of closed programs is given back" },
    { "when-full", L"WhenFull", 0, 2, 2, "off|late|early", "when to close the largest program; off: Windows can crash" },
    { "swappiness", L"Swappiness", 0, 3, 0, "off|normal|high|max", "move memory out early; normal: of idle programs, when RAM runs low; high: always; max: of all programs" },
    { "message", L"Message", 0, 1, 1, "off|on", "say so when a program was closed" },
};
static int g_set[S_COUNT];

static void read_settings(void)
{
    int i;
    DWORD n = sizeof g_protect;
    for (i = 0; i < S_COUNT; i++) {
        DWORD v = 0, k = sizeof v;
        g_set[i] = g_setting[i].def;
        if (!RegGetValueW(HKEY_LOCAL_MACHINE, SETTINGS, g_setting[i].reg, RRF_RT_REG_DWORD, NULL, &v, &k) && v && (int)v - 1 >= g_setting[i].min && (int)v - 1 <= g_setting[i].max) g_set[i] = (int)v - 1;
    }
    if (RegGetValueW(HKEY_LOCAL_MACHINE, SETTINGS, L"Protect", RRF_RT_REG_SZ, NULL, g_protect, &n)) g_protect[0] = 0;
    g_message = g_set[S_MESSAGE];
}

/* ---- memory that cannot be paged out ------------------------------------ */

static BYTE *g_window;              /* address space for blocks, 64 KiB each */
static ULONG_PTR g_window_n;
static SRWLOCK g_window_lock = SRWLOCK_INIT;
static uint32_t *g_window_free;     /* stack of free places */
static ULONG_PTR *g_frames;         /* page frame numbers, 16 per place */
static __declspec(thread) int t_may_allocate;

static void die(const wchar_t *what) { exit(fail(what)); }

/* Page frame numbers of what xr_big_alloc gave out: needed to give it back. */
typedef struct big { struct big *next; void *p; ULONG_PTR pages, frame[1]; } big;
static big *g_big;
static SRWLOCK g_big_lock = SRWLOCK_INIT;

void *xr_big_alloc(size_t n)
{
    ULONG_PTR pages = (n + XR_PAGE - 1) / XR_PAGE, got = pages;
    big *b = (big *)malloc(sizeof *b + pages * sizeof *b->frame);
    void *p = VirtualAlloc(NULL, pages * XR_PAGE, MEM_RESERVE | MEM_PHYSICAL, PAGE_READWRITE);
    if (!b || !p) goto fail;
    if (!AllocateUserPhysicalPages(GetCurrentProcess(), &got, b->frame)) goto fail;
    if (got != pages || !MapUserPhysicalPages(p, pages, b->frame)) { FreeUserPhysicalPages(GetCurrentProcess(), &got, b->frame); goto fail; }
    memset(p, 0, pages * XR_PAGE);
    b->p = p;
    b->pages = pages;
    AcquireSRWLockExclusive(&g_big_lock);
    b->next = g_big;
    g_big = b;
    ReleaseSRWLockExclusive(&g_big_lock);
    return p;
fail:
    if (p) VirtualFree(p, 0, MEM_RELEASE);
    free(b);
    return NULL;
}
void xr_big_free(void *p, size_t n)
{
    big **at, *b;
    (void)n;
    AcquireSRWLockExclusive(&g_big_lock);
    for (at = &g_big; *at && (*at)->p != p; at = &(*at)->next) {}
    b = *at;
    if (b) *at = b->next;
    ReleaseSRWLockExclusive(&g_big_lock);
    if (!b) return;
    MapUserPhysicalPages(p, b->pages, NULL);
    FreeUserPhysicalPages(GetCurrentProcess(), &b->pages, b->frame);
    VirtualFree(p, 0, MEM_RELEASE);
    free(b);
}

/* As in the driver, only the maintenance thread takes memory from Windows. */
/* Windows promises programs no more memory than RAM and pagefile together, and
 * memory held here counts as well. If it takes the last of that, Windows' own
 * network code gets none, and then loses requests. */
#define LEAVE_COMMIT (256u << 20)
#define LEAVE_COMMIT_CLOSING (96u << 20)    /* while a program is being closed: that takes some writes */
static volatile LONG g_closing;
static int commit_left(void)
{
    static ULONGLONG checked;
    static int ok = 1;
    MEMORYSTATUSEX m = { sizeof m };
    ULONGLONG now = GetTickCount64();
    if (now - checked >= 10 && GlobalMemoryStatusEx(&m)) { ok = m.ullAvailPageFile > (g_closing ? LEAVE_COMMIT_CLOSING : LEAVE_COMMIT); checked = now; }
    return ok;
}

void *xr_block_alloc(void)
{
    ULONG_PTR n = 16;
    uint32_t i;
    if (!t_may_allocate || !commit_left()) return NULL;
    AcquireSRWLockExclusive(&g_window_lock);
    i = g_window_n ? g_window_free[--g_window_n] : 0xFFFFFFFF;
    ReleaseSRWLockExclusive(&g_window_lock);
    if (i == 0xFFFFFFFF) return NULL;
    if (AllocateUserPhysicalPages(GetCurrentProcess(), &n, g_frames + i * 16ull)) {
        if (n == 16 && MapUserPhysicalPages(g_window + (size_t)i * XR_BLOCK, 16, g_frames + i * 16ull)) return g_window + (size_t)i * XR_BLOCK;
        FreeUserPhysicalPages(GetCurrentProcess(), &n, g_frames + i * 16ull);
    }
    AcquireSRWLockExclusive(&g_window_lock);
    g_window_free[g_window_n++] = i;
    ReleaseSRWLockExclusive(&g_window_lock);
    return NULL;
}
void xr_block_free(void *p)
{
    uint32_t i = (uint32_t)(((BYTE *)p - g_window) / XR_BLOCK);
    ULONG_PTR n = 16;
    MapUserPhysicalPages(p, 16, NULL);
    FreeUserPhysicalPages(GetCurrentProcess(), &n, g_frames + i * 16ull);
    AcquireSRWLockExclusive(&g_window_lock);
    g_window_free[g_window_n++] = i;
    ReleaseSRWLockExclusive(&g_window_lock);
}
void xr_panic(const char *why, uint64_t a, uint64_t b) { say(L"xramd: internal error: %hs %llu %llu", why, a, b); TerminateProcess(GetCurrentProcess(), 9); }

static void memory_init(uint64_t pages)
{
    uint64_t n = pages / 16 * 5 / 4 + 4096, i;
    g_window = (BYTE *)VirtualAlloc(NULL, n * XR_BLOCK, MEM_RESERVE | MEM_PHYSICAL, PAGE_READWRITE);
    g_window_free = (uint32_t *)xr_big_alloc(n * sizeof *g_window_free);
    g_frames = (ULONG_PTR *)xr_big_alloc(n * 16 * sizeof *g_frames);
    if (!g_window || !g_window_free || !g_frames) die(L"allocate memory");
    for (i = 0; i < n; i++) g_window_free[i] = (uint32_t)(n - 1 - i);
    g_window_n = n;
}

/* Lock every module and all private memory that exists now. */
static void lock_everything(void)
{
    MEMORY_BASIC_INFORMATION m;
    BYTE *p = NULL;
    for (; VirtualQuery(p, &m, sizeof m) == sizeof m; p = (BYTE *)m.BaseAddress + m.RegionSize) {
        if (m.State != MEM_COMMIT || (m.Protect & (PAGE_NOACCESS | PAGE_GUARD)) || m.Type == MEM_MAPPED) continue;
        VirtualLock(m.BaseAddress, m.RegionSize);   /* fails for AWE memory, which needs none */
    }
}

/* ---- commands ------------------------------------------------------------ */

struct conn;
typedef struct spare { SOCKET s; OVERLAPPED ov; char addr[64]; volatile LONG used; } spare;     /* used: 1 to be closed, 2 closed, 3 serving */
typedef struct slot {
    struct slot *next;
    struct conn *conn;              /* on which it came, and is answered */
    uint8_t bhs[48];
    LONG session;                   /* generation of the connection that it belongs to */
    volatile LONG active;
    uint32_t itt, edtl, got;        /* data expected, data received */
    uint32_t r2t_sn, asked;         /* asked: end of what was solicited */
    uint32_t reply;                 /* bytes to send back */
    uint32_t done;                  /* pages already written */
    ULONGLONG since;                /* when memory first ran out */
    ULONGLONG came;
    LONG64 at;                      /* the same, in ticks */
    ULONGLONG checking;             /* since when released pages are being checked */
    uint8_t status, sense[18];
    uint8_t *data;
} slot;

static struct { uint64_t pages; xr_store *store; } g;
static slot g_slots[SLOTS];
static slot *g_free, *g_head, *g_tail;
static CRITICAL_SECTION g_q, g_session, g_table;
static CONDITION_VARIABLE g_cv, g_free_cv;
static HANDLE g_maint, g_full, g_low, g_stop;
static volatile LONG g_inflight, g_waiting, g_draining;

/* Command numbers count through the whole session, and can arrive out of order
 * as they come on different connections. seen: bit i for g_exp_cmd + i. The
 * commands themselves need no order: Windows never has two for the same page. */
static volatile uint32_t g_exp_cmd;
static uint64_t g_seen;
static uint16_t g_tsih;

#define CONNS 8                     /* at most; more than are used, for those that end */
#define USE_CONNS 4

typedef struct conn {
    SOCKET s;
    CRITICAL_SECTION send;
    uint32_t stat_sn, own_exp, peer_seg;
    volatile LONG generation, inflight, purge;
    volatile LONG life;             /* counts the connections that have ended here */
    volatile LONG told;             /* life + 1 of the connection that was told to end */
    volatile LONG idle;             /* waits for a request */
    volatile LONG mode;             /* 0 not logged in, 1 disk, 2 discovery */
    volatile LONG busy;
    uint16_t cid;
    slot *by_itt[SLOTS];            /* commands still receiving data */
    xr_worker *direct;
    HANDLE wake;
    struct spare *from;
    char in[16384];
    uint8_t text[8192];
} conn;
static conn g_conn[CONNS];
/* At level 2, Windows replaces a lost connection. Below that it ends the whole
 * session, and all of its connections. */
#define RECOVERY 2

/* Memory shared by the two processes. The manager sets op and signals request;
 * the engine does it, clears op and signals done. */
enum { OP_BEGIN = 1, OP_DROP, OP_DICT };
typedef struct {
    xr_stats stats;                 /* copied by the engine several times a second */
    volatile LONG64 gaps, net_retries;
    volatile ULONGLONG early_avail; /* free RAM when memory was found nearly full */
    volatile ULONGLONG least_commit;    /* least that Windows had left to promise */
    volatile LONG net_error, sessions, bad_request;
    volatile LONG rehearse, largest;
    volatile LONG alive, least_alive;   /* connections now, and fewest since all were up */
    volatile DWORD service_pid;         /* of Windows' iSCSI service */
    volatile LONG alarm_dry, alarm_early, alarm_old;
    struct { LONG early; uint64_t avail, commit, mem, reserve, stored, compr, raw; } why;   /* at the last alarm */
    volatile LONG seen_pid, seen_error;
    volatile LONG offered, refused;     /* most connections Windows wants; code line of the last failed login */
    volatile LONG repeated, again, recovered, reassigned, last_reset, erl, added, add_error;
    volatile LONG resets, closed;       /* reset requests; code line where the last connection ended */
    volatile LONG64 reads, t_work, t_lock, t_send, at_once, handed, by_conn[8];   /* where the time of reads goes */
    volatile LONG slowest, slowest_idle;    /* ms: longest request, longest time without any while connected */
    volatile LONG op;
    uint32_t scan;
    uint64_t dropped;
    volatile LONG64 saved;              /* bytes, by compressing again */
    volatile ULONGLONG lend_until;      /* the engine gives up its stash until then, for a snapshot */
    volatile LONG lent;
    uint32_t dict_bytes, dict_result;
    uint8_t dict[XRAM_DICT_MAX];
    volatile LONG check;            /* CHECK_ below: were these released pages in use? */
    uint64_t check_lba;
    uint32_t check_bits[XFER / XR_PAGE / 32];
    volatile LONG64 checked;
    uint32_t free_map[1];           /* one bit per page of the disk */
} shared;
static shared *g_shared;
static HANDLE g_request, g_done, g_check;
enum { CHECK_NONE, CHECK_FILLING, CHECK_ASKED, CHECK_FREE, CHECK_IN_USE };
#define CHECK_MS 10000

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static uint64_t be64(const uint8_t *p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

/* With memory full, Windows can fail to send or receive for lack of buffers.
 * That passes; losing the connection would not. */
static int no_buffers(void)
{
    int e = WSAGetLastError();
    if (e != WSAENOBUFS && e != WSA_NOT_ENOUGH_MEMORY) { g_shared->net_error = e; return 0; }
    InterlockedIncrement64(&g_shared->net_retries);
    Sleep(1);
    return 1;
}

static void slot_free_(slot *c);
static void left(conn *k) { InterlockedDecrement(&k->inflight); InterlockedDecrement(&g_inflight); }

/* Forget commands that were still receiving data. Only on the connection's thread. */
static void forget(conn *k, int all)
{
    int i;
    for (i = 0; i < SLOTS; i++) {
        slot *c = k->by_itt[i];
        if (c && (all || c->session != k->generation)) { k->by_itt[i] = NULL; left(k); slot_free_(c); }
    }
}
static HANDLE g_accepted, g_respare;
static int receiving(conn *k) { int i, n = 0; for (i = 0; i < SLOTS; i++) n += k->by_itt[i] != NULL; return n; }

/* Afterwards no request received so far on this connection will change anything. */
static void cancel(conn *k)
{
    InterlockedIncrement(&g_draining);
    EnterCriticalSection(&k->send);
    k->generation++;
    LeaveCriticalSection(&k->send);
    forget(k, 1);
    while (k->inflight) Sleep(1);
    InterlockedDecrement(&g_draining);
}

/* The same for the whole session, on behalf of connection me. */
static void cancel_session(conn *me)
{
    int i;
    cancel(me);
    for (i = 0; i < CONNS; i++) {
        conn *k = &g_conn[i];
        LONG life = k->life;
        if (k == me || k->mode != 1) continue;
        EnterCriticalSection(&k->send);
        k->generation++;
        LeaveCriticalSection(&k->send);
        InterlockedExchange(&k->purge, 1);      /* its own thread forgets the rest */
        while (k->life == life && k->inflight > receiving(k)) Sleep(1);
    }
}

/* On which connection the latest command numbers came. */
static struct { uint32_t sn; conn *on; LONG life; } g_from[256];

/* A command number has arrived. Returns 0 if the command is to be ignored, as
 * it had arrived before. But if that was on a connection that has ended since,
 * its answer may be lost, or it was never carried out: then it is sent again
 * with the same number, and has to be answered. */
static int number(conn *k, uint32_t sn)
{
    uint32_t d, i = sn % ARRAYSIZE(g_from);
    int fresh;
    EnterCriticalSection(&g_session);
    d = sn - g_exp_cmd;
    fresh = d < 64 && !(g_seen >> d & 1);
    if (fresh) {
        g_seen |= 1ull << d;
        while (g_seen & 1) { g_seen >>= 1; g_exp_cmd++; }
    } else if (g_from[i].on && g_from[i].sn == sn && g_from[i].life != g_from[i].on->life) {
        fresh = 1;
        InterlockedIncrement(&g_shared->again);
    } else InterlockedIncrement(&g_shared->repeated);
    if (fresh) { g_from[i].sn = sn; g_from[i].on = k; g_from[i].life = k->life; }
    LeaveCriticalSection(&g_session);
    return fresh;
}

/* Have the other connections taken in all that has arrived? With memory full,
 * one can wait long for a free slot, with more commands behind it. */
static int all_read(conn *me)
{
    int i;
    for (i = 0; i < CONNS; i++) {
        conn *k = &g_conn[i];
        u_long more = 0;
        if (k == me || k->mode != 1) continue;
        if (!k->idle || (!ioctlsocket(k->s, FIONREAD, &more) && more)) return 0;
    }
    return 1;
}

static int recv_all(SOCKET s, void *p, uint32_t n)
{
    char *c = (char *)p;
    while (n) {
        int r = recv(s, c, (int)n, 0);
        if (r < 0 && no_buffers()) continue;
        if (r <= 0) return 0;
        c += r; n -= r;
    }
    return 1;
}

/* Header and data in one call. k->send is held. */
static int send_pdu(conn *c, uint8_t *h, const void *data, uint32_t n)
{
    static char zero[4];
    WSABUF b[3];
    DWORD sent, want = 48 + ((n + 3) & ~3u), k = 1;
    h[5] = (uint8_t)(n >> 16); h[6] = (uint8_t)(n >> 8); h[7] = (uint8_t)n;
    b[0].buf = (char *)h; b[0].len = 48;
    if (n) { b[k].buf = (char *)data; b[k++].len = n; }
    if (n & 3) { b[k].buf = zero; b[k++].len = 4 - (n & 3); }
    while (WSASend(c->s, b, k, &sent, 0, NULL, NULL)) if (!no_buffers()) return 0;
    return sent == want;
}

static void put_sn(conn *k, uint8_t *h, int advance)
{
    uint32_t e = k->mode == 2 ? k->own_exp : g_exp_cmd;
    put32(h + 24, k->stat_sn);
    if (advance) k->stat_sn++;
    put32(h + 28, e);
    put32(h + 32, e + WINDOW - 1 - min(WINDOW, (uint32_t)g_inflight));
}

static void fail_cmd(slot *c, uint8_t key, uint8_t asc, uint8_t ascq)
{
    memset(c->sense, 0, sizeof c->sense);
    c->sense[0] = 0x70; c->sense[2] = key; c->sense[7] = 10; c->sense[12] = asc; c->sense[13] = ascq;
    c->status = 2;
    c->reply = 0;
}

static void slot_free_(slot *c)
{
    c->active = 0;
    EnterCriticalSection(&g_q);
    c->next = g_free;
    g_free = c;
    LeaveCriticalSection(&g_q);
    WakeConditionVariable(&g_free_cv);
}

static LONG64 ticks(void) { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }

static void finish(slot *c)
{
    LONG64 t0 = ticks(), t1, t2;
    int read = c->reply && (c->bhs[32] == 0x28 || c->bhs[32] == 0x88);
    conn *k = c->conn;
    uint8_t h[48];
    uint32_t off = 0, sn = 0, moved = (c->bhs[1] & 0x40) ? c->reply : c->got;
    uint8_t residual = moved < c->edtl ? 2 : 0;
    if (c->since) { c->since = 0; InterlockedDecrement(&g_waiting); }
    { LONG ms = (LONG)(GetTickCount64() - c->came); if (ms > g_shared->slowest) g_shared->slowest = ms; }
    EnterCriticalSection(&k->send);
    t1 = ticks();
    InterlockedDecrement(&g_inflight);
    if (c->session != k->generation) goto out;      /* that connection is gone */
    while (c->status == 0 && off < c->reply) {
        uint32_t n = min(c->reply - off, min(k->peer_seg, SEG));
        int last = off + n == c->reply;
        memset(h, 0, 48);
        h[0] = 0x25;
        h[1] = last ? 0x81 | residual : 0;
        put32(h + 16, c->itt);
        put32(h + 20, 0xFFFFFFFF);
        put_sn(k, h, last);
        if (!last) put32(h + 24, 0);
        put32(h + 36, sn++);
        put32(h + 40, off);
        if (last) put32(h + 44, c->edtl - moved);
        if (!send_pdu(k, h, c->data + off, n)) break;
        off += n;
    }
    if (c->status || !c->reply) {
        uint8_t s[20] = { 0, 18 };
        memset(h, 0, 48);
        h[0] = 0x21;
        h[1] = 0x80 | residual;
        h[3] = c->status;
        put32(h + 16, c->itt);
        put_sn(k, h, 1);
        put32(h + 44, c->edtl - moved);
        memcpy(s + 2, c->sense, 18);
        send_pdu(k, h, s, c->status ? 20 : 0);
    }
out:
    LeaveCriticalSection(&k->send);
    if (read) {
        t2 = ticks();
        InterlockedIncrement64(&g_shared->reads);
        InterlockedAdd64(&g_shared->t_work, t0 - c->at);
        InterlockedAdd64(&g_shared->t_lock, t1 - t0);
        InterlockedAdd64(&g_shared->t_send, t2 - t1);
        InterlockedAdd64(&g_shared->at_once, g_inflight);
        InterlockedIncrement64(&g_shared->by_conn[k - g_conn]);
    }
    slot_free_(c);
    InterlockedDecrement(&k->inflight);
}

static void reply(slot *c, const void *p, uint32_t n) { c->reply = min(n, c->edtl); memcpy(c->data, p, c->reply); }

static void inquiry(slot *c, const uint8_t *cdb)
{
    uint8_t b[64] = { 0 };
    uint32_t n;
    if (!(cdb[1] & 1)) {
        b[2] = 6; b[3] = 2; b[4] = 31; b[7] = 2;
        memcpy(b + 8, XRAM_VENDOR XRAM_PRODUCT "0001", 28);
        reply(c, b, 36);
        return;
    }
    b[1] = cdb[2];
    switch (cdb[2]) {
    case 0x00: { static const uint8_t pages[] = { 0x00, 0x80, 0x83, 0xB0, 0xB1, 0xB2 }; n = sizeof pages; memcpy(b + 4, pages, n); break; }
    case 0x80: n = 8; memcpy(b + 4, "XRAM0001", n); break;
    case 0x83: b[4] = 2; b[5] = 1; b[7] = 16; memcpy(b + 8, XRAM_VENDOR "disk0001", 16); n = 20; break;
    case 0xB0: put32(b + 8, XFER / XR_PAGE); put32(b + 20, MAX_UNMAP_BLOCKS); put32(b + 24, 256); put32(b + 28, 1); n = 60; break;
    case 0xB1: b[5] = 1; n = 60; break;
    case 0xB2: b[5] = 0x84; b[6] = 2; n = 4; break;
    default: fail_cmd(c, 5, 0x24, 0); return;
    }
    b[3] = (uint8_t)n;
    reply(c, b, n + 4);
}

/* Returns 0 if the command has to wait for memory. */
/* A released page was read. That is harmless if nobody wants its contents: the
 * manager finds out from a new dump, while the request waits. */
static int check_released(slot *c, uint64_t lba, uint32_t n)
{
    ULONGLONG now = GetTickCount64();
    LONG r;
    uint32_t i;
    if (!c->checking) {
        if (InterlockedCompareExchange(&g_shared->check, CHECK_FILLING, CHECK_NONE) != CHECK_NONE) return -1;
        memset(g_shared->check_bits, 0, sizeof g_shared->check_bits);
        for (i = 0; i < n; i++) if (xr_is_dropped(g.store, lba + i)) g_shared->check_bits[i / 32] |= 1u << (i % 32);
        g_shared->check_lba = lba;
        c->checking = now;
        InterlockedExchange(&g_shared->check, CHECK_ASKED);
        SetEvent(g_check);
        return -1;
    }
    r = g_shared->check;
    if (r == CHECK_ASKED && now - c->checking < CHECK_MS) return -1;
    InterlockedExchange(&g_shared->check, CHECK_NONE);
    c->checking = 0;
    if (r != CHECK_FREE) return 0;
    InterlockedIncrement64(&g_shared->checked);
    return 1;
}

static int read_write(slot *c, xr_worker *w, uint64_t lba, uint32_t n, int write)
{
    uint32_t i, first = 0xFFFFFFFF, last = 0;
    if (lba > g.pages || n > g.pages - lba) { fail_cmd(c, 5, 0x21, 0); return 1; }
    if (n > c->edtl / XR_PAGE || (write && c->got < n * XR_PAGE)) { fail_cmd(c, 5, 0x24, 0); return 1; }
    for (i = write ? c->done : 0; i < n; i++) {
        int r = write ? xr_store_page(g.store, w, lba + i, c->data + i * XR_PAGE) : xr_load_page(g.store, w, lba + i, c->data + i * XR_PAGE);
        if (r == XR_DROPPED) {
            memset(c->data + i * XR_PAGE, 0, XR_PAGE);
            if (first == 0xFFFFFFFF) first = i;
            last = i;
            continue;
        }
        if (r == XR_NOMEM) {
            ULONGLONG now = GetTickCount64();
            if (!c->since) {
                if (InterlockedIncrement(&g_waiting) <= NOMEM_WAITING) c->since = now;
                else InterlockedDecrement(&g_waiting);
            }
            if (c->since && now - c->since < NOMEM_MS) { c->done = i; return 0; }
        }
        if (r != XR_OK) { if (write) fail_cmd(c, 4, 0x44, 0); else fail_cmd(c, 3, 0x11, 0); return 1; }
    }
    /* Windows reads nearby pages together and ignores the gaps between them,
     * but a request never begins or ends with a gap. */
    if (first != 0xFFFFFFFF) {
        if (first > 0 && last < n - 1) InterlockedIncrement64(&g_shared->gaps);
        else {
            int ok = check_released(c, lba, n);
            if (ok < 0) { c->done = 0; return 0; }
            if (!ok) { xr_count_lost(g.store); fail_cmd(c, 3, 0x11, 0); return 1; }
        }
    }
    if (write) SetEvent(g_maint);
    else c->reply = n * XR_PAGE;
    return 1;
}

static int execute(slot *c, xr_worker *w)
{
    const uint8_t *b = c->bhs + 32;
    uint8_t r[32] = { 0 };
    uint32_t n, i;
    switch (b[0]) {
    case 0x28: return read_write(c, w, be32(b + 2), b[7] << 8 | b[8], 0);
    case 0x2A: return read_write(c, w, be32(b + 2), b[7] << 8 | b[8], 1);
    case 0x88: return read_write(c, w, be64(b + 2), be32(b + 10), 0);
    case 0x8A: return read_write(c, w, be64(b + 2), be32(b + 10), 1);
    case 0x42:
        n = c->got >= 8 ? c->data[2] << 8 | c->data[3] : 0;
        if (c->got < 8 || n > c->got - 8) { fail_cmd(c, 5, 0x24, 0); break; }
        for (i = 8; i + 16 <= n + 8; i += 16) if (xr_discard(g.store, be64(c->data + i), be32(c->data + i + 8)) != XR_OK) { fail_cmd(c, 5, 0x21, 0); break; }
        break;
    case 0x00: case 0x1B: case 0x1E: case 0x35: case 0x91: case 0x2F: case 0x8F: break;
    case 0x12: inquiry(c, b); break;
    case 0x25: put32(r, (uint32_t)min(g.pages - 1, 0xFFFFFFFF)); put32(r + 4, XR_PAGE); reply(c, r, 8); break;
    case 0x9E: put32(r, (uint32_t)((g.pages - 1) >> 32)); put32(r + 4, (uint32_t)(g.pages - 1)); put32(r + 8, XR_PAGE); r[14] = 0xC0; reply(c, r, 32); break;
    case 0x1A: r[0] = 3; reply(c, r, 4); break;
    case 0x5A: r[1] = 6; reply(c, r, 8); break;
    case 0xA0: r[3] = 8; reply(c, r, 16); break;
    default: fail_cmd(c, 5, 0x20, 0);
    }
    return 1;
}

static slot *g_reads, *g_reads_end;     /* like g_head and g_tail, which hold the rest */
static int g_ahead;                     /* reads that went before a waiting write */

static DWORD WINAPI worker(void *arg)
{
    xr_worker *w = (xr_worker *)arg;
    for (;;) {
        slot *c;
        EnterCriticalSection(&g_q);
        while (!g_head && !g_reads) SleepConditionVariableCS(&g_cv, &g_q, INFINITE);
        /* Reads first: a program waits for each of them. Not without end, as
         * Windows needs the writes to get free memory. */
        if (g_reads && (!g_head || g_ahead < 8)) {
            c = g_reads;
            g_reads = c->next;
            if (g_head) g_ahead++;
        } else {
            c = g_head;
            g_head = c->next;
            if (!g_head) g_tail = NULL;
            g_ahead = 0;
        }
        LeaveCriticalSection(&g_q);
        if (c->session != c->conn->generation) {
            if (c->checking) InterlockedExchange(&g_shared->check, CHECK_NONE);
            finish(c);
            continue;
        }
        if (execute(c, w)) { finish(c); continue; }
        SetEvent(g_maint);
        Sleep(20);
        EnterCriticalSection(&g_q);     /* behind the others, so that reads go on */
        c->next = NULL;
        if (g_tail) g_tail->next = c; else g_head = c;
        g_tail = c;
        LeaveCriticalSection(&g_q);
        WakeConditionVariable(&g_cv);
    }
}

static void queue(slot *c)
{
    EnterCriticalSection(&g_q);
    c->next = NULL;
    if (c->bhs[32] == 0x28 || c->bhs[32] == 0x88) {
        if (g_reads) g_reads_end->next = c; else g_reads = c;
        g_reads_end = c;
    } else {
        if (g_tail) g_tail->next = c; else g_head = c;
        g_tail = c;
    }
    LeaveCriticalSection(&g_q);
    WakeConditionVariable(&g_cv);
}

#define FULL_MS 1000                /* no gain for this long means memory is full, as in the driver */

/* When memory runs out completely, Windows' iSCSI driver can lose connections.
 * It survives that unless it loses all of them, but not quickly. So memory
 * counts as full a little earlier here: when little is free, the store already
 * holds a large part of RAM, and what arrives hardly compresses. Data that
 * compresses 2.5:1 or better cannot fill that part, as the disk is no larger
 * than RAM. */
static int nearly_full(const xr_stats *st, ULONGLONG now)
{
    static int64_t stored0, mem0, pages1, bytes1, compr1;
    static ULONGLONG t0, t1, since, old_since;
    static int poor, old_poor, old_said;        /* poor: windows in a row */
    MEMORYSTATUSEX m = { sizeof m };
    int64_t stored = (st->pages_zstd + st->pages_raw + st->pages_fill) * XR_PAGE, mem = st->mem_bytes - st->reserve_bytes;
    if (stored - stored0 > (32 << 20) || now - t0 > 1000) {
        if (stored - stored0 > (4 << 20)) old_poor = mem - mem0 > (stored - stored0) / 4 * 3;
        stored0 = stored; mem0 = mem; t0 = now;
    }
    /* Judge by all that was written, 64 MB at a time, and only if the store grew
     * by it: a program that rewrites the same data fills nothing. One window is
     * not enough, as any program may load a few pictures. A verdict without new
     * data expires. */
    if (!GlobalMemoryStatusEx(&m)) return 0;
    if (st->new_pages - pages1 >= (64 << 20) / XR_PAGE) {
        int64_t bytes = st->new_bytes - bytes1;
        if (bytes > (st->new_pages - pages1) * XR_PAGE / 4 * 3 && st->compr_bytes - compr1 > bytes / 2 && (uint64_t)st->pages_raw * XR_PAGE > m.ullTotalPhys / 32) poor++;
        else poor = 0;
        pages1 = st->new_pages; bytes1 = st->new_bytes; compr1 = st->compr_bytes; t1 = now;
    } else if (now - t1 > 3 * FULL_MS) poor = 0;
    if (!old_poor || (uint64_t)mem < m.ullTotalPhys / 5 * 2 || m.ullAvailPhys > m.ullTotalPhys / 12) old_since = 0, old_said = 0;
    else if (!old_since) old_since = now;
    else if (now - old_since >= FULL_MS / 2 && !old_said) { old_said = 1; g_shared->alarm_old++; }
    if (poor < 2 || (uint64_t)mem < m.ullTotalPhys / 5 * 2 || m.ullAvailPhys > m.ullTotalPhys / 12) { since = 0; return 0; }
    if (!since) since = now;
    g_shared->early_avail = m.ullAvailPhys;
    return now - since >= FULL_MS / 2;
}

/* Memory is full: have the manager close a program, and keep the figures. */
static void raise_alarm(const xr_stats *st, int early)
{
    MEMORYSTATUSEX m = { sizeof m };
    GlobalMemoryStatusEx(&m);
    g_shared->why.early = early;
    g_shared->why.avail = m.ullAvailPhys;
    g_shared->why.commit = m.ullAvailPageFile;
    g_shared->why.mem = st->mem_bytes;
    g_shared->why.reserve = st->reserve_bytes;
    g_shared->why.stored = (st->pages_zstd + st->pages_raw + st->pages_fill) * XR_PAGE;
    g_shared->why.compr = st->compr_bytes;
    g_shared->why.raw = st->pages_raw * XR_PAGE;
    InterlockedIncrement(early ? &g_shared->alarm_early : &g_shared->alarm_dry);
    SetEvent(g_full);
}

static void explain_alarm(void)
{
    say(L"  Reason: %s. Free RAM %llu MB, commit left %llu MB; stored %llu MB as %llu MB in %llu MB, %llu MB of it reserve; incompressible %llu MB.",
        g_shared->why.early ? L"nearly full, with data that does not compress" : L"no memory left to store more",
        g_shared->why.avail >> 20, g_shared->why.commit >> 20, g_shared->why.stored >> 20, g_shared->why.compr >> 20,
        g_shared->why.mem >> 20, g_shared->why.reserve >> 20, g_shared->why.raw >> 20);
}

/* The same policy as maint_main in driver/xram.c, which explains it. */
#define RESERVE (128 << 20)
#ifndef STASH
#define STASH 3072                  /* 192 MB: the network path needs memory too */
#endif
static DWORD WINAPI maintenance(void *arg)
{
    static void *stash[STASH];
    int n = 0, i, full, lend, low = 0;
    ULONGLONG next = 0, dry = 0;
    int64_t base = 0;
    (void)arg;
    t_may_allocate = 1;
    for (;;) {
        xr_stats st;
        ULONGLONG now;
        int64_t gain;
        int alarm;
        WaitForSingleObject(g_maint, 50);
        alarm = WaitForSingleObject(g_full, 0) == WAIT_OBJECT_0;
        g_closing = alarm;
        QueryMemoryResourceNotification(g_low, &low);
        now = GetTickCount64();
        lend = now < g_shared->lend_until;
        if (lend) while (n) xr_block_free(stash[--n]);
        InterlockedExchange(&g_shared->lent, lend);
        if (alarm && n) for (i = 0; i < 256 && n; i++) xr_block_free(stash[--n]);
        {
            full = xr_refill(g.store);
            for (i = 0; full && !alarm && !low && !lend && i < 64 && n < STASH; i++) if ((stash[n] = xr_block_alloc()) != NULL) n++; else break;
        }
        now = GetTickCount64();
        {
            MEMORYSTATUSEX m = { sizeof m };
            if (GlobalMemoryStatusEx(&m) && (!g_shared->least_commit || m.ullAvailPageFile < g_shared->least_commit)) g_shared->least_commit = m.ullAvailPageFile;
        }
        xr_get_stats(g.store, &st);
        gain = (st.pages_zstd + st.pages_raw + st.pages_fill) * XR_PAGE - (st.mem_bytes - st.reserve_bytes);
        if (full || st.reserve_bytes > RESERVE / 4 * 3 || !dry || gain > base + (4 << 20)) { dry = now; base = gain; }
        else if (g_set[S_FULL] && now - dry > FULL_MS && !alarm) raise_alarm(&st, 0);
        if (nearly_full(&st, now) && !alarm && g_set[S_FULL] == 2) raise_alarm(&st, 1);
        st.reserve_bytes += (int64_t)n * XR_BLOCK;      /* held, but free to use */
        st.mem_bytes += (int64_t)n * XR_BLOCK;
        g_shared->stats = st;
        if (now < next) continue;
        if (st.mem_bytes - st.reserve_bytes > st.compr_bytes + st.compr_bytes / 4 + (16 << 20)) { xr_compact(g.store); next = now + 250; }
    }
}

/* ---- iSCSI --------------------------------------------------------------- */

static int solicit(slot *c)
{
    uint8_t h[48] = { 0x31, 0x80 };
    uint32_t n = min(c->edtl - c->got, SEG);
    int ok;
    c->asked = c->got + n;
    put32(h + 16, c->itt);
    put32(h + 20, (uint32_t)(c - g_slots));
    EnterCriticalSection(&c->conn->send);
    put_sn(c->conn, h, 0);
    put32(h + 36, c->r2t_sn++);
    put32(h + 40, c->got);
    put32(h + 44, n);
    ok = send_pdu(c->conn, h, NULL, 0);
    LeaveCriticalSection(&c->conn->send);
    return ok;
}

static const char *find_key(const char *t, uint32_t n, const char *key)
{
    size_t k = strlen(key);
    const char *e = t + n;
    while (t < e) {
        if (!strncmp(t, key, k) && t[k] == '=') return t + k + 1;
        t += strlen(t) + 1;
    }
    return NULL;
}

static int add_key(char *o, int n, const char *k, const char *v) { return n + sprintf(o + n, "%s=%s", k, v) + 1; }

/* Only Windows' own driver may see the contents of memory: the other end of
 * the connection has to belong to the kernel (process 4), or to the process of
 * Windows' iSCSI service, for which the driver opens the first ones. Ordinary
 * users have no access to either. */
#define TCP_TABLE_BYTES (1u << 20)
static int from_kernel(SOCKET s)
{
    static BYTE buf[TCP_TABLE_BYTES];
    struct sockaddr_in a, b;
    int la = sizeof a, lb = sizeof b, try, yes = 0;
    MIB_TCPTABLE_OWNER_PID *t = (MIB_TCPTABLE_OWNER_PID *)buf;
    DWORD n, i, e = 1;
    if (getpeername(s, (struct sockaddr *)&a, &la) || getsockname(s, (struct sockaddr *)&b, &lb)) return 0;
    EnterCriticalSection(&g_table);
    for (try = 0; e && try < 50; try++) {       /* can fail while memory is short */
        if (try) Sleep(10);
        n = TCP_TABLE_BYTES;
        e = GetExtendedTcpTable(t, &n, FALSE, AF_INET, TCP_TABLE_OWNER_PID_ALL, 0);
    }
    for (i = 0; !e && i < t->dwNumEntries; i++)
        if (t->table[i].dwLocalAddr == a.sin_addr.s_addr && (WORD)t->table[i].dwLocalPort == a.sin_port &&
            t->table[i].dwRemoteAddr == b.sin_addr.s_addr && (WORD)t->table[i].dwRemotePort == b.sin_port) { yes = t->table[i].dwOwningPid == 4 || (t->table[i].dwOwningPid && t->table[i].dwOwningPid == g_shared->service_pid); g_shared->seen_pid = (LONG)t->table[i].dwOwningPid; }
    if (e || !yes) g_shared->seen_error = e ? (LONG)e : -(LONG)t->dwNumEntries;
    LeaveCriticalSection(&g_table);
    return yes;
}

/* End other connections of the session: all, or the one with this number. Waits
 * until nothing they had received can change anything any more. The place of one
 * that ended can be taken at once by its successor, with the same number: that
 * one must not be waited for. Two can also have been asked to end each other:
 * then the one that waits gives up, and 0 is returned. */
static int end_others(conn *me, int cid)
{
    int i;
    for (i = 0; i < CONNS; i++) {
        conn *k = &g_conn[i];
        LONG life = k->life;
        if (k == me || k->mode != 1 || (cid >= 0 && k->cid != cid) || k->life != life) continue;
        InterlockedExchange(&k->told, life + 1);
        shutdown(k->s, SD_BOTH);
        while (k->life == life) {
            if (me->told == me->life + 1) return 0;
            Sleep(1);
        }
    }
    return 1;
}

#define REFUSE do { g_shared->refused = __LINE__; return 0; } while (0)
/* Returns 0 on error, 1 to log in for work, 2 for discovery. */
static int login(conn *k)
{
    int discovery = 0, told = 0, first = 1;
    uint16_t tsih = 0;
    for (;;) {
        uint8_t q[48], h[48] = { 0 };
        char out[1024], erl[8], most[8];
        const char *v;
        uint32_t n;
        int len = 0, csg, nsg, last;
        if (!recv_all(k->s, q, 48) || (q[0] & 0x3F) != 0x03) REFUSE;
        n = q[5] << 16 | q[6] << 8 | q[7];
        if (n >= sizeof k->in - 4 || q[4] || !recv_all(k->s, k->in, (n + 3) & ~3u)) REFUSE;
        k->in[n] = 0;
        csg = q[1] >> 2 & 3;
        nsg = q[1] & 3;
        last = (q[1] & 0x80) && nsg == 3;
        if ((v = find_key(k->in, n, "SessionType")) != NULL) discovery = !strcmp(v, "Discovery");
        if ((v = find_key(k->in, n, "MaxRecvDataSegmentLength")) != NULL) k->peer_seg = max(512, strtoul(v, NULL, 10));
        h[0] = 0x23;
        memcpy(h + 8, q + 8, 6);
        memcpy(h + 16, q + 16, 4);
        if (first) {
            first = 0;
            k->own_exp = be32(q + 24);
            k->cid = (uint16_t)(q[20] << 8 | q[21]);
            tsih = (uint16_t)(q[14] << 8 | q[15]);
            if (!discovery) {
                int known;
                if (!from_kernel(k->s)) REFUSE;
                if (!tsih) {                /* a new session replaces the old one */
                    end_others(k, -1);
                    EnterCriticalSection(&g_session);
                    if (!++g_tsih) g_tsih = 1;
                    tsih = g_tsih;
                    g_exp_cmd = be32(q + 24);
                    g_seen = 0;
                    memset(g_from, 0, sizeof g_from);
                    LeaveCriticalSection(&g_session);
                    known = 1;
                    InterlockedIncrement(&g_shared->sessions);
                } else known = tsih == g_tsih;
                if (!known) {
                    h[36] = 2; h[37] = 0x0A;    /* no such session */
                    put_sn(k, h, 1);
                    send_pdu(k, h, NULL, 0);
                    REFUSE;
                }
                end_others(k, k->cid);
            }
        }
        if (find_key(k->in, n, "AuthMethod")) len = add_key(out, len, "AuthMethod", "None");
        if (csg == 0 && !discovery && !told) { len = add_key(out, len, "TargetPortalGroupTag", "1"); told = 1; }
        if (csg == 1) {
            const char *const fixed[][2] = {
                { "HeaderDigest", "None" }, { "DataDigest", "None" }, { "ErrorRecoveryLevel", erl }, { "InitialR2T", "No" }, { "ImmediateData", "Yes" },
                { "MaxBurstLength", "262144" }, { "FirstBurstLength", "262144" }, { "MaxConnections", most }, { "MaxOutstandingR2T", "1" },
                { "DefaultTime2Wait", "0" }, { "DefaultTime2Retain", "0" }, { "DataPDUInOrder", "Yes" }, { "DataSequenceInOrder", "Yes" } };
            size_t i;
            v = find_key(k->in, n, "ErrorRecoveryLevel");
            sprintf(erl, "%lu", v ? min(strtoul(v, NULL, 10), RECOVERY) : 0);
            if ((v = find_key(k->in, n, "MaxConnections")) != NULL) g_shared->offered = strtoul(v, NULL, 10);
            sprintf(most, "%lu", v ? min(strtoul(v, NULL, 10), CONNS) : 1);
            if ((v = find_key(k->in, n, "ErrorRecoveryLevel")) != NULL) g_shared->erl = strtoul(v, NULL, 10) * 10 + strtoul(erl, NULL, 10);
            for (i = 0; i < ARRAYSIZE(fixed); i++) if (find_key(k->in, n, fixed[i][0])) len = add_key(out, len, fixed[i][0], fixed[i][1]);
            if (!discovery && !told) { len = add_key(out, len, "TargetPortalGroupTag", "1"); told = 1; }
            len = add_key(out, len, "MaxRecvDataSegmentLength", "262144");
        }
        h[1] = q[1] & 0x8F;                 /* agree to the stage it asks for */
        h[14] = q[14]; h[15] = q[15];
        if (last && discovery) h[15] = 1;
        else if (last) { h[14] = (uint8_t)(tsih >> 8); h[15] = (uint8_t)tsih; }
        if (last) k->mode = discovery ? 2 : 1;
        put_sn(k, h, 1);
        if (!send_pdu(k, h, out, len)) REFUSE;
        if (last) return k->mode;
    }
}

/* Why the connection ended. Windows may crash next, as it can hardly connect
 * again while memory is short, and the name of a thread is seen in its dump. */
static void ended(conn *k, int line)
{
    wchar_t t[200];
    int e = WSAGetLastError();
    g_shared->closed = line;
    swprintf(t, 200, L"ended: line %d error %d cid %u inflight %ld/%ld alive %ld resets %ld slowest %ld pause %ld retries %lld commit %llu", line, e, k->cid, k->inflight, g_inflight, g_shared->alive, g_shared->resets,
             g_shared->slowest, g_shared->slowest_idle, g_shared->net_retries, g_shared->least_commit >> 20);
    SetThreadDescription(GetCurrentThread(), t);
}
#define ENDED do { ended(k, __LINE__); return; } while (0)
/* Answers a small read at once: a program is waiting for it, and waking a
 * worker takes longer than the work itself. But only if no other request has
 * arrived yet: those would wait for this one, with the other processors idle. */
#define DIRECT_PAGES 16
static int direct_read(slot *c)
{
    const uint8_t *b = c->bhs + 32;
    uint32_t n = b[0] == 0x28 ? b[7] << 8 | b[8] : b[0] == 0x88 ? be32(b + 10) : 0;
    u_long more = 0;
    if (!n || n > DIRECT_PAGES || (n > 1 && !ioctlsocket(c->conn->s, FIONREAD, &more) && more >= 48) || !execute(c, c->conn->direct)) return 0;
    finish(c);
    return 1;
}

static int drain_data(conn *k, uint32_t n)
{
    n = (n + 3) & ~3u;
    while (n) { uint32_t m = min(n, sizeof k->text); if (!recv_all(k->s, k->text, m)) return 0; n -= m; }
    return 1;
}

#ifndef LATE_POINT
#define LATE_POINT                  /* the test waits here now and then */
#endif
static DWORD setting(const wchar_t *name);
static void serve(conn *k)
{
    SOCKET s = k->s;
    slot **by_itt = k->by_itt;
    int mode, i;
    DWORD limit = 5000;
    /* Nobody else may keep a connection busy. */
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (char *)&limit, sizeof limit);
    mode = login(k);
    if (!mode) ENDED;
    if (mode == 1) {
        LONG a = InterlockedIncrement(&g_shared->alive);

        if (a == USE_CONNS) g_shared->least_alive = a;
        limit = 0;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (char *)&limit, sizeof limit);
    }
    for (;;) {
        uint8_t q[48], h[48] = { 0 };
        uint32_t n;
        slot *c;
        ULONGLONG t = GetTickCount64();
        int fresh;
        LONG session;
        k->idle = 1;
        if (!recv_all(s, q, 48) || q[4]) ENDED;
        k->idle = 0;
        t = GetTickCount64() - t;
        if (mode == 1 && (LONG)t > g_shared->slowest_idle) g_shared->slowest_idle = (LONG)t;
        if (InterlockedExchange(&k->purge, 0)) forget(k, 0);
        n = q[5] << 16 | q[6] << 8 | q[7];
        if (n > SEG) ENDED;
        fresh = 1;
        /* Before its number counts as arrived: from then on, a reset on another
         * connection no longer waits for this command, which must then belong to
         * what was cancelled. */
        session = k->generation;
        MemoryBarrier();
        /* data and SNACKs carry no command number */
        if ((q[0] & 0x3F) != 0x05 && (q[0] & 0x3F) != 0x10 && !(q[0] & 0x40)) { if (mode == 1) fresh = number(k, be32(q + 24)); else k->own_exp++; }
        switch (q[0] & 0x3F) {
        case 0x01:                          /* SCSI command */
            if (mode != 1) ENDED;
            if (!fresh) { if (!drain_data(k, n)) ENDED; break; }
            LATE_POINT;
            while (g_draining) Sleep(1);    /* a connection has ended, and what it had begun comes first */
            EnterCriticalSection(&g_q);
            while (!g_free) SleepConditionVariableCS(&g_free_cv, &g_q, INFINITE);
            c = g_free;
            g_free = c->next;
            LeaveCriticalSection(&g_q);
            memcpy(c->bhs, q, 48);
            c->conn = k;
            c->itt = be32(q + 16);
            c->edtl = be32(q + 20);
            c->got = c->asked = c->r2t_sn = c->reply = c->done = 0;
            c->since = c->checking = 0;
            c->came = GetTickCount64();
            c->at = ticks();
            c->status = 0;
            c->session = session;
            c->active = 1;
            for (i = 0; by_itt[i]; i++) {}
            by_itt[i] = c;
            InterlockedIncrement(&k->inflight);
            InterlockedIncrement(&g_inflight);
            if ((LONG)c->edtl > g_shared->largest) g_shared->largest = (LONG)c->edtl;
            if (c->edtl > XFER || n > c->edtl) ENDED;
            if (n && !recv_all(s, c->data, (n + 3) & ~3u)) ENDED;
            c->got = n;
            if (!(q[1] & 0x20) || c->got == c->edtl) { by_itt[i] = NULL; if (!direct_read(c)) queue(c); break; }
            if (q[1] & 0x80) { if (!solicit(c)) ENDED; }    /* no unsolicited data follows */
            break;
        case 0x05:                          /* data for a write */
            for (i = 0; i < SLOTS && !(by_itt[i] && by_itt[i]->itt == be32(q + 16)); i++) {}
            if (i == SLOTS) { if (!drain_data(k, n)) ENDED; break; }        /* of a command that was cancelled */
            c = by_itt[i];
            if (be32(q + 40) != c->got || n > c->edtl - c->got || !recv_all(s, c->data + c->got, (n + 3) & ~3u)) ENDED;
            c->got += n;
            if (c->got == c->edtl) { by_itt[i] = NULL; queue(c); }
            else if ((q[1] & 0x80) && !solicit(c)) ENDED;
            break;
        case 0x00:                          /* ping */
            if (n > sizeof k->text - 4 || (n && !recv_all(s, k->text, (n + 3) & ~3u))) ENDED;
            if (be32(q + 16) != 0xFFFFFFFF) {
                EnterCriticalSection(&k->send);
                h[0] = 0x20; h[1] = 0x80;
                memcpy(h + 16, q + 16, 4);
                put32(h + 20, 0xFFFFFFFF);
                put_sn(k, h, 1);
                send_pdu(k, h, k->text, n);
                LeaveCriticalSection(&k->send);
            }
            break;
        case 0x04: {                        /* text: list of targets */
            char out[256];
            int len;
            if (n > sizeof k->text - 4 || (n && !recv_all(s, k->text, (n + 3) & ~3u))) ENDED;
            len = add_key(out, 0, "TargetName", IQN);
            len = add_key(out, len, "TargetAddress", "127.0.0.1:3260,1");
            EnterCriticalSection(&k->send);
            h[0] = 0x24; h[1] = 0x80;
            memcpy(h + 16, q + 16, 4);
            put32(h + 20, 0xFFFFFFFF);
            put_sn(k, h, 1);
            send_pdu(k, h, out, len);
            LeaveCriticalSection(&k->send);
            break;
        }
        case 0x02:                          /* abort or reset */
            InterlockedIncrement(&g_shared->resets);
            g_shared->last_reset = q[1] & 0x7F;
            if (mode != 1) ENDED;
            if ((q[1] & 0x7F) == 14) {      /* continue a command of a connection that ended */
                InterlockedIncrement(&g_shared->reassigned);
                h[2] = 1;                   /* not known: send it again */
            } else if ((q[1] & 0x7F) != 1) {
                /* Commands sent before this may still be on their way on other
                 * connections, and must not be carried out afterwards. Those of
                 * a lost connection never come: not for long, unless there
                 * is something left to read. */
                ULONGLONG begun = GetTickCount64();
                while ((int32_t)(be32(q + 24) - g_exp_cmd) > 0 && GetTickCount64() - begun < (all_read(k) ? 500 : 4000)) Sleep(1);
                cancel_session(k);
            }
            else {
                uint32_t itt = be32(q + 20);
                for (i = 0; i < SLOTS; i++) if (by_itt[i] && by_itt[i]->itt == itt) { c = by_itt[i]; by_itt[i] = NULL; left(k); slot_free_(c); }
                /* nothing old may be written later */
                for (i = 0; i < SLOTS; i++) while (g_slots[i].active && g_slots[i].itt == itt && g_slots[i].conn->mode == 1 && GetTickCount64() - g_slots[i].came < 60000) Sleep(1);
            }
            goto answer;
        case 0x06: {                        /* logout */
            int why = q[1] & 0x7F, cid = q[20] << 8 | q[21];
            if (mode == 1 && why && cid != k->cid) {        /* of another connection, which is lost */
                InterlockedIncrement(&g_shared->recovered);
                if (!end_others(k, cid)) ENDED;
                goto answer;
            }
            if (mode == 1 && !why && !end_others(k, -1)) ENDED;
        }
answer:
            EnterCriticalSection(&k->send);
            h[0] = (q[0] & 0x3F) | 0x20; h[1] = 0x80;
            memcpy(h + 16, q + 16, 4);
            put_sn(k, h, 1);
            send_pdu(k, h, NULL, 0);
            LeaveCriticalSection(&k->send);
            if ((q[0] & 0x3F) == 6 && !(mode == 1 && (q[1] & 0x7F) && (q[20] << 8 | q[21]) != k->cid)) ENDED;
            break;
        default:
            g_shared->bad_request = q[0];
            ENDED;
        }
    }
}

/* One thread per connection. All exist from the start. */
static DWORD WINAPI connection(void *arg)
{
    conn *k = (conn *)arg;
    for (;;) {
        WaitForSingleObject(k->wake, INFINITE);
        k->stat_sn = 1;
        k->peer_seg = 8192;
        k->purge = 0;
        k->idle = 0;
        serve(k);
        shutdown(k->s, SD_BOTH);            /* frees those that are still sending */
        cancel(k);
        if (k->mode == 1) { LONG a = InterlockedDecrement(&g_shared->alive); if (a < g_shared->least_alive) g_shared->least_alive = a; }
        InterlockedIncrement(&k->life);     /* nothing from it is still being carried out */
        k->mode = 0;
        InterlockedExchange(&k->from->used, 1);
        SetEvent(g_respare);
        InterlockedExchange(&k->busy, 0);
        SetEvent(g_accepted);
    }
}

/* ---- releasing freed pages ------------------------------------------------ */

/* Without a driver, the map of free pagefile pages comes from a live kernel
 * dump. That takes about a second and several hundred MB of temporary space,
 * so it is only done when a good amount of memory would come back. */

typedef struct { ULONG next, total, in_use, peak; UNICODE_STRING name; } pagefile_info;
typedef NTSTATUS(NTAPI *query_system_t)(ULONG, PVOID, ULONG, PULONG);

/* Windows usually has a pagefile on C: as well, also named pagefile.sys. Ours is
 * told apart by its volume: "Volume{...}\pagefile.sys". */
static wchar_t g_pagefile[MAX_PATH + 16];
static int is_ours(const wchar_t *name, size_t n)
{
    size_t t = wcslen(g_pagefile);
    return t && n >= t && !_wcsnicmp(name + n - t, g_pagefile, t);
}

static uint64_t pagefile_in_use(void)
{
    static BYTE b[4096];
    query_system_t q = (query_system_t)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation");
    pagefile_info *p = (pagefile_info *)b;
    ULONG n;
    uint64_t sum = 0;
    int found = 0;
    if (!q || q(18 /* SystemPageFileInformation */, b, sizeof b, &n) < 0 || !n) return UINT64_MAX;
    for (;; p = (pagefile_info *)((BYTE *)p + p->next)) {
        if (p->name.Buffer && is_ours(p->name.Buffer, p->name.Length / 2)) { sum += p->in_use; found = 1; }
        if (!p->next) break;
    }
    return found ? sum : UINT64_MAX;
}

static uint64_t volume_start(HANDLE v)
{
    VOLUME_DISK_EXTENTS e;
    DWORD n;
    return DeviceIoControl(v, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, NULL, 0, &e, sizeof e, &n, NULL) && e.NumberOfDiskExtents == 1 ? e.Extents[0].StartingOffset.QuadPart / XR_PAGE : 0;
}

static int ask_engine(LONG op)
{
    g_shared->op = op;
    SetEvent(g_request);
    return WaitForSingleObject(g_done, 60000) == WAIT_OBJECT_0;
}

static DWORD setting(const wchar_t *name);

/* A dump takes memory for all it holds. Windows' iSCSI driver loses its
 * connections when memory runs out, so there has to be enough for both. */
static uint64_t g_dump_bytes;           /* size of the last one */
static uint64_t dump_needs(uint64_t ram, int quiet)
{
    uint64_t n = g_dump_bytes ? g_dump_bytes : ram / 12;
    /* Less while nothing is swapped: after a large program has ended, most RAM
     * can be taken by what it left here, and waiting for more free RAM would
     * then be in vain. The engine lends its stash for that. */
    return n + (quiet ? 128 << 20 : max(n / 2, 512 << 20));
}

/* Windows gives up a dump if less than about 512 MB would stay free, however
 * quiet the PC is. This decides by itself if the stash was lent. */
#define LENT_MARGIN (256 << 20)
static int borrow(void)
{
    MEMORYSTATUSEX m = { sizeof m };
    int i;
    GlobalMemoryStatusEx(&m);
    if (m.ullAvailPhys >= dump_needs(m.ullTotalPhys, 0)) return 0;
    InterlockedExchange(&g_shared->lent, 0);
    g_shared->lend_until = GetTickCount64() + 20000;    /* ends by itself, should this process end */
    for (i = 0; i < 100 && !g_shared->lent; i++) Sleep(10);
    GlobalMemoryStatusEx(&m);
    return m.ullAvailPhys >= (g_dump_bytes ? g_dump_bytes : m.ullTotalPhys / 12) + LENT_MARGIN;
}

/* Returns 1 if done, 0 on error, -1 if Windows was short of memory for it. */
static int release_freed(HANDLE vol, uint64_t start, BYTE *buf, const wchar_t *file, int say_it)
{
    static xram_run run[XRAM_MAX_RUNS];
    static int refused;                 /* in a row */
    kd_result r = { 0 };
    unsigned runs, i;
    uint64_t k;
    int ok, forced;
    if (!ask_engine(OP_BEGIN)) return 0;        /* before anything is looked at */
    runs = pagefile_runs(vol, start, buf, run, XRAM_MAX_RUNS);
    forced = borrow();
    ok = runs && kd_read_maps(file, g_pagefile, forced, &r);
    g_shared->lend_until = 0;
    if (!ok && r.short_of_memory) {
        if (say_it && !refused++) { stamp(); say(L"Freed pages are not released yet: too little free RAM for a snapshot."); }
        return -1;
    }
    if (!ok) {
        if (say_it) { stamp(); say(L"Freed pages were not released: %hs.", runs ? r.error : "pagefile not found on the volume"); }
        return 0;
    }
    refused = 0;
    memset(g_shared->free_map, 0, (size_t)(g.pages / 8 + 4));
    for (i = 0; i < runs; i++)
        for (k = 0; k < run[i].count && run[i].file_page + k < r.size; k++) {
            uint64_t p = run[i].file_page + k, d = run[i].disk_page + k;
            if (d < g.pages && !(r.map[p / 32] >> (p % 32) & 1)) g_shared->free_map[d / 32] |= 1u << (d % 32);
        }
    VirtualFree(r.map, 0, MEM_RELEASE);
    g_dump_bytes = r.dump_bytes;
    if (!ask_engine(OP_DROP)) return 0;
    if (say_it) { stamp(); say(L"Released %llu MB of freed pages (dump of %llu MB in %.0f ms).", g_shared->dropped >> 8, r.dump_bytes >> 20, r.dump_ms); }
    return 1;
}

static void answer_check(HANDLE vol, uint64_t start, BYTE *buf, const wchar_t *file)
{
    static xram_run run[XRAM_MAX_RUNS];
    kd_result r = { 0 };
    unsigned runs = pagefile_runs(vol, start, buf, run, XRAM_MAX_RUNS), i;
    uint64_t k;
    int used = 0;
    if (g_shared->check != CHECK_ASKED) return;
    if (!runs || !kd_read_maps(file, g_pagefile, 0, &r)) { SetEvent(g_check); Sleep(200); return; }  /* again, until the engine gives up */
    for (i = 0; i < runs; i++)
        for (k = 0; k < XFER / XR_PAGE; k++) {
            uint64_t d = g_shared->check_lba + k, p = run[i].file_page + (d - run[i].disk_page);
            if (!(g_shared->check_bits[k / 32] >> (k % 32) & 1) || d < run[i].disk_page || d >= run[i].disk_page + run[i].count) continue;
            if (p < r.size && (r.map[p / 32] >> (p % 32) & 1)) used++;
        }
    VirtualFree(r.map, 0, MEM_RELEASE);
    InterlockedCompareExchange(&g_shared->check, used ? CHECK_IN_USE : CHECK_FREE, CHECK_ASKED);
    stamp();
    say(L"Windows read released pages at %llu; in use: %d.", g_shared->check_lba, used);
}

/* Swappiness. Windows moves memory out only once RAM runs low. This asks for it
 * earlier: what a program has in RAM is taken off it, and what it does not use
 * again soon is written to the pagefile. */
#define SWAP_MS 5000
static DWORD g_engine_pid;
static DWORD WINAPI swapper(void *arg)
{
    static DWORD pid[4096], known[4096];
    static uint64_t spent[4096];
    ULONGLONG last = GetTickCount64();
    int count = 0;
    (void)arg;
    for (;;) {
        static DWORD had[4096];
        static uint64_t had_spent[4096];
        MEMORYSTATUSEX m = { sizeof m };
        ULONGLONG now;
        DWORD level, n, i;
        int k, fresh = 0;
        if (WaitForSingleObject(g_stop, SWAP_MS) == WAIT_OBJECT_0) return 0;
        level = setting(L"Swappiness");         /* a change holds at once */
        if (level < 2 || level > 4) { count = 0; continue; }
        level--;
        GlobalMemoryStatusEx(&m);
        /* With next to nothing free, Windows does this itself, and has better uses for its time. */
        if (m.ullAvailPhys < m.ullTotalPhys / 24 || (level == 1 && m.ullAvailPhys > m.ullTotalPhys / 4)) continue;
        if (!EnumProcesses(pid, sizeof pid, &n)) continue;
        now = GetTickCount64();
        for (i = 0; i < n / sizeof *pid; i++) {
            FILETIME a, b, kt, ut;
            uint64_t cpu;
            BOOL critical = FALSE;
            HANDLE h;
            if (pid[i] <= 4 || pid[i] == GetCurrentProcessId() || pid[i] == g_engine_pid || pid[i] == g_shared->service_pid) continue;
            h = OpenProcess(PROCESS_SET_QUOTA | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid[i]);
            if (!h) continue;
            if (GetProcessTimes(h, &a, &b, &kt, &ut) && IsProcessCritical(h, &critical) && !critical) {
                cpu = ((uint64_t)kt.dwHighDateTime << 32 | kt.dwLowDateTime) + ((uint64_t)ut.dwHighDateTime << 32 | ut.dwLowDateTime);
                for (k = 0; k < count && known[k] != pid[i]; k++) {}
                /* idle: less than 0.5% of one processor since the last look */
                if (level == 3 || (k < count && (cpu - spent[k]) / 50 < now - last)) SetProcessWorkingSetSize(h, (SIZE_T)-1, (SIZE_T)-1);
                had[fresh] = pid[i];
                had_spent[fresh++] = cpu;
            }
            CloseHandle(h);
        }
        memcpy(known, had, fresh * sizeof *had);
        memcpy(spent, had_spent, fresh * sizeof *had_spent);
        count = fresh;
        last = now;
    }
}

/* ---- the dictionary: learned anew when memory looks different -------------- */

static double cpu_busy(void)            /* since the last call, in % */
{
    static ULONGLONG idle0, all0;
    FILETIME i, k, u;
    ULONGLONG idle, all;
    double r;
    GetSystemTimes(&i, &k, &u);
    idle = (ULONGLONG)i.dwHighDateTime << 32 | i.dwLowDateTime;
    all = ((ULONGLONG)k.dwHighDateTime << 32 | k.dwLowDateTime) + ((ULONGLONG)u.dwHighDateTime << 32 | u.dwLowDateTime);
    r = all > all0 ? 100.0 - 100.0 * (idle - idle0) / (all - all0) : 0;
    idle0 = idle; all0 = all;
    return r;
}

#define LOOK_PAGES 32768                    /* pages: judge by 128 MB of new data */
#define GAP_MS 60000                    /* least time between two attempts; doubles while they bring nothing */
#define GAP_MOST (30 * 60000)
#define WORTH 0.03                      /* a new dictionary has to save this much more */

/* Called every 2 seconds. Learning takes a second or two of one processor. */
static void learn(ULONGLONG begun)
{
    static BYTE fresh[XRAM_DICT_MAX], now_dict[XRAM_DICT_MAX];
    static size_t now_bytes;
    static int64_t pages0, bytes0, out0;
    static double best;                 /* bytes per page, in the best window with this dictionary */
    static ULONGLONG last, gap = GAP_MS, since;
    static const char *why;
    xr_stats s = g_shared->stats;
    ULONGLONG now = GetTickCount64();
    MEMORYSTATUSEX m = { sizeof m };
    int64_t out = s.pages_zstd + s.pages_raw;
    double gain = 0, busy = cpu_busy();
    size_t n;
    if (!now_bytes) {                   /* the first: once something is swapped out, or after 45 s */
        if (!why && (s.new_pages >= LOOK_PAGES / 2 || now - begun > 45000)) why = "first";
    } else if (s.new_pages - pages0 >= LOOK_PAGES) {
        double size = (double)(s.new_bytes - bytes0) / (s.new_pages - pages0);
        pages0 = s.new_pages; bytes0 = s.new_bytes;
        if (!best || size < best) best = size;
        if (!why && size > best * 1.08) why = "new data compresses worse";
        if (!why && out > 2 * out0 + LOOK_PAGES) why = "much more memory is swapped out";
    }
    if (!why) { since = 0; return; }
    if (last && now - last < gap) return;
    if (!since) since = now;
    /* Not while the PC is busy or short of memory, but not never either. */
    GlobalMemoryStatusEx(&m);
    if (m.ullAvailPageFile < (512 << 20) || WaitForSingleObject(g_full, 0) == WAIT_OBJECT_0) return;
    if (now_bytes && now - since < 60000 && (busy > 70 || m.ullAvailPhys < m.ullTotalPhys / 20)) return;
    n = dict_make(fresh, sizeof fresh, now_bytes ? now_dict : NULL, now_bytes, g_set[S_LEVEL], &gain);
    last = GetTickCount64();
    since = 0;
    stamp();
    if (!n) say(L"No dictionary: not enough to learn from.");
    else if (now_bytes && gain < WORTH) say(L"Dictionary kept: a new one would save %.1f%% (reason to try: %hs).", gain * 100, why);
    else {
        memcpy(g_shared->dict, fresh, n);
        g_shared->dict_bytes = (uint32_t)n;
        if (ask_engine(OP_DICT) && g_shared->dict_result == XR_OK) {
            say(L"New dictionary of %zu KB (%hs): pages get %.1f%% smaller than %s. Learned in %llu ms.", n >> 10, why, gain * 100, now_bytes ? L"with the last one" : L"without", last - now);
            memcpy(now_dict, fresh, n);
            now_bytes = n;
            gap = GAP_MS;
            goto done;
        }
        say(L"The new dictionary was refused (%u).", g_shared->dict_result);
    }
    gap = min(gap * 2, GAP_MOST);
done:
    why = NULL;
    best = 0;
    out0 = out;
    pages0 = g_shared->stats.new_pages;
    bytes0 = g_shared->stats.new_bytes;
}

static DWORD WINAPI reclaimer(void *arg)
{
    wchar_t vol[MAX_PATH], file[MAX_PATH];
    HANDLE v;
    BYTE *buf = (BYTE *)VirtualAlloc(NULL, LAYOUT_BUF, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    uint64_t start;
    DWORD wait = 2000;
    int disk = find_disk(), fails = 0, gone = 0;
    ULONGLONG rest = 0, pause = 0;
    int64_t moved = 0;
    int quiet, ok;
    ULONGLONG begun = GetTickCount64();
    DWORD often = setting(L"TestDumpMs"), anyway = setting(L"TestDumpAnyway");  /* for tests only */
    (void)arg;
    if (disk < 0 || !find_volume(disk, vol, MAX_PATH)) return 1;
    swprintf(g_pagefile, ARRAYSIZE(g_pagefile), L"%s\\pagefile.sys", vol + 4);   /* without \\?\ */
    v = CreateFileW(vol, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    start = volume_start(v);
    GetModuleFileNameW(NULL, file, MAX_PATH);
    wcscpy(wcsrchr(file, L'\\') + 1, L"xramd.dmp");
    if (!buf || !start || !enable_privilege(L"SeDebugPrivilege")) { fail(L"Freed pages will not be released"); return 1; }
    for (;;) {
        MEMORYSTATUSEX m = { sizeof m };
        xr_stats s;
        uint64_t used, kept, back;
        if (WaitForSingleObject(g_check, wait) == WAIT_OBJECT_0) { answer_check(v, start, buf, file); continue; }
        if (g_set[S_DICT]) learn(begun);
        if (often) {
            GlobalMemoryStatusEx(&m);
            if (anyway || m.ullAvailPhys >= dump_needs(m.ullTotalPhys, 0)) release_freed(v, start, buf, file, 1);
            wait = often;
            continue;
        }
        if (gone) continue;
        used = pagefile_in_use();
        wait = 2000;
        s = g_shared->stats;
        kept = s.pages_zstd + s.pages_raw;
        quiet = s.stores + s.loads - moved < (16 << 20) / XR_PAGE;      /* since the last look, at least 2 s ago */
        moved = s.stores + s.loads;
        if (s.err_dropped) { stamp(); say(L"error: Windows read %lld pages after they were released. Restart Windows. Freed pages are no longer released.", s.err_dropped); gone = 1; continue; }
        if (!kept || used >= kept) continue;
        GlobalMemoryStatusEx(&m);
        back = (kept - used) * ((s.mem_bytes - s.reserve_bytes) / kept);    /* roughly what would be freed */
        if (!g_set[S_RELEASE] || back < m.ullTotalPhys / (4 << g_set[S_RELEASE]) || m.ullAvailPhys < dump_needs(m.ullTotalPhys, quiet)) continue;
        if (GetTickCount64() < rest) continue;
        ok = release_freed(v, start, buf, file, 1);
        if (ok < 0) wait = 3000;        /* that passes */
        else if (ok) {
            /* "back" can be far too high, for example while Windows writes a
             * lot. A snapshot costs a second or so: rest if it brought little. */
            fails = 0;
            wait = 5000;
            pause = g_shared->dropped * XR_PAGE < m.ullTotalPhys / 16 ? min(max(pause * 2, 30000), 10 * 60000) : 0;
            rest = GetTickCount64() + pause;
        }
        else if (++fails == 5) gone = 1;
        else wait = 15000;
    }
}

/* ---- start --------------------------------------------------------------- */

/* Short of memory, Windows' iSCSI driver can fail to send a request, and tries
 * again when it times out: after a minute, unless told otherwise. Dropping the
 * connection instead is no way out, as connecting again needs paged-out data.
 * Takes effect when Windows starts. */
#ifndef IO_TIMEOUT
#define IO_TIMEOUT 6
#endif
static const struct { const wchar_t *key, *name; DWORD value; } g_options[] = {
    { L"SYSTEM\\CurrentControlSet\\Services\\iScsiPrt\\Parameters", L"IoTimeoutValue", IO_TIMEOUT },
    /* Keeps the code of Windows' drivers, network included, in RAM. */
    { L"SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Memory Management", L"DisablePagingExecutive", 1 },
};

#define NOT_SET 0xFFFFFFFFu         /* there was no such value before */

/* What was there before is kept for uninstalling. */
static int set_windows_options(void)
{
    int i;
    for (i = 0; i < ARRAYSIZE(g_options); i++) {
        DWORD old = NOT_SET, had, n = sizeof old;
        if (RegGetValueW(HKEY_LOCAL_MACHINE, g_options[i].key, g_options[i].name, RRF_RT_REG_DWORD, NULL, &old, &n)) old = NOT_SET;
        n = sizeof had;
        if (RegGetValueW(HKEY_LOCAL_MACHINE, SETTINGS, g_options[i].name, RRF_RT_REG_DWORD, NULL, &had, &n) &&
            RegSetKeyValueW(HKEY_LOCAL_MACHINE, SETTINGS, g_options[i].name, REG_DWORD, &old, sizeof old)) return 0;
        if (RegSetKeyValueW(HKEY_LOCAL_MACHINE, g_options[i].key, g_options[i].name, REG_DWORD, &g_options[i].value, sizeof(DWORD))) return 0;
    }
    return 1;
}

static void restore_windows_options(void)
{
    int i;
    for (i = 0; i < ARRAYSIZE(g_options); i++) {
        DWORD old, n = sizeof old;
        if (RegGetValueW(HKEY_LOCAL_MACHINE, SETTINGS, g_options[i].name, RRF_RT_REG_DWORD, NULL, &old, &n)) continue;
        if (old == NOT_SET) RegDeleteKeyValueW(HKEY_LOCAL_MACHINE, g_options[i].key, g_options[i].name);
        else RegSetKeyValueW(HKEY_LOCAL_MACHINE, g_options[i].key, g_options[i].name, REG_DWORD, &old, sizeof old);
        RegDeleteKeyValueW(HKEY_LOCAL_MACHINE, SETTINGS, g_options[i].name);
    }
}

/* Tell Windows' iSCSI driver to use this program as a disk. */
static int connect_disk(void)
{
    ISCSI_TARGET_PORTALW portal = { L"", L"127.0.0.1", PORT };
    ISCSI_UNIQUE_SESSION_ID sid;
    ISCSI_UNIQUE_CONNECTION_ID cid;
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT), svc = scm ? OpenServiceW(scm, L"MSiSCSI", SERVICE_START | SERVICE_QUERY_STATUS) : NULL;
    SERVICE_STATUS_PROCESS st = { 0 };
    ULONG e;
    DWORD n;
    int i;
    if (!svc) return fail(L"open the iSCSI service");
    /* While Windows starts, it can fail at first: "The RPC server is unavailable". */
    for (i = 0; i < 600 && QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, (BYTE *)&st, sizeof st, &n) && st.dwCurrentState != SERVICE_RUNNING; i++) {
        if (st.dwCurrentState == SERVICE_STOPPED && i % 10 == 0) StartServiceW(svc, 0, NULL);
        Sleep(100);
    }
    if (st.dwCurrentState != SERVICE_RUNNING) return fail(L"start the iSCSI service");
    g_shared->service_pid = st.dwProcessId;
    for (i = 0; i < 20; i++, Sleep(500)) {
        e = AddIScsiStaticTargetW((PWSTR)L"" IQN_W, NULL, 0, FALSE, NULL, NULL, NULL);
        e = LoginIScsiTargetW((PWSTR)L"" IQN_W, FALSE, NULL, ISCSI_ANY_INITIATOR_PORT, &portal, 0, NULL, NULL, 0, NULL, FALSE, &sid, &cid);
        if (!e || e == 0xEFFF003F /* already logged in */) return 0;
    }
    say(L"error: Windows' iSCSI driver did not connect: 0x%08lX (it needs a network adapter, connected or not)", e);
    return 1;
}

/* Adds one connection to our session. Returns Windows' error, or 0. */
static ULONG add_connection(void)
{
    static BYTE buf[1 << 16];
    ISCSI_TARGET_PORTALW portal = { L"", L"127.0.0.1", PORT };
    ISCSI_SESSION_INFOW *s = (ISCSI_SESSION_INFOW *)buf;
    ISCSI_UNIQUE_CONNECTION_ID cid;
    ULONG n = sizeof buf, count = 0, i, e = GetIScsiSessionListW(&n, &count, s);
    if (e) return e;
    for (i = 0; i < count; i++) {
        if (!s[i].TargetName || _wcsicmp(s[i].TargetName, L"" IQN_W)) continue;
        return AddIScsiConnectionW(&s[i].SessionId, NULL, ISCSI_ANY_INITIATOR_PORT, &portal, 0, NULL, 0, NULL, &cid);
    }
    return ERROR_NOT_FOUND;
}

/* Keeps the number of connections up. Windows itself replaces one that was
 * lost, within seconds; this is for those that never came, or are gone. */
static volatile LONG g_try;             /* how often all connections were waited for in vain */
static DWORD WINAPI connector(void *arg)
{
    int missing = 0, all = 0, late = (int)setting(L"TestLateConnections");   /* for tests only */
    (void)arg;
    for (;; Sleep(500)) {
        ULONG e;
        if (g_try < late && late < 100) continue;
        if (g_shared->alive >= USE_CONNS) {
            if (!all) { stamp(); say(L"%d connections.", USE_CONNS); }
            all = 1;
            missing = 0;
            continue;
        }
        if (all && ++missing < 40) continue;
        e = add_connection();
        g_shared->add_error = (LONG)e;
        if (!e) InterlockedIncrement(&g_shared->added);
        else if (all) missing = 0;
    }
}

static void print_status(void)
{
    xr_stats s = g_shared->stats;
    say(L"stored %lld MB in %lld MB; incompressible %lld MB, released %lld MB, gaps read %lld, checked %lld, errors: memory %lld, corrupt %lld, released too early %lld; connections %ld, network error %ld, retries %lld, bad request %ld, resets %ld (%ld), alive %ld, least %ld, added %ld (0x%08lX), repeated %ld, again %ld, recovered %ld, reassigned %ld, erl %ld, offered %ld, refused at line %ld (process %ld, %ld), rehearsal %ld, largest %ld KB, ended at line %ld, slowest request %ld ms, longest pause %ld ms, alarms %ld full %ld early %ld old (at %llu MB), least commit left %llu MB",
        (s.pages_zstd + s.pages_raw + s.pages_fill) >> 8, (s.mem_bytes - s.reserve_bytes) >> 20, s.pages_raw >> 8, s.dropped >> 8, g_shared->gaps, g_shared->checked, s.err_nomem, s.err_corrupt, s.err_dropped,
        g_shared->sessions, g_shared->net_error, g_shared->net_retries, g_shared->bad_request, g_shared->resets, g_shared->last_reset, g_shared->alive, g_shared->least_alive, g_shared->added, g_shared->add_error, g_shared->repeated, g_shared->again, g_shared->recovered, g_shared->reassigned, g_shared->erl, g_shared->offered, g_shared->refused, g_shared->seen_pid, g_shared->seen_error, g_shared->rehearse, g_shared->largest >> 10, g_shared->closed, g_shared->slowest, g_shared->slowest_idle, g_shared->alarm_dry, g_shared->alarm_early, g_shared->alarm_old, g_shared->early_avail >> 20, g_shared->least_commit >> 20);
    { LARGE_INTEGER f; double r = (double)max(1, g_shared->reads); QueryPerformanceFrequency(&f); r = 1e6 / f.QuadPart / r;
      printf("reads %lld, each in us: work %.0f, lock %.0f, send %.0f; others under way %.1f; by connection", g_shared->reads, g_shared->t_work * r, g_shared->t_lock * r, g_shared->t_send * r, (double)g_shared->at_once / max(1, g_shared->reads));
      { int i; for (i = 0; i < 8; i++) printf(" %lld", g_shared->by_conn[i]); } printf("\n"); }
}

static DWORD WINAPI reporter(void *arg)
{
    int64_t last = -1;
    (void)arg;
    for (;; Sleep(3000)) { if (g_shared->stats.stores != last) print_status(); last = g_shared->stats.stores; }
}

/* ---- the engine process --------------------------------------------------- */

/* Opening a socket can wait for a paged-out page, so spare ones are opened in
 * advance, and replaced by a thread on which nothing depends. */
#define SPARES 16
static spare g_spare[SPARES];
static SOCKET g_listen;
static LPFN_ACCEPTEX g_accept;

static int open_spare(spare *p)
{
    BOOL on = TRUE;
    int big = 1 << 20;
    DWORD n;
    p->s = WSASocketW(AF_INET, SOCK_STREAM, 0, NULL, 0, WSA_FLAG_OVERLAPPED);
    if (p->s == INVALID_SOCKET) return 0;
    setsockopt(p->s, IPPROTO_TCP, TCP_NODELAY, (char *)&on, sizeof on);
    setsockopt(p->s, SOL_SOCKET, SO_RCVBUF, (char *)&big, sizeof big);
    memset(&p->ov, 0, sizeof p->ov);
    p->ov.hEvent = g_accepted;
    if (!g_accept(g_listen, p->s, p->addr, 0, 32, 32, &n, &p->ov) && WSAGetLastError() != ERROR_IO_PENDING) { closesocket(p->s); return 0; }
    InterlockedExchange(&p->used, 0);
    return 1;
}

static DWORD WINAPI spares(void *arg)
{
    int i;
    (void)arg;
    for (;;) {
        WaitForSingleObject(g_respare, 1000);
        for (i = 0; i < SPARES; i++) {
            if (!g_spare[i].used || g_spare[i].used == 3) continue;
            if (g_spare[i].used == 1) { g_spare[i].used = 2; closesocket(g_spare[i].s); }
            open_spare(&g_spare[i]);
        }
    }
}

/* Every call into Windows uses objects of this process that Windows keeps in
 * pageable memory: handles, the access token, sockets. Nothing can lock those,
 * but what is used all the time is not paged out. Memory can fill within
 * seconds, so this goes on all the time. It must do nothing that could wait. */
static DWORD WINAPI keep_warm(void *arg)
{
    ULONG_PTR one, frame;
    u_long n;
    int i;
    (void)arg;
    for (;;) {
        Sleep(20);
        WakeAllConditionVariable(&g_cv);        /* the workers, and what waking them takes */
        SetEvent(g_maint);
        one = 1;
        if (AllocateUserPhysicalPages(GetCurrentProcess(), &one, &frame) && one) FreeUserPhysicalPages(GetCurrentProcess(), &one, &frame);
        for (i = 0; i < CONNS; i++) if (g_conn[i].mode == 1) ioctlsocket(g_conn[i].s, FIONREAD, &n);
    }
}

/* Windows' iSCSI driver drops its connection when it gets no memory for a
 * request, and connects again from the System process. That takes pageable
 * data of Windows as well: the token of that process, and what the firewall
 * and TCP look up for a new connection. So the same things are done here all
 * the time, by a thread on which nothing depends. */
static DWORD WINAPI rehearse(void *arg)
{
    static BYTE buf[8192];
    static const TOKEN_INFORMATION_CLASS what[] = { TokenUser, TokenGroups, TokenPrivileges, TokenOwner, TokenPrimaryGroup, TokenDefaultDacl, TokenSource, TokenStatistics, TokenIntegrityLevel, TokenSessionId };
    struct sockaddr_in a = { 0 };
    struct linger now = { 1, 0 };
    HANDLE p = enable_privilege(L"SeDebugPrivilege") ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, 4) : NULL, t = NULL;
    SOCKET l = socket(AF_INET, SOCK_STREAM, 0);
    DWORD n;
    int i, len = sizeof a;
    (void)arg;
    if (p && !OpenProcessToken(p, TOKEN_QUERY | READ_CONTROL, &t)) OpenProcessToken(p, TOKEN_QUERY, &t);
    g_shared->rehearse = !p ? 1 : !t ? 2 : 3;
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(l, (struct sockaddr *)&a, sizeof a) || listen(l, 4) || getsockname(l, (struct sockaddr *)&a, &len)) l = INVALID_SOCKET;
    for (i = 0;; i++) {
        size_t k;
        MEMORYSTATUSEX m = { sizeof m };
        Sleep(25);
        /* With enough RAM free, Windows pages nothing out: once a second will do. */
        if (i % 40 && GlobalMemoryStatusEx(&m) && m.ullAvailPhys > m.ullTotalPhys / 4) continue;
        for (k = 0; t && k < ARRAYSIZE(what); k++) GetTokenInformation(t, what[k], buf, sizeof buf, &n);
        if (t) GetKernelObjectSecurity(t, OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, buf, sizeof buf, &n);
        if (p) GetKernelObjectSecurity(p, OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, buf, sizeof buf, &n);
        if (l != INVALID_SOCKET && i % 4 == 0) {
            SOCKET c = socket(AF_INET, SOCK_STREAM, 0), s;
            if (c == INVALID_SOCKET) continue;
            if (!connect(c, (struct sockaddr *)&a, sizeof a) && (s = accept(l, NULL, NULL)) != INVALID_SOCKET) closesocket(s);
            setsockopt(c, SOL_SOCKET, SO_LINGER, (char *)&now, sizeof now);
            closesocket(c);
        }
    }
}

/* For tests only: cuts the connection every so many seconds. */
static DWORD WINAPI cut_often(void *arg)
{
    int i = 0, k;
    for (;;) {
        Sleep((DWORD)(ULONG_PTR)arg * 1000);
        for (k = 0; k < CONNS; k++) { i = (i + 1) % CONNS; if (g_conn[i].mode == 1) { shutdown(g_conn[i].s, SD_BOTH); break; } }
    }
}

static DWORD WINAPI listener(void *arg)
{
    int i, k;
    (void)arg;
    for (;;) {
        WaitForSingleObject(g_accepted, 100);
        for (i = 0; i < SPARES; i++) {
            spare *p = &g_spare[i];
            if (p->used || !HasOverlappedIoCompleted(&p->ov)) continue;
            for (k = 0; k < CONNS && g_conn[k].busy; k++) {}
            if (k == CONNS) break;          /* until one ends */
            if (p->ov.Internal == 0 && !setsockopt(p->s, SOL_SOCKET, SO_UPDATE_ACCEPT_CONTEXT, (char *)&g_listen, sizeof g_listen)) {
                p->used = 3;
                g_conn[k].busy = 1;
                g_conn[k].from = p;
                g_conn[k].s = p->s;
                SetEvent(g_conn[k].wake);
                continue;
            }
            InterlockedExchange(&p->used, 1);
            SetEvent(g_respare);
        }
    }
}

static void open_port(void)
{
    WSADATA wd;
    struct sockaddr_in a = { 0 };
    GUID id = WSAID_ACCEPTEX;
    BOOL on = TRUE;
    DWORD n;
    int i;
    if (WSAStartup(MAKEWORD(2, 2), &wd)) die(L"start networking");
    g_listen = WSASocketW(AF_INET, SOCK_STREAM, 0, NULL, 0, WSA_FLAG_OVERLAPPED);
    a.sin_family = AF_INET;
    a.sin_port = htons(PORT);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    setsockopt(g_listen, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (char *)&on, sizeof on);
    if (bind(g_listen, (struct sockaddr *)&a, sizeof a) || listen(g_listen, 4)) die(L"listen on 127.0.0.1:3260");
    if (WSAIoctl(g_listen, SIO_GET_EXTENSION_FUNCTION_POINTER, &id, sizeof id, &g_accept, sizeof g_accept, &n, NULL, NULL)) die(L"set up networking");
    g_accepted = CreateEventW(NULL, FALSE, FALSE, NULL);
    g_respare = CreateEventW(NULL, FALSE, FALSE, NULL);
    for (i = 0; i < SPARES; i++) if (!open_spare(&g_spare[i])) die(L"open sockets");
}

/* All that serves the disk. */
static void engine_threads(DWORD workers)
{
    uint32_t i;
    InitializeCriticalSection(&g_q);
    InitializeCriticalSection(&g_session);
    InitializeCriticalSection(&g_table);
    InitializeConditionVariable(&g_cv);
    InitializeConditionVariable(&g_free_cv);
    g_maint = CreateEventW(NULL, FALSE, FALSE, NULL);
    g_low = CreateMemoryResourceNotification(LowMemoryResourceNotification);
    for (i = 0; i < workers; i++) {
        xr_worker *w = xr_worker_create(g_set[S_LEVEL]);
        HANDLE t = w ? CreateThread(NULL, 256 << 10, worker, w, 0, NULL) : NULL;
        if (!t) die(L"start workers");
        SetThreadPriority(t, THREAD_PRIORITY_LOWEST);
    }
    for (i = 0; i < CONNS; i++) {
        conn *k = &g_conn[i];
        InitializeCriticalSection(&k->send);
        k->s = INVALID_SOCKET;
        k->direct = xr_worker_create(g_set[S_LEVEL]);
        k->wake = CreateEventW(NULL, FALSE, FALSE, NULL);
        if (!k->direct || !k->wake || !CreateThread(NULL, 256 << 10, connection, k, 0, NULL)) die(L"start threads");
    }
    open_port();
    if (!CreateThread(NULL, 0, maintenance, NULL, 0, NULL) || !CreateThread(NULL, 0, listener, NULL, 0, NULL) || !CreateThread(NULL, 0, spares, NULL, 0, NULL) || !CreateThread(NULL, 0, keep_warm, NULL, 0, NULL)) die(L"start threads");
}

/* Compresses again, and harder, what was not read for a while, whenever the PC
 * has nothing better to do. Also frees old dictionaries by moving their last
 * pages to the current one. In short portions: this process has a high priority. */
#define STRONG 9
#define LOOK_MS 60000                   /* unused for at least this long */
static SRWLOCK g_dicts = SRWLOCK_INIT;
static DWORD WINAPI improve(void *arg)
{
    xr_worker *w = xr_worker_create(STRONG);
    uint64_t p = 0;
    int old = -1, left, i;
    ULONGLONG begun = GetTickCount64();
    (void)arg;
    if (!w) return 1;
    xr_worker_strong(w);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_IDLE);
    for (;;) {
        xr_stats s = g_shared->stats;
        int calm = cpu_busy() < 40 && s.reserve_bytes > RESERVE / 2 && WaitForSingleObject(g_full, 0) != WAIT_OBJECT_0;
        if (!calm) { Sleep(500); continue; }
        for (i = 0; i < 10; i++, Sleep(20)) {       /* about 200 ms per look at the PC */
            ULONGLONG t = GetTickCount64();
            int k;
            for (k = 0; k < 4096 && p < g.pages && GetTickCount64() - t < 5; k++) {
                int saved = xr_recompress(g.store, w, p++, old);
                if (saved > 0) InterlockedAdd64(&g_shared->saved, saved);
            }
            if (p < g.pages) continue;
            AcquireSRWLockExclusive(&g_dicts);
            left = xr_dicts(g.store);
            old = old < 0 && left > XR_DICTS / 2 ? xr_oldest_dict(g.store) : -1;    /* in turn */
            ReleaseSRWLockExclusive(&g_dicts);
            p = 0;
            while (old < 0 && GetTickCount64() - begun < LOOK_MS) Sleep(1000);
            if (old < 0) begun = GetTickCount64();
        }
    }
}

static int engine(void)
{
    DWORD cut = setting(L"TestCutSeconds");
    SYSTEM_INFO si;
    uint32_t i;
    uint8_t *buf;
    if (!SetProcessWorkingSetSizeEx(GetCurrentProcess(), 96 << 20, 256 << 20, QUOTA_LIMITS_HARDWS_MIN_ENABLE | QUOTA_LIMITS_HARDWS_MAX_DISABLE)) die(L"reserve working set");
    memory_init(g.pages);
    t_may_allocate = 1;
    if (xr_create(&g.store, g.pages, 0, RESERVE) != XR_OK) die(L"allocate the store");
    t_may_allocate = 0;
    buf = (uint8_t *)xr_big_alloc((size_t)SLOTS * XFER);
    if (!buf) die(L"allocate buffers");
    for (i = 0; i < SLOTS; i++) { g_slots[i].data = buf + (size_t)i * XFER; g_slots[i].next = g_free; g_free = &g_slots[i]; }
    GetSystemInfo(&si);
    /* The stacks of threads at real-time priority are not paged out. */
    if (!SetPriorityClass(GetCurrentProcess(), REALTIME_PRIORITY_CLASS)) die(L"set priority");
    engine_threads(si.dwNumberOfProcessors);
    CreateThread(NULL, 0, rehearse, NULL, 0, NULL);
    if (!setting(L"TestNoImprove")) CreateThread(NULL, 256 << 10, improve, NULL, 0, NULL);
    if (cut) CreateThread(NULL, 0, cut_often, (void *)(ULONG_PTR)cut, 0, NULL);
    VirtualLock(g_shared, sizeof *g_shared + (size_t)(g.pages / 8));
    lock_everything();
    SetEvent(g_done);
    for (;;) {
        uint64_t p, n = 0;
        WaitForSingleObject(g_request, INFINITE);
        if (g_shared->op == OP_BEGIN) g_shared->scan = xr_scan_begin(g.store);
        if (g_shared->op == OP_DROP) {
            for (p = 0; p < g.pages; p++) if (g_shared->free_map[p / 32] >> (p % 32) & 1) n += xr_drop(g.store, g_shared->scan, p);
            g_shared->dropped = n;
            SetEvent(g_maint);
        }
        if (g_shared->op == OP_DICT) {
            AcquireSRWLockExclusive(&g_dicts);
            g_shared->dict_result = xr_set_dict(g.store, g_set[S_LEVEL], STRONG, g_shared->dict, g_shared->dict_bytes);
            ReleaseSRWLockExclusive(&g_dicts);
        }
        g_shared->op = 0;
        SetEvent(g_done);
    }
}

/* ---- the manager process -------------------------------------------------- */

#define SECTION L"Global\\xramd"    /* named, so that "xramd status" can read it */
static HANDLE start_engine(uint64_t mb)
{
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    STARTUPINFOW si = { sizeof si };
    PROCESS_INFORMATION pi;
    size_t bytes = sizeof(shared) + (size_t)(g.pages / 8);
    wchar_t exe[MAX_PATH], cmd[2 * MAX_PATH];
    HANDLE map = CreateFileMappingW(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0, (DWORD)bytes, SECTION), wait[2];
    if (map && GetLastError() == ERROR_ALREADY_EXISTS) { SetLastError(ERROR_SERVICE_ALREADY_RUNNING); return NULL; }
    g_request = CreateEventW(&sa, FALSE, FALSE, NULL);
    g_done = CreateEventW(&sa, FALSE, FALSE, NULL);
    g_check = CreateEventW(&sa, FALSE, FALSE, NULL);
    g_full = CreateEventW(&sa, TRUE, FALSE, NULL);
    g_shared = map ? (shared *)MapViewOfFile(map, FILE_MAP_WRITE, 0, 0, 0) : NULL;
    if (!g_shared) return NULL;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = g_log ? (HANDLE)_get_osfhandle(_fileno(g_log)) : GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = g_log ? si.hStdOutput : GetStdHandle(STD_ERROR_HANDLE);
    SetHandleInformation(si.hStdOutput, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    SetHandleInformation(si.hStdError, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    GetModuleFileNameW(NULL, exe, MAX_PATH);
    swprintf(cmd, ARRAYSIZE(cmd), L"\"%s\" engine %llu %llu %llu %llu %llu %llu", exe, mb, (ULONGLONG)(ULONG_PTR)map, (ULONGLONG)(ULONG_PTR)g_request, (ULONGLONG)(ULONG_PTR)g_done, (ULONGLONG)(ULONG_PTR)g_full, (ULONGLONG)(ULONG_PTR)g_check);
    if (!CreateProcessW(exe, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) return NULL;
    CloseHandle(pi.hThread);
    g_engine_pid = pi.dwProcessId;
    wait[0] = g_done;
    wait[1] = pi.hProcess;
    return WaitForMultipleObjects(2, wait, FALSE, 60000) == WAIT_OBJECT_0 ? pi.hProcess : NULL;
}

static HANDLE handle_arg(const char *a) { return (HANDLE)(ULONG_PTR)strtoull(a, NULL, 10); }

/* Returns only on failure: Windows cannot let go of a pagefile, so once it is
 * on, this runs until Windows shuts down. */
/* Ends our session, so that Windows can start a new one. Only without swap. */
static void disconnect_disk(void)
{
    static BYTE buf[1 << 16];
    ISCSI_SESSION_INFOW *s = (ISCSI_SESSION_INFOW *)buf;
    ULONG n = sizeof buf, count = 0, i;
    if (GetIScsiSessionListW(&n, &count, s)) return;
    for (i = 0; i < count; i++) if (s[i].TargetName && !_wcsicmp(s[i].TargetName, L"" IQN_W)) LogoutIScsiTarget(&s[i].SessionId);
}

/* Windows carries out reads of low priority one at a time, and as a rule only
 * after 12 ms without any other: right for a mechanical disk. But programs in
 * the background read their own memory that way, so 30 reads waited 6 ms each
 * for a disk that needs 0.1. A documented setting of the disk class driver turns
 * that off for one disk. It is read when the disk appears, under a name that
 * can change. Returns how many disks did not have it yet. */
static int no_slow_lane(void)
{
    static const wchar_t enum_key[] = L"SYSTEM\\CurrentControlSet\\Enum\\SCSI";
    wchar_t dev[256], inst[256], path[1024];
    HKEY k, d;
    DWORD i, j, n, v, zero = 0;
    int added = 0;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, enum_key, 0, KEY_READ, &k)) return 0;
    for (i = 0; n = ARRAYSIZE(dev), !RegEnumKeyExW(k, i, dev, &n, NULL, NULL, NULL, NULL); i++) {
        if (_wcsnicmp(dev, L"Disk&Ven_XRAM&", 14) || RegOpenKeyExW(k, dev, 0, KEY_READ, &d)) continue;
        for (j = 0; n = ARRAYSIZE(inst), !RegEnumKeyExW(d, j, inst, &n, NULL, NULL, NULL, NULL); j++) {
            swprintf(path, ARRAYSIZE(path), L"%s\\%s\\%s\\Device Parameters\\Classpnp", enum_key, dev, inst);
            n = sizeof v;
            if (!RegGetValueW(HKEY_LOCAL_MACHINE, path, L"IdlePrioritySupported", RRF_RT_REG_DWORD, NULL, &v, &n) && !v) continue;
            if (!RegSetKeyValueW(HKEY_LOCAL_MACHINE, path, L"IdlePrioritySupported", REG_DWORD, &zero, sizeof zero)) added++;
        }
        RegCloseKey(d);
    }
    RegCloseKey(k);
    return added;
}

/* Now and then Windows opens the first connection, and then no other for as long
 * as the session lasts. Swap on a single connection ends in a crash as soon as
 * that is lost, so it is not turned on before all are there. */
static int all_connections(void)
{
    int try, i;
    for (try = 0; try < 6; try++) {
        g_try = try;
        if (try) {
            if (g_shared->alive < USE_CONNS) say(L"Only %ld of %d connections (0x%08lX). Connecting again.", g_shared->alive, USE_CONNS, g_shared->add_error);
            else say(L"A setting of the disk was changed. Connecting again.");
            disconnect_disk();
            Sleep(2000);
            if (connect_disk()) return 0;
        }
        for (i = 0; i < 100 && g_shared->alive < USE_CONNS; i++) Sleep(100);
        if (g_shared->alive < USE_CONNS) continue;
        for (i = 0; i < 100 && find_disk() < 0; i++) Sleep(100);
        if (!no_slow_lane() || try > 3) return 1;
    }
    return 0;
}

static int manager(uint64_t mb, int swap, void (*started)(void))
{
    g.pages = mb << 8;
    stamp();
    if (!enable_privilege(L"SeLockMemoryPrivilege") || !enable_privilege(L"SeIncreaseBasePriorityPrivilege")) return fail(L"privileges (run as SYSTEM)");
    g_stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!start_engine(mb)) return fail(L"start the engine");
    if (!g_log && !CreateThread(NULL, 0, reporter, NULL, 0, NULL)) return fail(L"start threads");
    if (!set_windows_options()) return fail(L"save settings");
    if (connect_disk()) return 1;
    if (!CreateThread(NULL, 0, connector, NULL, 0, NULL)) return fail(L"start threads");
    say(L"Connected: %llu MB of compressed memory.", mb);
    if (!swap) { WaitForSingleObject(g_stop, INFINITE); return 0; }
    g_explain = explain_alarm;
    if (!guard_init(g_stop, g_full, 64 << 20)) return fail(L"start the out-of-memory guard");
    if (!all_connections()) { say(L"error: Windows did not open all connections, so swap stays off. Restart Windows to try again."); return 1; }
    if (swap_on()) return 1;
    if (setting(L"Only")) {             /* Windows leaves its old pagefile behind; one in use cannot be deleted */
        wchar_t old[MAX_PATH];
        GetSystemDirectoryW(old, MAX_PATH);
        wcscpy(old + 3, L"pagefile.sys");
        SetFileAttributesW(old, FILE_ATTRIBUTE_NORMAL);
        if (DeleteFileW(old)) say(L"Deleted the pagefile that is no longer used.");
    }
    lock_everything();
    if (!CreateThread(NULL, 0, reclaimer, NULL, 0, NULL) || !CreateThread(NULL, 0, swapper, NULL, 0, NULL)) return fail(L"start threads");
    say(L"ready");
    if (started) started();
    guard_run();
    return 0;
}

/* ---- the service ---------------------------------------------------------- */

#define SVC_NAME L"xramd"
static SERVICE_STATUS_HANDLE g_ssh;

static void svc_state(DWORD state, DWORD code)
{
    /* It cannot be stopped: the pagefile would be gone, and Windows with it. */
    SERVICE_STATUS st = { SERVICE_WIN32_OWN_PROCESS, state, 0, code ? ERROR_SERVICE_SPECIFIC_ERROR : 0, code, 0, state == SERVICE_START_PENDING ? 120000u : 0 };
    SetServiceStatus(g_ssh, &st);
}
static void svc_running(void) { svc_state(SERVICE_RUNNING, 0); }
static DWORD WINAPI svc_ctrl(DWORD c, DWORD t, void *d, void *x)
{
    (void)t; (void)d; (void)x;
    return c == SERVICE_CONTROL_INTERROGATE ? NO_ERROR : ERROR_CALL_NOT_IMPLEMENTED;
}

static DWORD setting(const wchar_t *name)
{
    DWORD v = 0, n = sizeof v;
    return RegGetValueW(HKEY_LOCAL_MACHINE, SETTINGS, name, RRF_RT_REG_DWORD, NULL, &v, &n) ? 0 : v;
}

static void fallback_pagefile(void);
static void WINAPI svc_main(DWORD argc, wchar_t **argv)
{
    int failed;
    MEMORYSTATUSEX m = { sizeof m };
    wchar_t p[MAX_PATH + 16];
    uint64_t mb = setting(L"SizeMB");
    (void)argc; (void)argv;
    g_ssh = RegisterServiceCtrlHandlerExW(SVC_NAME, svc_ctrl, NULL);
    svc_state(SERVICE_START_PENDING, 0);
    GetModuleFileNameW(NULL, p, MAX_PATH);
    wcscpy(wcsrchr(p, L'\\') + 1, L"xramd.log");
    g_log = _wfopen(p, L"a");
    GlobalMemoryStatusEx(&m);
    if (!mb) mb = (m.ullTotalPhys >> 20) * (setting(L"SizePercent") ? setting(L"SizePercent") : 100) / 100;
    /* For tests only: as if xram could not start. */
    failed = setting(L"TestFail") ? 1 : manager(max(mb, 64), 1, svc_running);
    if (failed && setting(L"Only")) fallback_pagefile();
    svc_state(SERVICE_STOPPED, failed ? 1 : 0);
}

static int windows_compression(int allowed);
static int install(DWORD percent, DWORD size_mb)
{
    wchar_t self[MAX_PATH], dir[MAX_PATH], exe[MAX_PATH + 16], cmd[MAX_PATH + 32];
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CREATE_SERVICE), svc;
    if (!scm) return fail(L"service manager (run as administrator)");
    if (service_enabled(L"xramswap")) { say(L"error: xram is installed with its driver; remove that first: xramctl uninstall"); return 1; }
    GetModuleFileNameW(NULL, self, MAX_PATH);
    ExpandEnvironmentStringsW(L"%ProgramFiles%\\xram", dir, MAX_PATH);
    CreateDirectoryW(dir, NULL);
    swprintf(exe, ARRAYSIZE(exe), L"%s\\xramd.exe", dir);
    if (_wcsicmp(self, exe)) {
        /* A running program cannot be overwritten, but it can be renamed. */
        wchar_t old[MAX_PATH + 24];
        swprintf(old, ARRAYSIZE(old), L"%s.old", exe);
        DeleteFileW(old);
        MoveFileExW(exe, old, MOVEFILE_REPLACE_EXISTING);
        if (!CopyFileW(self, exe, FALSE)) return fail(L"copy xramd.exe");
    }
    if (!percent && !size_mb) {         /* none given: an update keeps what was set */
        size_mb = setting(L"SizeMB");
        percent = setting(L"SizePercent") ? setting(L"SizePercent") : 100;
    }
    if (RegSetKeyValueW(HKEY_LOCAL_MACHINE, SETTINGS, L"SizePercent", REG_DWORD, &percent, sizeof percent) ||
        RegSetKeyValueW(HKEY_LOCAL_MACHINE, SETTINGS, L"SizeMB", REG_DWORD, &size_mb, sizeof size_mb) || !set_windows_options()) return fail(L"save settings");
    swprintf(cmd, ARRAYSIZE(cmd), L"\"%s\" service", exe);
    svc = CreateServiceW(scm, SVC_NAME, L"xram swap (without driver)", SERVICE_START, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, cmd,
                         NULL, NULL, L"RpcSs\0", NULL, NULL);
    if (!svc && GetLastError() != ERROR_SERVICE_EXISTS) return fail(L"create service");
    /* Older versions depended on Windows' iSCSI service: when that failed once,
     * Windows never started xramd. */
    if (!svc && ((svc = OpenServiceW(scm, SVC_NAME, SERVICE_CHANGE_CONFIG)) == NULL ||
        !ChangeServiceConfigW(svc, SERVICE_NO_CHANGE, SERVICE_NO_CHANGE, SERVICE_NO_CHANGE, NULL, NULL, NULL, L"RpcSs\0", NULL, NULL, NULL))) return fail(L"change service");
    if (!windows_compression(0)) say(L"Windows' own memory compression could not be turned off. Data will hardly shrink. As administrator, run: Disable-MMAgent -MemoryCompression");
    say(L"Installed. Restart Windows to start it.");
    return 0;
}

static int store_dword(const wchar_t *name, DWORD v) { return RegSetKeyValueW(HKEY_LOCAL_MACHINE, SETTINGS, name, REG_DWORD, &v, sizeof v) == 0; }

/* ---- only xram: no other pagefile, and no compression by Windows ---------- */

#define MEMORY_KEY L"SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Memory Management"

/* Runs a command of Windows' own PowerShell; its exit code, or -1. */
static int powershell(const wchar_t *command)
{
    wchar_t cmd[MAX_PATH + 512], sys[MAX_PATH];
    STARTUPINFOW si = { sizeof si };
    PROCESS_INFORMATION pi;
    DWORD code = (DWORD)-1;
    GetSystemDirectoryW(sys, MAX_PATH);
    swprintf(cmd, ARRAYSIZE(cmd), L"\"%s\\WindowsPowerShell\\v1.0\\powershell.exe\" -NoProfile -NonInteractive -Command \"%s\"", sys, command);
    if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) return -1;
    if (WaitForSingleObject(pi.hProcess, 60000) == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &code);
    else TerminateProcess(pi.hProcess, 1);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return (int)code;
}

/* Windows compresses memory itself before it swaps it out. xram would then get
 * data that hardly shrinks any more: 1.3 times instead of 4. So that is turned
 * off as long as xram is installed. */
static int windows_compression(int allowed)
{
    if (!allowed) {
        if (!setting(L"CompressionOff")) {
            /* "only" of version alpha.2 noted it already */
            if (!setting(L"Only") && !store_dword(L"CompressionBefore", powershell(L"exit [int](Get-MMAgent -ErrorAction Stop).MemoryCompression") == 1)) return 0;
            if (!store_dword(L"CompressionOff", 1)) return 0;
        }
        /* It can report an error and work all the same */
        powershell(L"Disable-MMAgent -MemoryCompression");
        return powershell(L"exit [int](Get-MMAgent -ErrorAction Stop).MemoryCompression") == 0;
    }
    if (!setting(L"CompressionOff")) return 1;
    if (setting(L"CompressionBefore")) powershell(L"Enable-MMAgent -MemoryCompression");
    return store_dword(L"CompressionOff", 0);
}

/* What Windows used before is kept, for turning this off and for uninstalling. */
static int only_xram(int on)
{
    static BYTE files[8192];
    DWORD n = sizeof files, type = 0, was = setting(L"Only");
    if (on && !service_enabled(SVC_NAME)) { printf("Install xramd first.\n"); return 0; }
    if (on) {
        if (!windows_compression(0)) printf("Windows' own memory compression could not be turned off.\n");
        if (!was) {
            if (RegGetValueW(HKEY_LOCAL_MACHINE, MEMORY_KEY, L"PagingFiles", RRF_RT_REG_MULTI_SZ, &type, files, &n) ||
                RegSetKeyValueW(HKEY_LOCAL_MACHINE, SETTINGS, L"PagingFilesBefore", REG_MULTI_SZ, files, n) ||
                !store_dword(L"Only", 1)) return 0;
        }
        return RegSetKeyValueW(HKEY_LOCAL_MACHINE, MEMORY_KEY, L"PagingFiles", REG_MULTI_SZ, L"\0", 4) == 0;
    }
    if (!was) return 1;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, SETTINGS, L"PagingFilesBefore", RRF_RT_REG_MULTI_SZ, &type, files, &n) ||
        RegSetKeyValueW(HKEY_LOCAL_MACHINE, MEMORY_KEY, L"PagingFiles", REG_MULTI_SZ, files, n)) return 0;
    return store_dword(L"Only", 0);
}

/* xram did not start, and there is no other pagefile: make a normal one now. */
static void fallback_pagefile(void)
{
    typedef LONG(NTAPI *create_t)(UNICODE_STRING *, LARGE_INTEGER *, LARGE_INTEGER *, ULONG);
    create_t create = (create_t)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtCreatePagingFile");
    MEMORYSTATUSEX m = { sizeof m };
    ULARGE_INTEGER space;
    LARGE_INTEGER low, high;
    wchar_t sys[MAX_PATH], root[] = L"C:\\", path[] = L"\\??\\C:\\pagefile.sys";
    UNICODE_STRING us = { sizeof path - 2, sizeof path, path };
    LONG st;
    GetSystemDirectoryW(sys, MAX_PATH);
    root[0] = path[4] = sys[0];
    GlobalMemoryStatusEx(&m);
    if (!create || !enable_privilege(L"SeCreatePagefilePrivilege") || !GetDiskFreeSpaceExW(root, &space, NULL, NULL)) { fail(L"normal pagefile"); return; }
    high.QuadPart = (LONGLONG)min(m.ullTotalPhys, space.QuadPart / 2) & ~0xFFFFFll;
    low.QuadPart = min(high.QuadPart, 1ll << 30);
    if (high.QuadPart < 64 << 20) { say(L"error: no space for a normal pagefile."); return; }
    st = create(&us, &low, &high, 0);
    if (st < 0) say(L"error: no normal pagefile either: 0x%08lX", (unsigned long)st);
    else say(L"xram did not start, so Windows uses a normal pagefile until the next restart (%lld to %lld MB).", low.QuadPart >> 20, high.QuadPart >> 20);
}

static int choice(const char *list, const char *v)
{
    int i = 0;
    for (;; i++) {
        size_t n = strcspn(list, "|");
        if (strlen(v) == n && !_strnicmp(list, v, n)) return i;
        if (!list[n]) return -1;
        list += n + 1;
    }
}

static int show_settings(void)
{
    int i, k;
    DWORD mb = setting(L"SizeMB"), pc = setting(L"SizePercent");
    read_settings();
    printf("size        ");
    if (mb) printf("%-10luMB", mb); else printf("%lu%% of RAM ", pc ? pc : 100);
    printf("  size of the compressed disk (1%% to 400%%, or as 8192MB)\n");
    for (i = 0; i < S_COUNT; i++) {
        const char *c = g_setting[i].choices;
        printf("%-12s", g_setting[i].name);
        if (c) { for (k = 0; k < g_set[i]; k++) c += strcspn(c, "|") + 1; printf("%-14.*s", (int)strcspn(c, "|"), c); printf("%s (%s)\n", g_setting[i].help, g_setting[i].choices); }
        else printf("%-14d%s (%d to %d)\n", g_set[i], g_setting[i].help, g_setting[i].min, g_setting[i].max);
    }
    printf("only        %-14suse only xram: no other pagefile (off|on)\n", setting(L"Only") ? "on" : "off");
    printf("protect     %-14ls programs never to close, as \"winword.exe;excel.exe\", or none\n", g_protect[0] ? g_protect : L"none");
    printf("\nChange one:   xramd set <name> <value>\nSeveral:      xramd set profile gentle|balanced|aggressive\nThey hold from the next start of Windows on.\n");
    return 0;
}


static int set_one(const char *name, const char *value)
{
    static const struct { const char *name; DWORD size; int v[S_COUNT]; } profile[] = {
        { "gentle", 50, { 1, 1, 1, 2, 0, 1 } }, { "balanced", 100, { 1, 1, 2, 2, 0, 1 } }, { "aggressive", 200, { 3, 1, 3, 1, 1, 1 } } };
    int i, k;
    char *end;
    unsigned long v = strtoul(value, &end, 10);
    if (!strcmp(name, "size")) {
        if (!strcmp(end, "%") && v >= 1 && v <= 400) return store_dword(L"SizeMB", 0) && store_dword(L"SizePercent", v);
        if (!_stricmp(end, "MB") && v >= 64 && v <= 1024 * 1024) return store_dword(L"SizeMB", v);
        return -1;
    }
    if (!strcmp(name, "profile")) {
        for (i = 0; i < ARRAYSIZE(profile); i++) if (!strcmp(value, profile[i].name)) {
            if (!store_dword(L"SizeMB", 0) || !store_dword(L"SizePercent", profile[i].size)) return 0;
            for (k = 0; k < S_COUNT; k++) if (k != S_MESSAGE && !store_dword(g_setting[k].reg, profile[i].v[k] + 1)) return 0;
            return 1;
        }
        return -1;
    }
    if (!strcmp(name, "only")) return !strcmp(value, "on") ? only_xram(1) : !strcmp(value, "off") ? only_xram(0) : -1;
    if (!strcmp(name, "protect")) {
        wchar_t w[512];
        if (!strcmp(value, "none")) value = "";
        if (!MultiByteToWideChar(CP_ACP, 0, value, -1, w, ARRAYSIZE(w)) || wcspbrk(w, L"\\/ ,")) return -1;
        return RegSetKeyValueW(HKEY_LOCAL_MACHINE, SETTINGS, L"Protect", REG_SZ, w, (DWORD)(wcslen(w) + 1) * 2) == 0;
    }
    for (i = 0; i < S_COUNT; i++) if (!strcmp(name, g_setting[i].name)) {
        int c = g_setting[i].choices ? choice(g_setting[i].choices, value) : *end || end == value ? -1 : (int)v;
        if (c < g_setting[i].min || c > g_setting[i].max) return -1;
        return store_dword(g_setting[i].reg, (DWORD)c + 1);
    }
    return -1;
}

static int uninstall(void)
{
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT), svc = scm ? OpenServiceW(scm, SVC_NAME, DELETE | SERVICE_QUERY_STATUS) : NULL;
    SERVICE_STATUS st = { 0 };
    if (!svc) return fail(L"open the service (is it installed? run as administrator)");
    QueryServiceStatus(svc, &st);
    if (!windows_compression(1) || !only_xram(0)) return fail(L"turn Windows' own pagefile and compression on again");
    if (!DeleteService(svc)) return fail(L"remove the service");
    restore_windows_options();
    say(st.dwCurrentState == SERVICE_STOPPED ? L"Removed." : L"Swap is in use. Restart Windows to finish removing xram.");
    return 0;
}

static void fill_top(top_data *d)
{
    d->s = g_shared->stats;
    d->alive = g_shared->alive;
    d->wanted = USE_CONNS;
    d->closed = g_shared->alarm_dry + g_shared->alarm_early;
}

/* A live view in a console; a line of text for scripts, or with --plain. */
static int status(int plain)
{
    HANDLE m = OpenFileMappingW(FILE_MAP_READ, FALSE, SECTION);
    g_shared = m ? (shared *)MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0) : NULL;
    if (!g_shared) { if (GetLastError() == ERROR_FILE_NOT_FOUND) { say(L"xramd is not running."); return 1; } return fail(L"status (run as administrator)"); }
    if (!plain && top_run(fill_top, L"" XRAM_VERSION)) return 0;
    print_status();
    return 0;
}

int main(int argc, char **argv)
{
    int is_engine = argc == 8 && !strcmp(argv[1], "engine");
    uint64_t mb = argc > 1 ? strtoull(argv[is_engine ? 2 : 1], NULL, 10) : 0;
    static char out[1 << 16];
    setvbuf(stdout, out, _IOFBF, sizeof out);
    read_settings();
    if (argc == 2 && !strcmp(argv[1], "settings")) return show_settings();
    if (argc == 4 && !strcmp(argv[1], "set")) {
        int r = set_one(argv[2], argv[3]);
        if (r < 0) { printf("No such setting or value. See: xramd settings\n"); return 2; }
        if (!r) return fail(L"save the setting (run as administrator)");
        printf(!strcmp(argv[2], "swappiness") ? "Saved. It holds from now on.\n" : "Saved. Restart Windows for it to hold.\n");
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "service")) {
        SERVICE_TABLE_ENTRYW t[] = { { SVC_NAME, svc_main }, { NULL, NULL } };
        return StartServiceCtrlDispatcherW(t) ? 0 : fail(L"service");
    }
    if (argc >= 2 && !strcmp(argv[1], "install")) {
        if (strcmp(argv[argc - 1], "--experimental")) {
            printf("xramd is an experiment. It can crash Windows, which loses unsaved work, and it\n"
                   "has hardly been tried on physical PCs. Do not use it on a PC you need.\n"
                   "To install it anyway, add --experimental at the end.\n");
            return 2;
        }
        argc--;
    }
    if (argc == 2 && !strcmp(argv[1], "version")) { printf("xramd " XRAM_VERSION "\n"); return 0; }
    if (argc == 2 && !strcmp(argv[1], "status")) return status(0);
    if (argc == 3 && !strcmp(argv[1], "status") && !strcmp(argv[2], "--plain")) return status(1);
    if (argc == 2 && !strcmp(argv[1], "uninstall")) return uninstall();
    if (argc == 2 && !strcmp(argv[1], "install")) return install(0, 0);
    if (argc == 4 && !strcmp(argv[1], "install") && !strcmp(argv[2], "--size")) {
        char *end;
        unsigned long v = strtoul(argv[3], &end, 10);
        if (!strcmp(end, "%") && v >= 1 && v <= 400) return install(v, 0);
        if (!_stricmp(end, "MB") && v >= 64 && v <= 1024 * 1024) return install(100, v);
        mb = 0;
    }
    if (mb < 64) {
        printf("usage: xramd install [--size 100%% | --size 8192MB] --experimental\n       xramd status [--plain]\n       xramd settings\n       xramd set <name> <value>\n       xramd uninstall\n       xramd version\n"
               "       xramd <size in MB> [no-swap]    run now, without installing (as SYSTEM)\n");
        return 2;
    }
    g.pages = mb << 8;
    if (is_engine) {
        if (!enable_privilege(L"SeLockMemoryPrivilege") || !enable_privilege(L"SeIncreaseBasePriorityPrivilege")) die(L"privileges (run as SYSTEM)");
        g_shared = (shared *)MapViewOfFile(handle_arg(argv[3]), FILE_MAP_WRITE, 0, 0, 0);
        g_request = handle_arg(argv[4]);
        g_done = handle_arg(argv[5]);
        g_full = handle_arg(argv[6]);
        g_check = handle_arg(argv[7]);
        if (!g_shared) die(L"open shared memory");
        return engine();
    }
    return manager(mb, argc == 2, NULL);
}
