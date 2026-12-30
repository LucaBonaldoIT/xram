/* SPDX-License-Identifier: GPL-3.0-or-later */
/* xramd status: a live view of memory, in the console. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winternl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>
#include "top.h"

#define MB(x) ((double)(x) / 1048576)
#define HISTORY 512
#define ROWS 5                          /* height of the graph */
#define YELLOW 70                       /* pressure from which on it is yellow, and red */
#define RED 90

/* SystemProcessInformation, as far as needed */
typedef struct {
    ULONG next, threads;
    LONGLONG private_ws;
    ULONG faults, high;
    ULONGLONG cycles;
    LONGLONG created, user, kernel;
    UNICODE_STRING name;
    LONG priority;
    HANDLE pid, parent;
    ULONG handles, session;
    ULONG_PTR key;
    SIZE_T peak_virtual, virtual_bytes;
    ULONG page_faults;
    SIZE_T peak_ws, ws, a, b, c, d, pagefile, peak_pagefile, private_bytes;
} process;
typedef LONG(NTAPI *query_t)(ULONG, PVOID, ULONG, PULONG);

typedef struct { DWORD pid; int count; uint64_t all, ram, time; double cpu; wchar_t name[40]; } row;
#define MAX_ROWS 4096
static row g_row[MAX_ROWS];
static struct { DWORD pid; uint64_t time; } g_old[MAX_ROWS], g_new[MAX_ROWS];
static int g_rows, g_olds, g_news, g_sort, g_group = 1, g_cpus = 1;
static const wchar_t *const g_sorts[] = { L"memory", L"out of RAM", L"CPU", L"name" };

/* ---- drawing -------------------------------------------------------------- */

static wchar_t g_out[1 << 17];
static int g_len, g_col, g_width, g_line, g_height;

static void raw(const wchar_t *s) { while (*s && g_len < (int)ARRAYSIZE(g_out) - 1) g_out[g_len++] = *s++; }
static void color(const wchar_t *c) { raw(L"\x1b["); raw(c); raw(L"m"); }
#define PLAIN L"0"
#define DIM L"0;90"
#define BOLD L"0;1;97"
#define GREEN L"0;92"
#define AMBER L"0;93"
#define ALERT L"0;91"
#define CYAN L"0;96"
#define BLUE L"0;94"
#define BAR L"0;30;46"

/* Text that may not go past the right edge. */
static void put(const wchar_t *f, ...)
{
    wchar_t t[512];
    int i;
    va_list a;
    va_start(a, f);
    _vsnwprintf(t, 511, f, a);
    va_end(a);
    t[511] = 0;
    for (i = 0; t[i] && g_col < g_width; i++, g_col++) if (g_len < (int)ARRAYSIZE(g_out) - 1) g_out[g_len++] = t[i];
}
static void go(int col) { while (g_col < col && g_col < g_width) put(L" "); }
static int newline(void)
{
    color(PLAIN);
    raw(L"\x1b[K");
    if (++g_line >= g_height) return 0;
    raw(L"\r\n");
    g_col = 0;
    return 1;
}
static const wchar_t *level(double p) { return p >= RED ? ALERT : p >= YELLOW ? AMBER : GREEN; }

static void size_text(wchar_t *t, uint64_t bytes)
{
    if (bytes >= 1ull << 30) swprintf(t, 16, L"%.1f GB", MB(bytes) / 1024);
    else swprintf(t, 16, L"%.0f MB", MB(bytes));
}

/* Like htop: label, a bar of up to three parts, and text at its right end. */
static void bar(const wchar_t *label, int width, const wchar_t *text, uint64_t total, uint64_t a, const wchar_t *ca, uint64_t b, const wchar_t *cb)
{
    int inner = width - 10, n = (int)wcslen(text), i, x, y;
    if (inner < 12) inner = 12;
    if (!total) total = 1;
    x = (int)(min(a, total) * inner / total);
    y = (int)(min(a + b, total) * inner / total);
    if (a && !x) x = 1;
    if (b && y <= x) y = x + 1;
    color(CYAN); put(L" %-6s ", label);
    color(BOLD); put(L"[");
    for (i = 0; i < inner; i++) {
        if (i >= inner - n) { color(i < x ? ca : i < y ? cb : DIM); put(L"%c", text[i - (inner - n)]); }
        else if (i < y) { color(i < x ? ca : cb); put(L"|"); }
        else put(L" ");
    }
    color(BOLD); put(L"]");
}

/* ---- figures -------------------------------------------------------------- */

static int by(const void *x, const void *y)
{
    const row *a = x, *b = y;
    uint64_t p = a->all, q = b->all;
    if (g_sort == 3) return _wcsicmp(a->name, b->name);
    if (g_sort == 2 && a->cpu != b->cpu) return a->cpu < b->cpu ? 1 : -1;
    if (g_sort == 1) p = a->all - min(a->ram, a->all), q = b->all - min(b->ram, b->all);
    return p < q ? 1 : p > q ? -1 : 0;
}

static void list_processes(query_t query, double seconds)
{
    static BYTE *buf;
    static ULONG size = 1 << 20;
    ULONG n = 0;
    LONG st;
    process *p;
    int i;
    if (!buf) buf = malloc(size);
    while (buf && (st = query(5, buf, size, &n)) == (LONG)0xC0000004) { free(buf); size = n + (256 << 10); buf = malloc(size); }
    if (!buf) return;
    g_rows = g_news = 0;
    for (p = (process *)buf;; p = (process *)((BYTE *)p + p->next)) {
        DWORD pid = (DWORD)(ULONG_PTR)p->pid;
        uint64_t time = p->user + p->kernel, before = time;
        wchar_t name[40];
        row *r = NULL;
        if (pid && g_news < MAX_ROWS) {
            _snwprintf(name, 39, L"%.*s", p->name.Length / 2, p->name.Buffer ? p->name.Buffer : L"");
            name[39] = 0;
            for (i = 0; i < g_olds; i++) if (g_old[i].pid == pid) { before = min(g_old[i].time, time); break; }
            g_new[g_news].pid = pid;
            g_new[g_news++].time = time;
            if (g_group) for (i = 0; i < g_rows; i++) if (!wcscmp(g_row[i].name, name)) { r = &g_row[i]; break; }
            if (!r) { r = &g_row[g_rows++]; memset(r, 0, sizeof *r); wcscpy(r->name, name); r->pid = pid; }
            r->count++;
            r->all += p->private_bytes;
            /* xramd's is the compressed data: always in RAM, though not counted as such */
            r->ram += wcscmp(name, L"xramd.exe") ? min((uint64_t)p->private_ws, p->private_bytes) : p->private_bytes;
            r->cpu += (time - before) / 1e5 / seconds / g_cpus;
        }
        if (!p->next) break;
    }
    memcpy(g_old, g_new, g_news * sizeof *g_new);
    g_olds = g_news;
    qsort(g_row, g_rows, sizeof *g_row, by);
}

static uint64_t ft(FILETIME f) { return (uint64_t)f.dwHighDateTime << 32 | f.dwLowDateTime; }

int top_run(void (*get)(top_data *), const wchar_t *version)
{
    static double history[HISTORY];
    static const wchar_t *const part[] = { L" ", L"\u2584", L"\u2588" };    /* the classic console's font has no finer ones */
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE), in = GetStdHandle(STD_INPUT_HANDLE);
    query_t query = (query_t)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation");
    DWORD old_out, old_in = 0, n;
    SYSTEM_INFO si;
    top_data d;
    int64_t loads, stores;
    uint64_t idle0 = 0, busy0 = 0;
    double paging = 0, in_rate = 0, out_rate = 0, cpu = 0;
    ULONGLONG last = GetTickCount64();
    int count = 0, paused = 0, first = 1, regroup = 0, keys;
    if (!query || !GetConsoleMode(out, &old_out)) return 0;
    if (!SetConsoleMode(out, ENABLE_PROCESSED_OUTPUT | ENABLE_WRAP_AT_EOL_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING)) return 0;
    keys = GetConsoleMode(in, &old_in);
    if (keys) SetConsoleMode(in, 0);        /* Ctrl+C comes as a key, so that the console is always put back */
    WriteConsoleW(out, L"\x1b[?1049h\x1b[?25l", 14, &n, NULL);
    GetSystemInfo(&si);
    g_cpus = si.dwNumberOfProcessors;
    get(&d);
    loads = d.s.loads; stores = d.s.stores;
    for (;;) {
        CONSOLE_SCREEN_BUFFER_INFO ci;
        MEMORYSTATUSEX m = { sizeof m };
        FILETIME fi, fk, fu;
        SYSTEMTIME now;
        ULONGLONG t = GetTickCount64();
        double seconds = max((t - last) / 1000.0, 0.001), p_commit, p_ram, p;
        uint64_t held, stored, disk, limit, commit, programs;
        wchar_t a[16], b[16], c[16], text[64];
        const wchar_t *why;
        int i, k, half, done = 0;
        if (!GetConsoleScreenBufferInfo(out, &ci)) break;
        g_width = ci.srWindow.Right - ci.srWindow.Left + 1;
        g_height = ci.srWindow.Bottom - ci.srWindow.Top + 1;
        get(&d);
        GlobalMemoryStatusEx(&m);
        GetSystemTimes(&fi, &fk, &fu);
        GetLocalTime(&now);
        if (!paused && (first || seconds > 0.9)) {
            uint64_t busy = ft(fk) + ft(fu);
            if (busy > busy0 && !first) cpu = 100.0 - 100.0 * (ft(fi) - idle0) / (busy - busy0);
            idle0 = ft(fi); busy0 = busy;
            in_rate = max(d.s.loads - loads, 0) / 256.0 / seconds;
            out_rate = max(d.s.stores - stores, 0) / 256.0 / seconds;
            loads = d.s.loads; stores = d.s.stores;
            paging = paging * 0.7 + in_rate * 0.3;
            list_processes(query, seconds);
            last = t;
        }
        if (regroup) { list_processes(query, seconds); regroup = 0; }
        held = d.s.mem_bytes;
        stored = (uint64_t)(d.s.pages_zstd + d.s.pages_raw + d.s.pages_fill) * 4096;
        disk = (uint64_t)d.s.disk_pages * 4096;
        limit = m.ullTotalPageFile;
        commit = limit - m.ullAvailPageFile;
        programs = m.ullTotalPhys - m.ullAvailPhys;
        programs -= min(programs, held);
        /* Pressure: whichever is the closest to running out. That free RAM is low
         * says nothing: Windows only starts to swap then. */
        p_commit = 100.0 * commit / max(limit, 1);
        p_ram = 100.0 * held / (m.ullTotalPhys * 0.6);
        p = p_commit; why = L"memory promised to programs";
        if (p_ram > p) p = p_ram, why = L"RAM taken by compressed data";
        if (paging / 4 > p) p = paging / 4, why = L"programs waiting for swapped memory";      /* 400 MB/s: 100% */
        p = min(p, 100);
        if (last == t && !paused) { memmove(history, history + 1, sizeof history - sizeof *history); history[HISTORY - 1] = p; if (count < HISTORY) count++; }

        g_len = g_col = g_line = 0;
        raw(L"\x1b[H");
        color(BAR); put(L" xram %s", version);
        go(g_width - 34); put(L"%d of %d connections   %02d:%02d:%02d ", d.alive, d.wanted, now.wHour, now.wMinute, now.wSecond); go(g_width);
        newline(); newline();
        color(BOLD); put(L" Memory pressure  "); color(level(p));
        put(L"%s %.0f%%", p >= RED ? L"HIGH" : p >= YELLOW ? L"MEDIUM" : L"LOW", p);
        color(DIM); put(L"   mostly: %s%s", why, paused ? L"   PAUSED" : L"");
        newline();
        for (k = ROWS - 1; k >= 0 && g_height > 24; k--) {
            put(L" ");
            for (i = max(g_width - 2, 1); i > 0; i--) {
                double v = i <= min(count, HISTORY) ? history[HISTORY - i] : 0;
                int e = (int)(v * ROWS * 2 / 100 + 0.5) - k * 2;
                if (i <= count && k == 0 && e < 1) e = 1;
                color(level(v));
                put(L"%s", part[max(0, min(e, 2))]);
            }
            newline();
        }
        newline();

        half = g_width >= 90 ? g_width * 3 / 5 : g_width - 2;
        swprintf(text, 64, L"%.0f%%", cpu);
        bar(L"CPU", half, text, 1000, (uint64_t)(cpu * 10), GREEN, 0, GREEN);
        if (half < g_width - 2) { go(half + 4); color(PLAIN); put(L"Ratio        "); color(BOLD); if (held > (uint64_t)d.s.reserve_bytes) put(L"%.1fx", (double)stored / (held - d.s.reserve_bytes)); else put(L"-"); }
        newline();
        size_text(a, m.ullTotalPhys - m.ullAvailPhys); size_text(b, m.ullTotalPhys);
        swprintf(text, 64, L"%s / %s", a, b);
        bar(L"RAM", half, text, m.ullTotalPhys, programs, GREEN, held, BLUE);
        if (half < g_width - 2) { size_text(c, stored > held ? stored - held : 0); go(half + 4); color(PLAIN); put(L"RAM saved    "); color(BOLD); put(L"%s", c); }
        newline();
        size_text(a, stored); size_text(b, disk);
        swprintf(text, 64, L"%s / %s", a, b);
        bar(L"xram", half, text, disk, stored, BLUE, 0, BLUE);
        if (half < g_width - 2) { go(half + 4); color(PLAIN); put(L"Swapping in  "); color(BOLD); put(L"%.0f MB/s", in_rate); }
        newline();
        size_text(a, commit); size_text(b, limit);
        swprintf(text, 64, L"%s / %s", a, b);
        bar(L"Total", half, text, limit, commit, level(p_commit), 0, GREEN);
        if (half < g_width - 2) { go(half + 4); color(PLAIN); put(L"Swapping out "); color(BOLD); put(L"%.0f MB/s", out_rate); }
        newline();
        size_text(a, held);
        put(L"        "); color(GREEN); put(L"| "); color(DIM); put(L"programs and Windows   "); color(BLUE); put(L"| "); color(DIM); put(L"xram, %s of RAM", a);
        if (d.closed) { color(AMBER); put(L"   closed to free memory: %d", d.closed); }
        if (d.s.err_corrupt || d.s.err_dropped) { color(ALERT); put(L"   ERRORS: restart Windows"); }
        newline(); newline();

        color(BAR);
        put(g_group ? L"  COUNT  PROGRAM" : L"    PID  PROGRAM"); go(max(g_width - 58, 24));
        put(L"%10s %10s %11s %6s  ", L"MEMORY", L"IN RAM", L"OUT OF RAM", L"CPU"); go(g_width);
        newline();
        for (i = 0; i < g_rows && g_line < g_height - 1; i++) {
            row *r = &g_row[i];
            uint64_t away = r->all - r->ram;
            int cells = r->all ? (int)(away * 10 / r->all) : 0;
            size_text(a, r->all); size_text(b, r->ram); size_text(c, away);
            color(DIM); put(L"%7lu  ", g_group ? (DWORD)r->count : r->pid);
            color(PLAIN); put(L"%.*s", max(g_width - 58, 24) - 10, r->name); go(max(g_width - 58, 24));
            color(BOLD); put(L"%10s ", a); color(GREEN); put(L"%10s ", b); color(BLUE); put(L"%11s ", c);
            color(r->cpu >= 50 ? AMBER : PLAIN); put(L"%5.1f%%  ", r->cpu);
            for (k = 0; k < 10; k++) { color(k < 10 - cells ? GREEN : BLUE); put(r->all ? L"\u25a0" : L" "); }
            newline();
        }
        while (g_line < g_height - 1) newline();
        color(BOLD); put(L" q"); color(BAR); put(L" Quit "); color(BOLD); put(L"  s"); color(BAR); put(L" Sort: %s ", g_sorts[g_sort]);
        color(BOLD); put(L"  g"); color(BAR); put(L" %s ", g_group ? L"Single processes" : L"Group programs"); color(BOLD); put(L"  space"); color(BAR); put(paused ? L" Go on " : L" Pause ");
        color(PLAIN); raw(L"\x1b[K");
        WriteConsoleW(out, g_out, g_len, &n, NULL);
        first = 0;

        if (!keys) { Sleep(1000); continue; }
        for (t = GetTickCount64() + 1000; !done;) {
            ULONGLONG s = GetTickCount64();
            INPUT_RECORD r;
            wchar_t ch;
            if (s >= t || WaitForSingleObject(in, (DWORD)(t - s)) != WAIT_OBJECT_0) break;
            if (!ReadConsoleInputW(in, &r, 1, &n) || !n) break;
            if (r.EventType == WINDOW_BUFFER_SIZE_EVENT) { WriteConsoleW(out, L"\x1b[2J", 4, &n, NULL); break; }
            if (r.EventType != KEY_EVENT || !r.Event.KeyEvent.bKeyDown) continue;
            ch = r.Event.KeyEvent.uChar.UnicodeChar;
            if (ch == 'q' || ch == 'Q' || ch == 27 || ch == 3) done = 1;
            else if (ch == 's' || ch == 'S') { g_sort = (g_sort + 1) % 4; qsort(g_row, g_rows, sizeof *g_row, by); break; }
            else if (ch == 'g' || ch == 'G') { g_group = !g_group; regroup = 1; break; }
            else if (ch == ' ') { paused = !paused; break; }
        }
        if (done) break;
    }
    WriteConsoleW(out, L"\x1b[0m\x1b[?25h\x1b[?1049l", 18, &n, NULL);
    SetConsoleMode(out, old_out);
    if (keys) SetConsoleMode(in, old_in);
    return 1;
}
