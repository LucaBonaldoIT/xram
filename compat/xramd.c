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
 * iSCSI: RFC 7143, one session with one connection, error recovery level 0. */
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include "../core/xr_core.h"
#include "../driver/xram_ioctl.h"
#include <psapi.h>
#include <stdio.h>
#include <stdlib.h>

#define IQN "iqn.2026-01.io.github.lucabonaldoit:xram"
#define PORT 3260
#define SLOTS 64u
#define XFER (1u << 20)             /* largest request */
#define SEG (256u << 10)            /* largest data segment, and burst */
#define MAX_UNMAP_BLOCKS 65536u
#define NOMEM_MS 30000

/* ---- memory that cannot be paged out ------------------------------------ */

static BYTE *g_window;              /* address space for blocks, 64 KiB each */
static ULONG_PTR g_window_n;
static SRWLOCK g_window_lock = SRWLOCK_INIT;
static uint32_t *g_window_free;     /* stack of free places */
static ULONG_PTR *g_frames;         /* page frame numbers, 16 per place */
static __declspec(thread) int t_may_allocate;

static void die(const char *what)
{
    fprintf(stderr, "xramd: %s (error %lu)\n", what, GetLastError());
    exit(1);
}

static int privilege(const wchar_t *name)
{
    HANDLE t;
    TOKEN_PRIVILEGES p = { 1 };
    BOOL ok;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &t)) return 0;
    p.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    ok = LookupPrivilegeValueW(NULL, name, &p.Privileges[0].Luid) && AdjustTokenPrivileges(t, FALSE, &p, 0, NULL, NULL) && GetLastError() == ERROR_SUCCESS;
    CloseHandle(t);
    return ok;
}

void *xr_big_alloc(size_t n)
{
    ULONG_PTR pages = (n + XR_PAGE - 1) / XR_PAGE, got = pages, *f = (ULONG_PTR *)malloc(pages * sizeof *f);
    void *p = VirtualAlloc(NULL, pages * XR_PAGE, MEM_RESERVE | MEM_PHYSICAL, PAGE_READWRITE);
    if (!f || !p || !AllocateUserPhysicalPages(GetCurrentProcess(), &got, f) || got != pages || !MapUserPhysicalPages(p, pages, f)) return NULL;
    free(f);
    memset(p, 0, pages * XR_PAGE);
    return p;
}
void xr_big_free(void *p, size_t n) { (void)n; VirtualFree(p, 0, MEM_RELEASE); }    /* only at exit */

/* As in the driver, only the maintenance thread takes memory from Windows. */
void *xr_block_alloc(void)
{
    ULONG_PTR n = 16;
    uint32_t i;
    if (!t_may_allocate) return NULL;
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
void xr_panic(const char *why, uint64_t a, uint64_t b) { fprintf(stderr, "xramd: %s %llu %llu\n", why, a, b); TerminateProcess(GetCurrentProcess(), 9); }

static void memory_init(uint64_t pages)
{
    uint64_t n = pages / 16 * 5 / 4 + 4096, i;
    g_window = (BYTE *)VirtualAlloc(NULL, n * XR_BLOCK, MEM_RESERVE | MEM_PHYSICAL, PAGE_READWRITE);
    g_window_free = (uint32_t *)xr_big_alloc(n * sizeof *g_window_free);
    g_frames = (ULONG_PTR *)xr_big_alloc(n * 16 * sizeof *g_frames);
    if (!g_window || !g_window_free || !g_frames) die("allocate memory");
    for (i = 0; i < n; i++) g_window_free[i] = (uint32_t)(n - 1 - i);
    g_window_n = n;
}

/* Lock every module and all private memory that exists now. */
static void lock_everything(void)
{
    MEMORY_BASIC_INFORMATION m;
    BYTE *p = NULL;
    size_t locked = 0, failed = 0;
    if (!SetProcessWorkingSetSizeEx(GetCurrentProcess(), 96 << 20, 256 << 20, QUOTA_LIMITS_HARDWS_MIN_ENABLE | QUOTA_LIMITS_HARDWS_MAX_DISABLE)) die("reserve working set");
    for (; VirtualQuery(p, &m, sizeof m) == sizeof m; p = (BYTE *)m.BaseAddress + m.RegionSize) {
        if (m.State != MEM_COMMIT || (m.Protect & (PAGE_NOACCESS | PAGE_GUARD)) || m.Type == MEM_MAPPED) continue;
        if (VirtualLock(m.BaseAddress, m.RegionSize)) locked += m.RegionSize; else failed += m.RegionSize;
    }
    printf("locked %zu KB, not locked %zu KB\n", locked >> 10, failed >> 10);
}

/* ---- commands ------------------------------------------------------------ */

typedef struct slot {
    struct slot *next;
    uint8_t bhs[48];
    uint32_t itt, edtl, got;        /* data expected, data received */
    uint32_t r2t_sn, asked;         /* asked: end of what was solicited */
    uint32_t reply;                 /* bytes to send back */
    uint32_t done;                  /* pages already written */
    ULONGLONG since;                /* when memory first ran out */
    uint8_t status, sense[18];
    uint8_t *data;
} slot;

static struct { uint64_t pages; xr_store *store; } g;
static slot g_slots[SLOTS];
static slot *g_free, *g_head, *g_tail;
static CRITICAL_SECTION g_q, g_send;
static CONDITION_VARIABLE g_cv, g_free_cv;
static HANDLE g_maint;
static SOCKET g_s = INVALID_SOCKET;
static uint32_t g_stat_sn, g_exp_cmd;
static volatile LONG g_inflight, g_generation;
static uint32_t g_peer_seg = 8192;
static volatile LONG64 g_reads, g_writes, g_waits;

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static uint64_t be64(const uint8_t *p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

static int recv_all(SOCKET s, void *p, uint32_t n)
{
    char *c = (char *)p;
    while (n) {
        int r = recv(s, c, (int)n, 0);
        if (r <= 0) return 0;
        c += r; n -= r;
    }
    return 1;
}

/* Header and data in one call. g_send is held. */
static int send_pdu(uint8_t *h, const void *data, uint32_t n)
{
    static char zero[4];
    WSABUF b[3];
    DWORD sent, want = 48 + ((n + 3) & ~3u), k = 1;
    h[5] = (uint8_t)(n >> 16); h[6] = (uint8_t)(n >> 8); h[7] = (uint8_t)n;
    b[0].buf = (char *)h; b[0].len = 48;
    if (n) { b[k].buf = (char *)data; b[k++].len = n; }
    if (n & 3) { b[k].buf = zero; b[k++].len = 4 - (n & 3); }
    return WSASend(g_s, b, k, &sent, 0, NULL, NULL) == 0 && sent == want;
}

static void put_sn(uint8_t *h, int advance)
{
    put32(h + 24, g_stat_sn);
    if (advance) g_stat_sn++;
    put32(h + 28, g_exp_cmd);
    put32(h + 32, g_exp_cmd + SLOTS - 1 - (uint32_t)g_inflight);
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
    EnterCriticalSection(&g_q);
    c->next = g_free;
    g_free = c;
    LeaveCriticalSection(&g_q);
    WakeConditionVariable(&g_free_cv);
}

static void finish(slot *c)
{
    uint8_t h[48];
    uint32_t off = 0, sn = 0, moved = (c->bhs[1] & 0x40) ? c->reply : c->got;
    uint8_t residual = moved < c->edtl ? 2 : 0;
    EnterCriticalSection(&g_send);
    InterlockedDecrement(&g_inflight);
    while (c->status == 0 && off < c->reply) {
        uint32_t n = min(c->reply - off, min(g_peer_seg, SEG));
        int last = off + n == c->reply;
        memset(h, 0, 48);
        h[0] = 0x25;
        h[1] = last ? 0x81 | residual : 0;
        put32(h + 16, c->itt);
        put32(h + 20, 0xFFFFFFFF);
        put_sn(h, last);
        if (!last) put32(h + 24, 0);
        put32(h + 36, sn++);
        put32(h + 40, off);
        if (last) put32(h + 44, c->edtl - moved);
        if (!send_pdu(h, c->data + off, n)) break;
        off += n;
    }
    if (c->status || !c->reply) {
        uint8_t s[20] = { 0, 18 };
        memset(h, 0, 48);
        h[0] = 0x21;
        h[1] = 0x80 | residual;
        h[3] = c->status;
        put32(h + 16, c->itt);
        put_sn(h, 1);
        put32(h + 44, c->edtl - moved);
        memcpy(s + 2, c->sense, 18);
        send_pdu(h, s, c->status ? 20 : 0);
    }
    LeaveCriticalSection(&g_send);
    slot_free_(c);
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
static int read_write(slot *c, xr_worker *w, uint64_t lba, uint32_t n, int write)
{
    uint32_t i;
    if (lba > g.pages || n > g.pages - lba) { fail_cmd(c, 5, 0x21, 0); return 1; }
    if (n > c->edtl / XR_PAGE || (write && c->got < n * XR_PAGE)) { fail_cmd(c, 5, 0x24, 0); return 1; }
    for (i = write ? c->done : 0; i < n; i++) {
        int r = write ? xr_store_page(g.store, w, lba + i, c->data + i * XR_PAGE) : xr_load_page(g.store, w, lba + i, c->data + i * XR_PAGE);
        if (r == XR_NOMEM) {
            ULONGLONG now = GetTickCount64();
            if (!c->since) c->since = now;
            if (now - c->since < NOMEM_MS) { c->done = i; InterlockedIncrement64(&g_waits); return 0; }
        }
        if (r != XR_OK) { if (write) fail_cmd(c, 4, 0x44, 0); else fail_cmd(c, 3, 0x11, 0); return 1; }
    }
    if (write) { InterlockedAdd64(&g_writes, n); SetEvent(g_maint); }
    else { c->reply = n * XR_PAGE; InterlockedAdd64(&g_reads, n); }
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

static DWORD WINAPI worker(void *arg)
{
    xr_worker *w = (xr_worker *)arg;
    for (;;) {
        slot *c;
        EnterCriticalSection(&g_q);
        while (!g_head) SleepConditionVariableCS(&g_cv, &g_q, INFINITE);
        c = g_head;
        g_head = c->next;
        if (!g_head) g_tail = NULL;
        LeaveCriticalSection(&g_q);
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
    if (g_tail) g_tail->next = c; else g_head = c;
    g_tail = c;
    LeaveCriticalSection(&g_q);
    WakeConditionVariable(&g_cv);
}

static DWORD WINAPI maintenance(void *arg)
{
    ULONGLONG next = 0;
    (void)arg;
    t_may_allocate = 1;
    for (;;) {
        xr_stats st;
        ULONGLONG now;
        WaitForSingleObject(g_maint, 50);
        xr_refill(g.store);
        now = GetTickCount64();
        if (now < next) continue;
        xr_get_stats(g.store, &st);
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
    EnterCriticalSection(&g_send);
    put_sn(h, 0);
    put32(h + 36, c->r2t_sn++);
    put32(h + 40, c->got);
    put32(h + 44, n);
    ok = send_pdu(h, NULL, 0);
    LeaveCriticalSection(&g_send);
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

/* Returns 0 on error, 1 to log in for work, 2 for discovery. */
static int login(SOCKET s)
{
    static char in[16384];
    int discovery = 0, told = 0;
    for (;;) {
        uint8_t q[48], h[48] = { 0 };
        char out[1024];
        const char *v;
        uint32_t n;
        int len = 0, csg, nsg;
        if (!recv_all(s, q, 48) || (q[0] & 0x3F) != 0x03) return 0;
        n = q[5] << 16 | q[6] << 8 | q[7];
        if (n >= sizeof in - 4 || q[4] || !recv_all(s, in, (n + 3) & ~3u)) return 0;
        in[n] = 0;
        csg = q[1] >> 2 & 3;
        nsg = q[1] & 3;
        if ((v = find_key(in, n, "SessionType")) != NULL) discovery = !strcmp(v, "Discovery");
        if ((v = find_key(in, n, "MaxRecvDataSegmentLength")) != NULL) g_peer_seg = max(512, strtoul(v, NULL, 10));
        if (find_key(in, n, "AuthMethod")) len = add_key(out, len, "AuthMethod", "None");
        if (csg == 0 && !discovery && !told) { len = add_key(out, len, "TargetPortalGroupTag", "1"); told = 1; }
        if (csg == 1) {
            static const char *const fixed[][2] = {
                { "HeaderDigest", "None" }, { "DataDigest", "None" }, { "ErrorRecoveryLevel", "0" }, { "InitialR2T", "No" }, { "ImmediateData", "Yes" },
                { "MaxBurstLength", "262144" }, { "FirstBurstLength", "262144" }, { "MaxConnections", "1" }, { "MaxOutstandingR2T", "1" },
                { "DefaultTime2Wait", "0" }, { "DefaultTime2Retain", "0" }, { "DataPDUInOrder", "Yes" }, { "DataSequenceInOrder", "Yes" } };
            size_t i;
            for (i = 0; i < ARRAYSIZE(fixed); i++) if (find_key(in, n, fixed[i][0])) len = add_key(out, len, fixed[i][0], fixed[i][1]);
            if (!discovery && !told) { len = add_key(out, len, "TargetPortalGroupTag", "1"); told = 1; }
            len = add_key(out, len, "MaxRecvDataSegmentLength", "262144");
        }
        g_exp_cmd = be32(q + 24);
        h[0] = 0x23;
        h[1] = q[1] & 0x8F;                 /* agree to the stage it asks for */
        memcpy(h + 8, q + 8, 6);
        if ((q[1] & 0x80) && nsg == 3) h[15] = 1;
        memcpy(h + 16, q + 16, 4);
        g_s = s;
        put_sn(h, 1);
        if (!send_pdu(h, out, len)) return 0;
        if ((q[1] & 0x80) && nsg == 3) return discovery ? 2 : 1;
    }
}

/* Only Windows' own driver may see the contents of memory: the other end of
 * the connection has to belong to the kernel (process 4). Discovery comes from
 * the iSCSI service and gives nothing away but the name. */
static DWORD peer_process(SOCKET s)
{
    struct sockaddr_in a, b;
    int la = sizeof a, lb = sizeof b;
    static BYTE buf[1 << 20];
    MIB_TCPTABLE_OWNER_PID *t = (MIB_TCPTABLE_OWNER_PID *)buf;
    DWORD n = sizeof buf, i;
    if (getpeername(s, (struct sockaddr *)&a, &la) || getsockname(s, (struct sockaddr *)&b, &lb)) return 0;
    if (GetExtendedTcpTable(t, &n, FALSE, AF_INET, TCP_TABLE_OWNER_PID_ALL, 0)) return 0;
    for (i = 0; i < t->dwNumEntries; i++)
        if (t->table[i].dwLocalAddr == a.sin_addr.s_addr && (WORD)t->table[i].dwLocalPort == a.sin_port &&
            t->table[i].dwRemoteAddr == b.sin_addr.s_addr && (WORD)t->table[i].dwRemotePort == b.sin_port) return t->table[i].dwOwningPid;
    return 0;
}

static void serve(SOCKET s)
{
    static uint8_t text[8192];
    static slot *by_itt[SLOTS];     /* commands still receiving data */
    int mode = login(s), i;
    memset(by_itt, 0, sizeof by_itt);
    printf("%s from process %lu, segments of %u\n", mode == 1 ? "session" : mode == 2 ? "discovery" : "failed login", peer_process(s), g_peer_seg);
    fflush(stdout);
    if (!mode || (mode == 1 && peer_process(s) != 4)) return;
    for (;;) {
        uint8_t q[48], h[48] = { 0 };
        uint32_t n;
        slot *c;
        if (!recv_all(s, q, 48) || q[4]) return;
        n = q[5] << 16 | q[6] << 8 | q[7];
        if (n > SEG) return;
        switch (q[0] & 0x3F) {
        case 0x01:                          /* SCSI command */
            if (mode != 1) return;
            EnterCriticalSection(&g_q);
            while (!g_free) SleepConditionVariableCS(&g_free_cv, &g_q, INFINITE);
            c = g_free;
            g_free = c->next;
            LeaveCriticalSection(&g_q);
            memcpy(c->bhs, q, 48);
            memcpy(&c->itt, q + 16, 4);
            c->itt = be32(q + 16);
            c->edtl = be32(q + 20);
            c->got = c->asked = c->r2t_sn = c->reply = c->done = 0;
            c->since = 0;
            c->status = 0;
            EnterCriticalSection(&g_send);
            if (!(q[0] & 0x40)) g_exp_cmd++;
            InterlockedIncrement(&g_inflight);
            LeaveCriticalSection(&g_send);
            if (c->edtl > XFER || n > c->edtl) return;
            if (n && !recv_all(s, c->data, (n + 3) & ~3u)) return;
            c->got = n;
            if (!(q[1] & 0x20) || c->got == c->edtl) { queue(c); break; }
            for (i = 0; by_itt[i]; i++) {}
            by_itt[i] = c;
            if (q[1] & 0x80) { if (!solicit(c)) return; }    /* no unsolicited data follows */
            break;
        case 0x05:                          /* data for a write */
            for (i = 0; i < SLOTS && !(by_itt[i] && by_itt[i]->itt == be32(q + 16)); i++) {}
            if (i == SLOTS) return;
            c = by_itt[i];
            if (be32(q + 40) != c->got || n > c->edtl - c->got || !recv_all(s, c->data + c->got, (n + 3) & ~3u)) return;
            c->got += n;
            if (c->got == c->edtl) { by_itt[i] = NULL; queue(c); }
            else if ((q[1] & 0x80) && !solicit(c)) return;
            break;
        case 0x00:                          /* ping */
            if (n > sizeof text - 4 || (n && !recv_all(s, text, (n + 3) & ~3u))) return;
            EnterCriticalSection(&g_send);
            if (!(q[0] & 0x40)) g_exp_cmd++;
            if (be32(q + 16) != 0xFFFFFFFF) {
                h[0] = 0x20; h[1] = 0x80;
                memcpy(h + 16, q + 16, 4);
                put32(h + 20, 0xFFFFFFFF);
                put_sn(h, 1);
                send_pdu(h, text, n);
            }
            LeaveCriticalSection(&g_send);
            break;
        case 0x04: {                        /* text: list of targets */
            char out[256];
            int len;
            if (n > sizeof text - 4 || (n && !recv_all(s, text, (n + 3) & ~3u))) return;
            len = add_key(out, 0, "TargetName", IQN);
            len = add_key(out, len, "TargetAddress", "127.0.0.1:3260,1");
            EnterCriticalSection(&g_send);
            if (!(q[0] & 0x40)) g_exp_cmd++;
            h[0] = 0x24; h[1] = 0x80;
            memcpy(h + 16, q + 16, 4);
            put32(h + 20, 0xFFFFFFFF);
            put_sn(h, 1);
            send_pdu(h, out, len);
            LeaveCriticalSection(&g_send);
            break;
        }
        case 0x02:                          /* abort or reset: everything finishes anyway */
        case 0x06:                          /* logout */
            EnterCriticalSection(&g_send);
            if (!(q[0] & 0x40)) g_exp_cmd++;
            h[0] = (q[0] & 0x3F) | 0x20; h[1] = 0x80;
            memcpy(h + 16, q + 16, 4);
            put_sn(h, 1);
            send_pdu(h, NULL, 0);
            LeaveCriticalSection(&g_send);
            printf("%s\n", (q[0] & 0x3F) == 6 ? "logout" : "task management"); fflush(stdout);
            if ((q[0] & 0x3F) == 6) return;
            break;
        default:
            printf("unexpected request 0x%02X\n", q[0]); fflush(stdout);
            return;
        }
    }
}

static DWORD WINAPI report(void *arg)
{
    int64_t last = -1;
    (void)arg;
    for (;; Sleep(5000)) {
        xr_stats s;
        xr_get_stats(g.store, &s);
        if (s.stores == last) continue;
        last = s.stores;
        printf("stored %lld MB in %lld MB, reads %lld, writes %lld, waits %lld, errors nomem %lld corrupt %lld\n", (s.pages_zstd + s.pages_raw + s.pages_fill) >> 8,
               (s.mem_bytes - s.reserve_bytes) >> 20, g_reads, g_writes, g_waits, s.err_nomem, s.err_corrupt);
        fflush(stdout);
    }
}

int main(int argc, char **argv)
{
    WSADATA wd;
    SOCKET l;
    struct sockaddr_in a = { 0 };
    SYSTEM_INFO si;
    BOOL on = TRUE;
    uint64_t mb = argc > 1 ? strtoull(argv[1], NULL, 10) : 0;
    uint32_t i;
    uint8_t *buf;
    static char out[1 << 16];
    setvbuf(stdout, out, _IOFBF, sizeof out);
    if (mb < 64) { printf("usage: xramd <disk size in MB>\n"); return 2; }
    if (!privilege(L"SeLockMemoryPrivilege") || !privilege(L"SeIncreaseBasePriorityPrivilege")) die("privileges (run as SYSTEM)");
    g.pages = mb << 8;
    memory_init(g.pages);
    t_may_allocate = 1;
    if (xr_create(&g.store, g.pages, 0, 64 << 20) != XR_OK) die("allocate the store");
    t_may_allocate = 0;
    buf = (uint8_t *)xr_big_alloc((size_t)SLOTS * XFER);
    if (!buf) die("allocate buffers");
    for (i = 0; i < SLOTS; i++) { g_slots[i].data = buf + (size_t)i * XFER; g_slots[i].next = g_free; g_free = &g_slots[i]; }
    InitializeCriticalSection(&g_q);
    InitializeCriticalSection(&g_send);
    InitializeConditionVariable(&g_cv);
    InitializeConditionVariable(&g_free_cv);
    g_maint = CreateEventW(NULL, FALSE, FALSE, NULL);
    GetSystemInfo(&si);
    /* The stacks of threads at real-time priority are not paged out. */
    if (!SetPriorityClass(GetCurrentProcess(), REALTIME_PRIORITY_CLASS)) die("set priority");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_IDLE + 1 > 0 ? THREAD_PRIORITY_NORMAL : THREAD_PRIORITY_LOWEST);
    for (i = 0; i < si.dwNumberOfProcessors; i++) {
        xr_worker *w = xr_worker_create(1);
        HANDLE t = w ? CreateThread(NULL, 256 << 10, worker, w, 0, NULL) : NULL;
        if (!t) die("start workers");
        SetThreadPriority(t, THREAD_PRIORITY_LOWEST);
    }
    if (!CreateThread(NULL, 0, maintenance, NULL, 0, NULL) || !CreateThread(NULL, 0, report, NULL, 0, NULL)) die("start threads");
    if (WSAStartup(MAKEWORD(2, 2), &wd)) die("start networking");
    l = socket(AF_INET, SOCK_STREAM, 0);
    a.sin_family = AF_INET;
    a.sin_port = htons(PORT);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    setsockopt(l, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (char *)&on, sizeof on);
    if (bind(l, (struct sockaddr *)&a, sizeof a) || listen(l, 4)) die("listen on 127.0.0.1:3260");
    lock_everything();
    printf("ready: %llu MB\n", mb); fflush(stdout);
    for (;;) {
        SOCKET s = accept(l, NULL, NULL);
        int big = 1 << 20;
        if (s == INVALID_SOCKET) continue;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (char *)&on, sizeof on);
        setsockopt(s, SOL_SOCKET, SO_RCVBUF, (char *)&big, sizeof big);
        serve(s);
        closesocket(s);
        printf("connection closed\n"); fflush(stdout);
    }
}
