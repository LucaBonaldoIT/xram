/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Luca Bonaldo */
#include "swap.h"
#include <wtsapi32.h>
#include <stdlib.h>
#include <wchar.h>

/* ---- out of memory ------------------------------------------------------ */

/* Windows stops with a blue screen when RAM and every pagefile are full. Before
 * that happens, close the program that uses the most memory. At that point even
 * listing or opening processes fails, so a second thread keeps handles to the
 * largest programs open, and closing one needs nothing but the handle. */

typedef struct {                /* start of SYSTEM_PROCESS_INFORMATION, 64-bit */
    ULONG next, threads;
    BYTE reserved1[48];
    UNICODE_STRING name;
    LONG priority;
    HANDLE pid, parent;
    ULONG handles, session;
    ULONG_PTR key;
    SIZE_T peak_virtual, virtual_size;
    ULONG faults;
    SIZE_T peak_ws, ws, q1, q2, q3, q4, pagefile, peak_pagefile, private_bytes;
} proc_info;
C_ASSERT(FIELD_OFFSET(proc_info, name) == 56 && FIELD_OFFSET(proc_info, pid) == 80 && FIELD_OFFSET(proc_info, private_bytes) == 200);

#define PROC_BUF (8u << 20)
#define MIN_VICTIM (64u << 20)

typedef NTSTATUS(NTAPI *query_system_t)(ULONG, PVOID, ULONG, PULONG);
typedef NTSTATUS(NTAPI *query_process_t)(HANDLE, ULONG, PVOID, ULONG, PULONG);
typedef NTSTATUS(NTAPI *terminate_t)(HANDLE, NTSTATUS);
static terminate_t p_terminate;     /* TerminateProcess reads the registry first, which may be paged out */
static query_system_t p_query_system;
static query_process_t p_query_process;
static BYTE *g_procs;
static HANDLE g_stop, g_full;
void (*g_explain)(void);                /* logs why memory was found full */

wchar_t g_protect[512];
int g_message = 1;
static int listed(const wchar_t *list, const wchar_t *name, size_t len)
{
    while (*list) {
        size_t n = wcscspn(list, L";");
        if (n == len && !_wcsnicmp(list, name, n)) return 1;
        list += n + (list[n] == L';');
    }
    return 0;
}

/* Part of Windows, or needed to use it; closing them gains little or does harm. */
static int spared(const UNICODE_STRING *n)
{
    static const wchar_t *const names[] = {
        L"svchost.exe", L"csrss.exe", L"smss.exe", L"wininit.exe", L"winlogon.exe", L"services.exe", L"lsass.exe",
        L"lsaiso.exe", L"dwm.exe", L"explorer.exe", L"fontdrvhost.exe", L"sihost.exe", L"MsMpEng.exe", L"LogonUI.exe",
        L"Registry", L"Memory Compression", L"Secure System", L"System", L"vmmem", L"vmms.exe", L"xramd.exe", L"xramctl.exe" };
    size_t i, len = n->Length / 2;
    if (!n->Buffer || !len || listed(g_protect, n->Buffer, len)) return 1;
    for (i = 0; i < ARRAYSIZE(names); i++)
        if (wcslen(names[i]) == len && !_wcsnicmp(names[i], n->Buffer, len)) return 1;
    return 0;
}

#define TARGETS 4

typedef struct {
    HANDLE h;
    SIZE_T bytes;
    DWORD session;
    wchar_t name[64];
} target_t;

static target_t g_targets[TARGETS];     /* largest first */
static SRWLOCK g_targets_lock = SRWLOCK_INIT;

/* Fill t with the largest programs that may be closed. */
static void list_targets(target_t *t)
{
    SIZE_T below = (SIZE_T)-1;
    ULONG n;
    int count = 0;
    memset(t, 0, TARGETS * sizeof *t);
    if (p_query_system(5 /* SystemProcessInformation */, g_procs, PROC_BUF, &n) < 0) return;
    while (count < TARGETS) {
        proc_info *p = (proc_info *)g_procs, *best = NULL;
        ULONG critical = 1;
        HANDLE h;
        for (;; p = (proc_info *)((BYTE *)p + p->next)) {
            if ((ULONG_PTR)p->pid > 4 && (DWORD)(ULONG_PTR)p->pid != GetCurrentProcessId() && p->private_bytes >= MIN_VICTIM &&
                p->private_bytes < below && (!best || p->private_bytes > best->private_bytes) && !spared(&p->name))
                best = p;
            if (!p->next) break;
        }
        if (!best) return;
        below = best->private_bytes;
        h = OpenProcess(PROCESS_TERMINATE | PROCESS_QUERY_INFORMATION | SYNCHRONIZE, FALSE, (DWORD)(ULONG_PTR)best->pid);
        if (!h) continue;
        if (p_query_process(h, 29 /* ProcessBreakOnTermination */, &critical, sizeof critical, NULL) < 0 || critical) { CloseHandle(h); continue; }
        t[count].h = h;
        t[count].bytes = best->private_bytes;
        t[count].session = best->session;
        _snwprintf(t[count].name, 63, L"%.*s", best->name.Length / 2, best->name.Buffer);
        count++;
    }
}

static DWORD WINAPI watch_targets(void *arg)
{
    (void)arg;
    do {
        target_t fresh[TARGETS], old[TARGETS];
        MEMORYSTATUSEX m = { sizeof m };
        int i;
        GlobalMemoryStatusEx(&m);
        if (m.ullAvailPhys > m.ullTotalPhys / 3) continue;
        list_targets(fresh);
        if (!fresh[0].h) continue;      /* keep what we have */
        AcquireSRWLockExclusive(&g_targets_lock);
        memcpy(old, g_targets, sizeof old);
        memcpy(g_targets, fresh, sizeof fresh);
        ReleaseSRWLockExclusive(&g_targets_lock);
        for (i = 0; i < TARGETS; i++) if (old[i].h) CloseHandle(old[i].h);
    } while (WaitForSingleObject(g_stop, 500) == WAIT_TIMEOUT);
    return 0;
}

/* Close the largest program that is still running; the caller owns v->h. */
static int close_largest(target_t *v, DWORD *error)
{
    int i, found = 0;
    AcquireSRWLockExclusive(&g_targets_lock);
    for (i = 0; i < TARGETS && !found; i++) {
        target_t *t = &g_targets[i];
        NTSTATUS st;
        if (!t->h || WaitForSingleObject(t->h, 0) == WAIT_OBJECT_0) continue;
        st = p_terminate(t->h, (NTSTATUS)0xC0000017 /* STATUS_NO_MEMORY */);
        if (st >= 0) {
            *v = *t;
            memset(t, 0, sizeof *t);
            found = 1;
        } else {
            *error = (DWORD)st;
        }
    }
    ReleaseSRWLockExclusive(&g_targets_lock);
    return found;
}

int guard_init(HANDLE stop, HANDLE full, SIZE_T ws)
{
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    ULONG n;
    g_stop = stop;
    g_full = full;
    p_query_system = (query_system_t)(void *)GetProcAddress(nt, "NtQuerySystemInformation");
    p_query_process = (query_process_t)(void *)GetProcAddress(nt, "NtQueryInformationProcess");
    p_terminate = (terminate_t)(void *)GetProcAddress(nt, "NtTerminateProcess");
    if (!stop || !full || !p_query_system || !p_query_process || !p_terminate) return 0;
    if (!SetProcessWorkingSetSizeEx(GetCurrentProcess(), ws, ws * 3, QUOTA_LIMITS_HARDWS_MIN_ENABLE | QUOTA_LIMITS_HARDWS_MAX_DISABLE)) return 0;
    g_procs = (BYTE *)VirtualAlloc(NULL, PROC_BUF, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!g_procs || !VirtualLock(g_procs, PROC_BUF)) return 0;
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    if (p_query_system(5, g_procs, PROC_BUF, &n) < 0) return 0;
    return CreateThread(NULL, 0, watch_targets, NULL, 0, NULL) != NULL;
}


void guard_run(void)
{
    HANDLE w[2];
    w[0] = g_stop;
    w[1] = g_full;
    while (WaitForMultipleObjects(2, w, FALSE, INFINITE) == WAIT_OBJECT_0 + 1) {
        wchar_t text[256];
        static wchar_t title[] = L"xram";
        target_t v;
        DWORD r, error = 0;
        ULONGLONG start = GetTickCount64(), gone;
        /* No logging until memory is free again: writing a file needs some. */
        while (!close_largest(&v, &error) && GetTickCount64() - start < 20000)
            if (WaitForSingleObject(g_stop, 100) == WAIT_OBJECT_0) return;
        if (GetTickCount64() - start >= 20000) {
            ResetEvent(g_full);
            stamp();
            say(L"Memory is full, and no program could be closed (error %lu).", error);
            continue;
        }
        WaitForSingleObject(v.h, 45000);    /* its memory is free once it is gone; closing another meanwhile would not help */
        gone = GetTickCount64() - start;
        CloseHandle(v.h);
        /* Give waiting writes time to finish before looking again. */
        if (WaitForSingleObject(g_stop, 1000) == WAIT_OBJECT_0) break;
        ResetEvent(g_full);
        stamp();
        say(L"Memory was full: closed %s, which used %llu MB (took %llu ms).", v.name, (unsigned long long)(v.bytes >> 20), gone);
        if (g_explain) g_explain();
        if (!g_message) continue;
        _snwprintf(text, 255, L"Memory was full. To keep Windows running, xram closed %s, which used %llu MB.", v.name, (unsigned long long)(v.bytes >> 20));
        text[255] = 0;
        if (!v.session) v.session = WTSGetActiveConsoleSessionId();
        WTSSendMessageW(WTS_CURRENT_SERVER_HANDLE, v.session, title, sizeof title - 2, text, (DWORD)wcslen(text) * 2, MB_OK | MB_ICONWARNING, 0, &r, FALSE);
    }
}
