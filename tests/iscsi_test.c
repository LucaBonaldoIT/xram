/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Luca Bonaldo */
/* Plays Windows' side of the connection to xramd, and is hard on it: cuts
 * connections, also in the middle of a request, resends, resets, and lets memory
 * run out. Every page must always read back as last written. An ordinary program:
 * needs no rights, and touches nothing outside itself.
 *
 *   iscsi_test [seconds] [seed] [ms between cuts, 0 for none] [1: mostly resets] */
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <stdint.h>

/* Ordinary memory in place of physical pages, which can run out on demand. */
static volatile LONG t_no_memory;
static BOOL fake_get(HANDLE p, ULONG_PTR *n, ULONG_PTR *f) { (void)p; (void)n; (void)f; return !t_no_memory; }
static BOOL fake_put(HANDLE p, ULONG_PTR *n, ULONG_PTR *f) { (void)p; (void)n; (void)f; return TRUE; }
static BOOL fake_map(void *a, ULONG_PTR n, ULONG_PTR *f) { return f ? VirtualAlloc(a, n * 4096, MEM_COMMIT, PAGE_READWRITE) != NULL : VirtualFree(a, n * 4096, MEM_DECOMMIT); }
#undef MEM_PHYSICAL
#define MEM_PHYSICAL 0
#define AllocateUserPhysicalPages fake_get
#define FreeUserPhysicalPages fake_put
#define MapUserPhysicalPages fake_map
static unsigned short t_port = 33260;    /* or XRAM_TEST_PORT, to run several at once */
#define PORT t_port
#define STASH 16
static volatile LONG t_ended[4096];     /* why xramd ended connections: by line */
#define SetThreadDescription(t, s) ((void)(s), InterlockedIncrement(&t_ended[__LINE__ * 0 + g_shared->closed]))
#define main xramd_main
/* Requests that arrive late. */
static volatile LONG t_delay;
static int WSAAPI late_recv(SOCKET s, char *p, int n, int f)
{
    static volatile LONG count;
    LONG c = InterlockedIncrement(&count);
    int r;
    if (t_delay && c % t_delay == 0) Sleep(1 + c % 23);
    r = recv(s, p, n, f);
    if (t_delay && c % t_delay == 1) Sleep(1 + c % 19);
    return r;
}
/* And a thread that is held up just after a command has counted as arrived. */
#define LATE_POINT do { static volatile LONG late; if (t_delay && InterlockedIncrement(&late) % 61 == 0) Sleep(60); } while (0)
#define recv late_recv
#include <dbghelp.h>
#pragma warning(disable: 4505)      /* what only the real program uses */
#include "../compat/xramd.c"
#undef main
#undef recv

#define PAGES 16384u
#define TASKS 12
#define PER (PAGES / TASKS)
#define MOST 64u                    /* pages in a request */
#define LINKS 4

static void bad(const char *what, uint64_t a, uint64_t b) { printf("FAIL: %s (%llu, %llu)\n", what, a, b); fflush(stdout); TerminateProcess(GetCurrentProcess(), 1); }
static uint32_t rnd(uint32_t *s) { *s ^= *s << 13; *s ^= *s >> 17; *s ^= *s << 5; return *s; }

/* ---- the initiator ------------------------------------------------------- */

typedef struct {
    SOCKET s;
    volatile LONG up, gen, recovered;   /* recovered: generation up to which nothing old is left */
    CRITICAL_SECTION send, one;         /* one: control request at a time */
    volatile uint32_t ctl_itt;
    HANDLE ctl;
    uint32_t seed;
} link;
enum { IDLE, SENT, DONE, LOST, ABORTED };
typedef struct {
    volatile LONG state;
    uint32_t itt, sn, len, seed;
    int link, write, status;
    LONG gen;
    uint8_t *buf;
    volatile LONG r2t;
    uint32_t r2t_off, r2t_len, r2t_tag;
    HANDLE ev;
    uint32_t version[PER + 1];          /* 0: erased */
} task;
static link L[LINKS];
static task T[TASKS];
static CRITICAL_SECTION t_lock;         /* tasks and command numbers */
static SRWLOCK t_quiet = SRWLOCK_INIT;  /* exclusive: no new requests, as Windows does around a reset */
static uint32_t t_next, t_exp, t_max, t_tsih, t_serial;
static volatile LONG t_stop, t_end, n_ops, n_cut, n_timeout, n_reset, n_retry, n_again, n_nomem, n_twice, n_session, n_slowest, n_pings, n_unsure;

static int later(uint32_t a, uint32_t b) { return (int32_t)(a - b) > 0; }
static int put(SOCKET s, const void *p, uint32_t n) { const char *c = p; while (n) { int r = send(s, c, n, 0); if (r <= 0) return 0; c += r; n -= r; } return 1; }
static int get(SOCKET s, void *p, uint32_t n) { char *c = p; while (n) { int r = recv(s, c, n, 0); if (r <= 0) return 0; c += r; n -= r; } return 1; }
static int pdu(link *l, uint8_t *h, const void *d, uint32_t n)
{
    h[5] = (uint8_t)(n >> 16); h[6] = (uint8_t)(n >> 8); h[7] = (uint8_t)n;
    return put(l->s, h, 48) && put(l->s, d, n);
}

/* An immediate request, answered with nothing but success. */
static int control(link *l, uint8_t *h, DWORD ms)
{
    uint32_t itt;
    int ok;
    EnterCriticalSection(&l->one);
    EnterCriticalSection(&t_lock);
    itt = 0x80000000u | ++t_serial;
    put32(h + 24, t_next);
    LeaveCriticalSection(&t_lock);
    h[0] |= 0x40;
    put32(h + 16, itt);
    EnterCriticalSection(&l->send);
    ResetEvent(l->ctl);
    l->ctl_itt = itt;
    ok = l->up && pdu(l, h, NULL, 0);
    LeaveCriticalSection(&l->send);
    ok = ok && WaitForSingleObject(l->ctl, ms) == WAIT_OBJECT_0 && l->ctl_itt == 0;
    LeaveCriticalSection(&l->one);
    return ok;
}
static int ping(link *l) { uint8_t h[48] = { 0x00, 0x80 }; put32(h + 20, 0xFFFFFFFF); InterlockedIncrement(&n_pings); return control(l, h, 5000); }

static int log_in(link *l, int fresh)
{
    static const char keys[] = "InitiatorName=iqn.test\0SessionType=Normal\0ErrorRecoveryLevel=2\0MaxConnections=4\0ImmediateData=Yes\0InitialR2T=No\0MaxRecvDataSegmentLength=65536";
    struct sockaddr_in a = { AF_INET };
    uint8_t h[48] = { 0x43, 0x87 };
    char text[2048];
    uint32_t n = sizeof keys;
    BOOL on = 1;
    a.sin_port = htons(PORT);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    l->s = socket(AF_INET, SOCK_STREAM, 0);
    setsockopt(l->s, IPPROTO_TCP, TCP_NODELAY, (char *)&on, sizeof on);
    if (connect(l->s, (struct sockaddr *)&a, sizeof a)) goto no;
    if (!fresh) { h[14] = (uint8_t)(t_tsih >> 8); h[15] = (uint8_t)t_tsih; }
    h[21] = (uint8_t)(l - L + 1);
    put32(h + 24, t_next);
    if (!pdu(l, h, keys, n) || put(l->s, "\0\0\0", -(int)n & 3) == 0 || !get(l->s, h, 48)) goto no;
    n = h[5] << 16 | h[6] << 8 | h[7];
    if (n > sizeof text - 4 || !get(l->s, text, (n + 3) & ~3u) || h[36]) goto no;
    if (fresh) t_tsih = h[14] << 8 | h[15];
    return 1;
no:
    closesocket(l->s);
    l->s = INVALID_SOCKET;
    return 0;
}

static void seen(const uint8_t *h)
{
    uint32_t e = be32(h + 28), m = be32(h + 32);
    EnterCriticalSection(&t_lock);
    if (later(e, t_exp)) t_exp = e;
    if (later(m, t_max)) t_max = m;
    LeaveCriticalSection(&t_lock);
}

static void receive(link *l)
{
    static __declspec(thread) uint8_t sink[SEG + 4];
    uint8_t h[48];
    while (get(l->s, h, 48)) {
        uint32_t n = h[5] << 16 | h[6] << 8 | h[7], itt = be32(h + 16), off = be32(h + 40);
        int op = h[0] & 0x3F;
        task *t = itt & 0x80000000u ? NULL : &T[itt & 0xF];
        if (n > SEG) bad("answer too long", n, op);
        if (op == 0x25) {
            /* the buffer belongs to the request until its owner gives it up */
            if (!get(l->s, sink, (n + 3) & ~3u)) return;
            EnterCriticalSection(&t_lock);
            if (t && t->itt == itt && t->state == SENT) {
                if (t->write || off + n > t->len) bad("data outside the request", off, n);
                memcpy(t->buf + off, sink, n);
                if (h[1] & 1) { t->status = 0; if ((h[1] & 2) || be32(h + 44)) bad("too little data", be32(h + 44), t->len); t->state = DONE; SetEvent(t->ev); }
            }
            LeaveCriticalSection(&t_lock);
        } else {
            if (n && !get(l->s, sink, (n + 3) & ~3u)) return;
            if (op == 0x21 || op == 0x31) {
                EnterCriticalSection(&t_lock);
                if (t && t->itt == itt && t->state == SENT) {
                    if (op == 0x21) { t->status = h[3]; t->state = DONE; }
                    else { t->r2t_off = off; t->r2t_len = be32(h + 44); t->r2t_tag = be32(h + 20); t->r2t = 1; }
                    SetEvent(t->ev);
                }
                LeaveCriticalSection(&t_lock);
            } else if (op == 0x20 || op == 0x22 || op == 0x26) {
                if (l->ctl_itt == itt) { l->ctl_itt = 0; SetEvent(l->ctl); }
            } else bad("unknown answer", op, n);
        }
        seen(h);
    }
}

/* One thread per connection: receives, and replaces it when it is lost, in one
 * of the two ways the standard has. */
static volatile LONG t_hold;            /* a new session is being made */
static DWORD WINAPI link_main(void *arg)
{
    link *l = (link *)arg;
    int i, k;
    for (;;) {
        if (l->up) receive(l);
        EnterCriticalSection(&l->send);
        EnterCriticalSection(&t_lock);
        l->up = 0;
        for (i = 0; i < TASKS; i++) if (T[i].state == SENT && T[i].link == l - L) { T[i].state = LOST; SetEvent(T[i].ev); }
        LeaveCriticalSection(&t_lock);
        SetEvent(l->ctl);
        if (l->s != INVALID_SOCKET) closesocket(l->s);
        l->s = INVALID_SOCKET;
        LeaveCriticalSection(&l->send);
        if (t_end) return 0;
        while (t_hold) Sleep(1);
        if (l->up) continue;
        if (rnd(&l->seed) & 1) for (k = 0; k < LINKS; k++) {
            link *o = &L[k];
            uint8_t h[48] = { 0x06, 0x82 };     /* remove a connection, for recovery */
            if (o == l || !o->up) continue;
            h[21] = (uint8_t)(l - L + 1);
            control(o, h, 5000);
            break;
        }
        for (i = 0; !t_end && !t_hold; i++) {
            if (log_in(l, 0)) {
                EnterCriticalSection(&t_lock);
                l->recovered = l->gen++;
                l->up = 1;
                LeaveCriticalSection(&t_lock);
                break;
            }
            if (i > 500) bad("cannot connect again", l - L, g_shared->refused);
            Sleep(10);
        }
    }
}

static void wake_all(LONG from)
{
    int i;
    EnterCriticalSection(&t_lock);
    for (i = 0; i < TASKS; i++) if (T[i].state == from || T[i].state == LOST) { T[i].state = ABORTED; SetEvent(T[i].ev); }
    LeaveCriticalSection(&t_lock);
}

/* What Windows does when a request takes too long. Nothing sent before may
 * change anything after the answer. */
static void reset(int link_no)
{
    int ok, asked = 0;
    AcquireSRWLockExclusive(&t_quiet);
    InterlockedIncrement(&n_reset);
    /* If the connection is lost before the answer, it may have been done: then
     * requests on the others get no answer any more. So it is asked for again. */
    for (;;) {
        uint8_t h[48] = { 0x02, 0x85 };
        put32(h + 20, 0xFFFFFFFF);
        ok = 0;
        if (L[link_no].up) {
            if (asked++) InterlockedIncrement(&n_unsure);
            ok = control(&L[link_no], h, 20000);
        }
        if (ok || !asked) break;
        link_no = (link_no + 1) % LINKS;
        Sleep(1);
    }
    if (ok) {
        EnterCriticalSection(&t_lock);
        { int i; for (i = 0; i < TASKS; i++) if (T[i].state == SENT) { T[i].state = ABORTED; SetEvent(T[i].ev); } }
        LeaveCriticalSection(&t_lock);
    }
    ReleaseSRWLockExclusive(&t_quiet);
}

/* Everything from the start, as after all connections were lost. */
static void new_session(void)
{
    int i;
    AcquireSRWLockExclusive(&t_quiet);
    t_hold = 1;
    InterlockedIncrement(&n_session);
    for (i = 0; i < LINKS; i++) { EnterCriticalSection(&L[i].send); if (L[i].s != INVALID_SOCKET) shutdown(L[i].s, SD_BOTH); LeaveCriticalSection(&L[i].send); }
    for (i = 0; i < LINKS; i++) while (L[i].up) { shutdown(L[i].s, SD_BOTH); Sleep(1); }    /* it may just have connected again */
    Sleep(30);                          /* a login that was under way ends */
    for (i = 0; i < LINKS; i++) while (L[i].up) { shutdown(L[i].s, SD_BOTH); Sleep(1); }
    EnterCriticalSection(&t_lock);
    t_next += 1000;
    t_exp = t_next;
    t_max = t_next + WINDOW - 1;
    LeaveCriticalSection(&t_lock);
    {
        link *l = &L[0];
        SOCKET old = l->s;
        for (i = 0; !log_in(l, 1); i++) { if (i > 500) bad("cannot start a session", g_shared->refused, 0); Sleep(10); }
        (void)old;
        EnterCriticalSection(&t_lock);
        for (i = 0; i < LINKS; i++) L[i].recovered = L[i].gen++;
        LeaveCriticalSection(&t_lock);
        wake_all(SENT);
        l->up = 1;
    }
    t_hold = 0;
    ReleaseSRWLockExclusive(&t_quiet);
}

/* ---- the requests -------------------------------------------------------- */

static int send_data(link *l, task *t, uint32_t off, uint32_t n, uint32_t tag)
{
    uint32_t sn = 0;
    while (n) {
        uint8_t h[48] = { 0x05 };
        uint32_t k = 4096u << rnd(&t->seed) % 6;
        k = min(n, k);
        h[1] = k == n ? 0x80 : 0;
        put32(h + 16, t->itt);
        put32(h + 20, tag);
        put32(h + 36, sn++);
        put32(h + 40, off);
        if (!pdu(l, h, t->buf + off, k)) return 0;
        off += k; n -= k;
        if (rnd(&t->seed) % 64 == 0) Sleep(1);
    }
    return 1;
}

static void dump(void)
{
    int i;
    for (i = 0; i < TASKS; i++) printf("    request %d: %s, command %u, tag %08X, link %d of generation %ld, %u bytes%s\n", i, (const char *[]){ "idle", "sent", "done", "lost", "aborted" }[T[i].state], T[i].sn, T[i].itt, T[i].link, T[i].gen, T[i].len, T[i].write ? " to write" : "");
    for (i = 0; i < LINKS; i++) printf("    link %d: %s, generation %ld, recovered %ld\n", i, L[i].up ? "up" : "down", L[i].gen, L[i].recovered);
    for (i = 0; i < CONNS; i++) if (g_conn[i].busy) printf("    xramd %d: mode %ld, connection %u, in flight %ld, receiving %d\n", i, g_conn[i].mode, g_conn[i].cid, g_conn[i].inflight, receiving(&g_conn[i]));
    fflush(stdout);
}

static void request(task *t, const uint8_t *cdb, uint32_t len, int write)
{
    ULONGLONG begun = GetTickCount64();
    int same = 0;                       /* the number was never seen by xramd: use it again */
    t->len = len;
    t->write = write;
    for (;;) {
        link *l;
        uint8_t h[48] = { 0x01 };
        uint32_t now = 0, rest;
        int i, twice;
        AcquireSRWLockShared(&t_quiet);
        for (i = rnd(&t->seed) % LINKS; !L[i].up; i = (i + 1) % LINKS) { ReleaseSRWLockShared(&t_quiet); Sleep(1); AcquireSRWLockShared(&t_quiet); }
        l = &L[i];
        EnterCriticalSection(&t_lock);
        if (same && later(t_exp, t->sn)) same = 0;  /* a new session has begun since */
        if (!same) {
            if (later(t_next, t_max)) {             /* the window is closed */
                LeaveCriticalSection(&t_lock);
                ReleaseSRWLockShared(&t_quiet);
                if (GetTickCount64() - begun > 200) ping(l); else Sleep(1);
                if (GetTickCount64() - begun > 30000) bad("the window stays closed", t_next, t_max);
                continue;
            }
            t->sn = t_next++;
        }
        t->itt = (++t_serial & 0x3FFFFFF) << 4 | (uint32_t)(t - T);
        t->link = i;
        t->gen = l->gen;
        t->r2t = 0;
        ResetEvent(t->ev);
        t->state = l->up ? SENT : LOST;
        LeaveCriticalSection(&t_lock);
        if (write) { static const int part[] = { 0, 4096, 65536, 1 << 20 }; now = (uint32_t)part[rnd(&t->seed) & 3]; now = min(now, len); now = min(now, SEG); }
        rest = write ? len - now : 0;
        h[1] = (uint8_t)((write ? 0x20 : len ? 0x40 : 0) | 1);
        if (!rest || rnd(&t->seed) & 1) { h[1] |= 0x80; rest = 0; }     /* xramd asks for the rest */
        put32(h + 16, t->itt);
        put32(h + 20, len);
        put32(h + 24, t->sn);
        memcpy(h + 32, cdb, 16);
        twice = rnd(&t->seed) % 50 == 0;
        EnterCriticalSection(&l->send);
        if (l->up && l->gen == t->gen) {
            if (rnd(&t->seed) % 400 == 0 && g_shared->alive > 1) {      /* cut in the middle */
                uint8_t half[48];
                memcpy(half, h, 48);
                half[5] = (uint8_t)(now >> 16); half[6] = (uint8_t)(now >> 8); half[7] = 0;
                put(l->s, half, 1 + rnd(&t->seed) % 48);
                if (now) put(l->s, t->buf, rnd(&t->seed) % now);
                shutdown(l->s, SD_BOTH);
                InterlockedIncrement(&n_cut);
            } else if (pdu(l, h, t->buf, now)) {
                if (rest) send_data(l, t, now, rest, 0xFFFFFFFF);
                if (twice && !rest) { InterlockedIncrement(&n_twice); pdu(l, h, t->buf, now); }
            }
        } else {
            EnterCriticalSection(&t_lock);
            if (t->state == SENT) t->state = LOST;
            LeaveCriticalSection(&t_lock);
        }
        LeaveCriticalSection(&l->send);
        ReleaseSRWLockShared(&t_quiet);
        while (t->state == SENT) {
            if (WaitForSingleObject(t->ev, 3000) == WAIT_TIMEOUT && t->state == SENT) {
                InterlockedIncrement(&n_timeout);
                printf("  no answer within 3 s: command %u, %s, link %d, %u bytes; next %u expected %u (xramd %u) most %u, in flight %ld\n", t->sn, write ? "write" : "read", t->link, len, t_next, t_exp, g_exp_cmd, t_max, g_inflight);
                dump();
                reset(rnd(&t->seed) % LINKS);
            }
            if (InterlockedExchange(&t->r2t, 0)) { EnterCriticalSection(&l->send); if (l->up && l->gen == t->gen) send_data(l, t, t->r2t_off, t->r2t_len, t->r2t_tag); LeaveCriticalSection(&l->send); }
        }
        same = 0;
        if (t->state == DONE) {
            LONG ms = (LONG)(GetTickCount64() - begun);
            t->state = IDLE;
            if (ms > n_slowest) n_slowest = ms;
            if (!t->status) { InterlockedIncrement(&n_ops); return; }
            InterlockedIncrement(&n_nomem);
            continue;
        }
        InterlockedIncrement(&n_retry);
        if (t->state == LOST) {         /* wait until the old connection is really over, then learn what was received */
            while (t->state == LOST && t->gen > l->recovered) Sleep(1);
            if (t->state == LOST) {
                for (i = 0;; i = (i + 1) % LINKS) if (L[i].up && ping(&L[i])) break; else Sleep(1);
                EnterCriticalSection(&t_lock);
                same = t->state == LOST && !later(t_exp, t->sn);
                LeaveCriticalSection(&t_lock);
                if (same) InterlockedIncrement(&n_again);
            }
        }
        t->state = IDLE;
    }
}

static void fill(uint8_t *p, uint32_t page, uint32_t version)
{
    uint32_t *w = (uint32_t *)p, s = page * 2654435761u ^ version * 40503u ^ 0x9E3779B9u, i, random = (page + version) % 5 * 256;
    if (!version) { memset(p, 0, 4096); return; }
    if (!s) s = 1;
    for (i = 0; i < 1024; i++) w[i] = i < random ? rnd(&s) : version + i / 16;
    w[0] = page; w[1] = version;
}

static void check(task *t, uint32_t first, uint32_t n)
{
    uint8_t want[4096];
    uint32_t i, base = (uint32_t)(t - T) * PER;
    for (i = 0; i < n; i++) {
        fill(want, base + first + i, t->version[first + i]);
        if (memcmp(want, t->buf + i * 4096, 4096)) { uint32_t *g_ = (uint32_t *)(t->buf + i * 4096); printf("  page %u: expected version %u, got page %u version %u\n", base + first + i, t->version[first + i], g_[0], g_[1]); bad("wrong data", base + first + i, n); }
    }
}

static void move(task *t, uint32_t first, uint32_t n, int write)
{
    uint8_t cdb[16] = { (uint8_t)(write ? 0x2A : 0x28) };
    uint32_t i, base = (uint32_t)(t - T) * PER;
    put32(cdb + 2, base + first);
    cdb[7] = (uint8_t)(n >> 8); cdb[8] = (uint8_t)n;
    if (write) for (i = 0; i < n; i++) fill(t->buf + i * 4096, base + first + i, ++t->version[first + i]);
    else memset(t->buf, 0xEE, n * 4096);
    request(t, cdb, n * 4096, write);
    if (!write) check(t, first, n);
}

/* The whole test stands still: say so, and keep where every thread is. */
static DWORD WINAPI watchdog(void *arg)
{
    HANDLE f;
    Sleep((DWORD)(ULONG_PTR)arg);
    puts("the test does not end");
    dump();
    f = CreateFileW(L"iscsi_test.dmp", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), f, MiniDumpWithDataSegs, NULL, NULL, NULL);
    CloseHandle(f);
    bad("stuck", n_ops, g_inflight);
    return 0;
}

static uint32_t t_range = PER;          /* pages in use per task */
static DWORD WINAPI task_main(void *arg)
{
    task *t = (task *)arg;
    uint32_t i;
    while (!t_stop) {
        uint32_t r = rnd(&t->seed) % 100, n = r & 1 ? 1 + rnd(&t->seed) % MOST : 1 + rnd(&t->seed) % 8, first;
        n = n < t_range / 2 ? n : t_range / 2;
        first = rnd(&t->seed) % (t_range - n);
        if (r < 45) move(t, first, n, 1);
        else if (r < 95) move(t, first, n, 0);
        else {
            uint8_t cdb[16] = { 0x42, 0, 0, 0, 0, 0, 0, 0, 24 };
            memset(t->buf, 0, 24);
            t->buf[1] = 22; t->buf[3] = 16;
            put32(t->buf + 12, (uint32_t)(t - T) * PER + first);
            put32(t->buf + 16, n);
            request(t, cdb, 24, 1);
            for (i = 0; i < n; i++) t->version[first + i] = 0;
        }
    }
    for (i = 0; i + MOST <= PER; i += MOST) move(t, i, MOST, 0);
    return 0;
}

int main(int argc, char **argv)
{
    int seconds = argc > 1 ? atoi(argv[1]) : 20, every = argc > 3 ? atoi(argv[3]) : 60, i;
    uint32_t seed = argc > 2 ? strtoul(argv[2], NULL, 10) : 1, s = seed * 7919 + 1;
    HANDLE th[TASKS], lt[LINKS];
    ULONGLONG begun, last_session;
    xr_stats st;
    uint8_t *buf;
    if (getenv("XRAM_TEST_PORT")) t_port = (unsigned short)atoi(getenv("XRAM_TEST_PORT"));
    read_settings();
    g.pages = PAGES;
    g_shared = (shared *)calloc(1, sizeof *g_shared + PAGES / 8);
    if (!g_shared) return 1;
    g_shared->service_pid = GetCurrentProcessId();
    g_request = CreateEventW(NULL, FALSE, FALSE, NULL);
    g_done = CreateEventW(NULL, FALSE, FALSE, NULL);
    g_check = CreateEventW(NULL, FALSE, FALSE, NULL);
    g_full = CreateEventW(NULL, TRUE, FALSE, NULL);
    memory_init(PAGES + 65536);
    t_may_allocate = 1;
    if (xr_create(&g.store, PAGES, 0, 4 << 20) != XR_OK) bad("no store", 0, 0);
    t_may_allocate = 0;
    buf = (uint8_t *)xr_big_alloc((size_t)SLOTS * XFER);
    for (i = 0; i < SLOTS; i++) { g_slots[i].data = buf + (size_t)i * XFER; g_slots[i].next = g_free; g_free = &g_slots[i]; }
    engine_threads(4);

    if (argc > 4) t_range = 6;          /* what comes too late then hits something newer */
    InitializeCriticalSection(&t_lock);
    t_next = t_exp = 0xFFFFFF00u + seed;    /* passes zero soon */
    t_max = t_next + WINDOW - 1;
    for (i = 0; i < LINKS; i++) {
        InitializeCriticalSection(&L[i].send);
        InitializeCriticalSection(&L[i].one);
        L[i].ctl = CreateEventW(NULL, FALSE, FALSE, NULL);
        L[i].seed = rnd(&s);
        L[i].recovered = -1;
        if (!log_in(&L[i], !i)) bad("no login", i, g_shared->refused);
        L[i].up = 1;
        lt[i] = CreateThread(NULL, 0, link_main, &L[i], 0, NULL);
    }
    for (i = 0; i < TASKS; i++) {
        T[i].seed = rnd(&s);
        T[i].ev = CreateEventW(NULL, FALSE, FALSE, NULL);
        T[i].buf = (uint8_t *)VirtualAlloc(NULL, MOST * 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        th[i] = CreateThread(NULL, 0, task_main, &T[i], 0, NULL);
    }
    t_delay = !every ? 0 : argc > 4 ? 11 : 97;
    CloseHandle(CreateThread(NULL, 0, watchdog, (void *)(ULONG_PTR)(seconds * 1000 + 90000), 0, NULL));
    begun = last_session = GetTickCount64();
    while (GetTickCount64() - begun < (ULONGLONG)seconds * 1000) {
        uint32_t r = rnd(&s);
        Sleep(every ? 1 + r % (2 * every) : 200);
        if ((r >> 24) % 16 == 0) t_no_memory = !t_no_memory;
        if (!every) continue;
        if (argc > 4 ? (r >> 9 & 7) == 0 : r >> 9 & 1) {
            link *l = &L[r >> 12 & 3];
            if (r >> 15 & 1) { if (l->up) shutdown(l->s, SD_BOTH); }
            else { conn *k = &g_conn[r >> 16 & 7]; if (k->mode == 1) shutdown(k->s, SD_BOTH); }
            InterlockedIncrement(&n_cut);
        } else if (argc > 4 || (r >> 20) % 16 == 0) reset(r >> 12 & 3);
        if (GetTickCount64() - last_session > 4000) { new_session(); last_session = GetTickCount64(); }
    }
    t_no_memory = 0;
    t_stop = 1;
    if (WaitForMultipleObjects(TASKS, th, TRUE, 60000) != WAIT_OBJECT_0) bad("requests do not end", g_inflight, g_shared->alive);
    /* what a reset interrupted half received goes with the next message */
    for (i = 0; i < 300 && g_inflight; i++) { if (L[i % LINKS].up) ping(&L[i % LINKS]); Sleep(10); }
    Sleep(50);
    xr_get_stats(g.store, &st);
    { slot *f; int n = 0; EnterCriticalSection(&g_q); for (f = g_free; f; f = f->next) n++; LeaveCriticalSection(&g_q); if (n != SLOTS || g_inflight) {
        dump();
        for (i = 0; i < SLOTS; i++) if (g_slots[i].active) printf("    left: tag %08X, command %u, %u of %u bytes, asked up to %u, belongs to %ld, connection at %ld, came %llu ms ago\n", g_slots[i].itt, be32(g_slots[i].bhs + 24), g_slots[i].got, g_slots[i].edtl, g_slots[i].asked, g_slots[i].session, g_slots[i].conn->generation, GetTickCount64() - g_slots[i].came);
        bad("requests left over", n, g_inflight); } }
    if (st.err_corrupt) bad("damaged pages", st.err_corrupt, 0);
    printf("seed %u: %ld requests, %ld cuts, %ld new sessions, %ld resets (%ld asked for again), %ld retries (%ld with the same number), %ld sent twice, %ld failed for memory, %ld pings, slowest %ld ms, no answer %ld\n",
           seed, n_ops, n_cut, n_session, n_reset, n_unsure, n_retry, n_again, n_twice, n_nomem, n_pings, n_slowest, n_timeout);
    for (i = 0; i < 4096; i++) if (t_ended[i]) printf("  %ld connections ended at line %d of xramd.c\n", t_ended[i], i);
    printf("  last login refused at line %ld, last error %ld\n", g_shared->refused, g_shared->net_error);
    puts(n_timeout ? "FAIL: requests without an answer" : "PASS");
    fflush(stdout);
    (void)lt;
    TerminateProcess(GetCurrentProcess(), n_timeout != 0);
    return 0;
}
