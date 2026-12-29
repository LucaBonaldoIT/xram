/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Luca Bonaldo */
/* xramctl: installs xram, puts a pagefile on it at every boot, shows its state. */
#define UNICODE
#define _UNICODE
#define _CRT_SECURE_NO_WARNINGS
#include "../core/xr_core.h"    /* includes windows.h */
#include "../driver/xram_ioctl.h"
#include <winioctl.h>
#include <ntddscsi.h>
#include <winternl.h>
#include <setupapi.h>
#include <newdev.h>
#include <wtsapi32.h>
#include <objbase.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

#define SVC_NAME L"xramswap"
#define HWID L"Root\\xram"
#define DRV_PARAMS L"SYSTEM\\CurrentControlSet\\Services\\xram\\Parameters"

static FILE *g_log;             /* set when running as a service */

static void say(const wchar_t *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfwprintf(g_log ? g_log : stdout, fmt, ap);
    va_end(ap);
    fputwc(L'\n', g_log ? g_log : stdout);
    fflush(g_log ? g_log : stdout);
}

static int fail(const wchar_t *what)
{
    DWORD e = GetLastError();
    wchar_t msg[256] = L"";
    FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, e, 0, msg, 256, NULL);
    msg[wcscspn(msg, L"\r\n")] = 0;
    say(L"error: %s: %s (%lu)", what, msg, e);
    return 1;
}

/* ---- finding the disk --------------------------------------------------- */

static HANDLE open_disk(int n, DWORD access)
{
    wchar_t p[64];
    swprintf(p, 64, L"\\\\.\\PhysicalDrive%d", n);
    return CreateFileW(p, access, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
}

static int is_xram(HANDLE h)
{
    STORAGE_PROPERTY_QUERY q = { StorageDeviceProperty, PropertyStandardQuery };
    __declspec(align(8)) char b[1024] = { 0 };
    STORAGE_DEVICE_DESCRIPTOR *d = (STORAGE_DEVICE_DESCRIPTOR *)b;
    DWORD n;
    if (!DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof q, b, sizeof b - 1, &n, NULL)) return 0;
    return d->VendorIdOffset && d->ProductIdOffset && !strncmp(b + d->VendorIdOffset, "XRAM", 4) &&
           !strncmp(b + d->ProductIdOffset, "Compressed RAM", 14);
}

static int find_disk(void)
{
    int i;
    for (i = 0; i < 64; i++) {
        HANDLE h = open_disk(i, 0);
        int yes;
        if (h == INVALID_HANDLE_VALUE) continue;
        yes = is_xram(h);
        CloseHandle(h);
        if (yes) return i;
    }
    return -1;
}

static int get_stats(int disk, xr_stats *st)
{
#pragma pack(push, 4)       /* the reply follows the 28-byte header directly */
    struct { SRB_IO_CONTROL c; xr_stats s; } io = { 0 };
#pragma pack(pop)
    C_ASSERT(sizeof io == sizeof(SRB_IO_CONTROL) + sizeof(xr_stats));
    SCSI_ADDRESS sa = { sizeof sa };
    HANDLE h = open_disk(disk, GENERIC_READ | GENERIC_WRITE);
    wchar_t p[32];
    DWORD n;
    BOOL ok;
    if (h == INVALID_HANDLE_VALUE) return 0;
    ok = DeviceIoControl(h, IOCTL_SCSI_GET_ADDRESS, NULL, 0, &sa, sizeof sa, &n, NULL);
    CloseHandle(h);
    if (!ok) return 0;
    swprintf(p, 32, L"\\\\.\\Scsi%d:", sa.PortNumber);
    h = CreateFileW(p, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    io.c.HeaderLength = sizeof io.c;
    memcpy(io.c.Signature, XRAM_SIGNATURE, 8);
    io.c.Timeout = 10;
    io.c.ControlCode = XRAM_CTL_STATS;
    io.c.Length = sizeof io.s;
    ok = DeviceIoControl(h, IOCTL_SCSI_MINIPORT, &io, sizeof io, &io, sizeof io, &n, NULL);
    CloseHandle(h);
    if (!ok || io.c.ReturnCode) return 0;
    memcpy(st, &io.s, sizeof *st);
    return 1;
}

/* ---- pagefile ----------------------------------------------------------- */

/* Volume name without the trailing backslash, or 0 if there is none yet. */
static int find_volume(int disk, wchar_t *out, DWORD cch)
{
    wchar_t v[MAX_PATH];
    HANDLE f = FindFirstVolumeW(v, MAX_PATH);
    int found = 0;
    if (f == INVALID_HANDLE_VALUE) return 0;
    do {
        VOLUME_DISK_EXTENTS e;
        DWORD n;
        HANDLE h;
        size_t len = wcslen(v);
        if (len && v[len - 1] == L'\\') v[len - 1] = 0;
        h = CreateFileW(v, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE) continue;
        if (DeviceIoControl(h, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, NULL, 0, &e, sizeof e, &n, NULL) &&
            e.NumberOfDiskExtents == 1 && e.Extents[0].DiskNumber == (DWORD)disk) {
            wcsncpy(out, v, cch - 1);
            out[cch - 1] = 0;
            found = 1;
        }
        CloseHandle(h);
    } while (!found && FindNextVolumeW(f, v, MAX_PATH));
    FindVolumeClose(f);
    return found;
}

static int partition(int disk)
{
    HANDLE h = open_disk(disk, GENERIC_READ | GENERIC_WRITE);
    GET_LENGTH_INFORMATION len;
    CREATE_DISK cd = { PARTITION_STYLE_GPT };
    DRIVE_LAYOUT_INFORMATION_EX l = { 0 };
    static const GUID basic = { 0xebd0a0a2, 0xb9e5, 0x4433, { 0x87, 0xc0, 0x68, 0xb6, 0xb7, 0x26, 0x99, 0xc7 } };
    const DWORD mb = 1 << 20;
    BYTE *buf;
    DWORD n, i;
    int rc = 1;

    if (h == INVALID_HANDLE_VALUE) return fail(L"open disk");
    buf = (BYTE *)VirtualAlloc(NULL, mb, MEM_COMMIT, PAGE_READWRITE);
    /* Never write to a disk that is not ours or that holds anything. */
    if (!buf || !is_xram(h) || !ReadFile(h, buf, mb, &n, NULL) || n != mb) { fail(L"check disk"); goto out; }
    for (i = 0; i < mb; i++) if (buf[i]) { say(L"error: the xram disk is not empty"); goto out; }
    if (!DeviceIoControl(h, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0, &len, sizeof len, &n, NULL)) { fail(L"disk size"); goto out; }
    CoCreateGuid(&cd.Gpt.DiskId);
    cd.Gpt.MaxPartitionCount = 128;
    if (!DeviceIoControl(h, IOCTL_DISK_CREATE_DISK, &cd, sizeof cd, NULL, 0, &n, NULL)) { fail(L"initialise disk"); goto out; }
    l.PartitionStyle = PARTITION_STYLE_GPT;
    l.PartitionCount = 1;
    l.Gpt.DiskId = cd.Gpt.DiskId;
    l.Gpt.StartingUsableOffset.QuadPart = mb;
    l.Gpt.UsableLength.QuadPart = len.Length.QuadPart - 2 * (LONGLONG)mb;
    l.Gpt.MaxPartitionCount = 128;
    l.PartitionEntry[0].PartitionStyle = PARTITION_STYLE_GPT;
    l.PartitionEntry[0].StartingOffset.QuadPart = mb;
    l.PartitionEntry[0].PartitionLength.QuadPart = len.Length.QuadPart - 2 * (LONGLONG)mb;
    l.PartitionEntry[0].PartitionNumber = 1;
    l.PartitionEntry[0].RewritePartition = TRUE;
    l.PartitionEntry[0].Gpt.PartitionType = basic;
    CoCreateGuid(&l.PartitionEntry[0].Gpt.PartitionId);
    l.PartitionEntry[0].Gpt.Attributes = GPT_BASIC_DATA_ATTRIBUTE_NO_DRIVE_LETTER;
    wcscpy(l.PartitionEntry[0].Gpt.Name, L"xram");
    if (!DeviceIoControl(h, IOCTL_DISK_SET_DRIVE_LAYOUT_EX, &l, sizeof l, NULL, 0, &n, NULL)) { fail(L"create partition"); goto out; }
    DeviceIoControl(h, IOCTL_DISK_UPDATE_PROPERTIES, NULL, 0, NULL, 0, &n, NULL);
    rc = 0;
out:
    if (buf) VirtualFree(buf, 0, MEM_RELEASE);
    CloseHandle(h);
    return rc;
}

static int run(wchar_t *cmd)
{
    STARTUPINFOW si = { sizeof si };
    PROCESS_INFORMATION pi;
    DWORD code = 1;
    if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) return fail(cmd);
    if (WaitForSingleObject(pi.hProcess, 120000) != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 1);
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return (int)code;
}

static int enable_privilege(const wchar_t *name)
{
    HANDLE t;
    TOKEN_PRIVILEGES p = { 1 };
    BOOL ok;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &t)) return 0;
    p.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    ok = LookupPrivilegeValueW(NULL, name, &p.Privileges[0].Luid) && AdjustTokenPrivileges(t, FALSE, &p, 0, NULL, NULL) &&
         GetLastError() == ERROR_SUCCESS;
    CloseHandle(t);
    return ok;
}

typedef NTSTATUS(NTAPI *create_paging_file_t)(PUNICODE_STRING, PLARGE_INTEGER, PLARGE_INTEGER, ULONG);

static int swap_on(void)
{
    wchar_t vol[MAX_PATH], path[MAX_PATH + 32], cmd[MAX_PATH + 96], fs[32] = L"", sys[MAX_PATH];
    ULARGE_INTEGER avail;
    LARGE_INTEGER size, least;
    UNICODE_STRING us;
    NTSTATUS st;
    create_paging_file_t create;
    int disk = -1, i;

    for (i = 0; i < 120 && (disk = find_disk()) < 0; i++) Sleep(500);
    if (disk < 0) { say(L"error: no xram disk found; is the driver running?"); return 1; }
    if (!find_volume(disk, vol, MAX_PATH)) {
        if (partition(disk)) return 1;
        for (i = 0; i < 60 && !find_volume(disk, vol, MAX_PATH); i++) Sleep(500);
        if (i == 60) { say(L"error: Windows did not create a volume on the xram disk"); return 1; }
    }
    swprintf(path, MAX_PATH + 32, L"%s\\", vol);
    if (!GetVolumeInformationW(path, NULL, 0, NULL, NULL, NULL, fs, 32) || wcscmp(fs, L"NTFS")) {
        GetSystemDirectoryW(sys, MAX_PATH);
        swprintf(cmd, MAX_PATH + 96, L"\"%s\\format.com\" %s /FS:NTFS /A:4096 /V:XRAM /Q /Y", sys, vol);
        i = run(cmd);
        if (i) { say(L"error: format failed (%d)", i); return 1; }
    }
    if (!GetDiskFreeSpaceExW(path, &avail, NULL, NULL)) return fail(L"free space");
    size.QuadPart = (LONGLONG)(avail.QuadPart - (8 << 20)) & ~0xFFFFFll;
    if (size.QuadPart < 16 << 20) { say(L"The xram pagefile already exists."); return 0; }
    if (!enable_privilege(SE_CREATE_PAGEFILE_NAME)) return fail(L"pagefile privilege (run as administrator)");
    create = (create_paging_file_t)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtCreatePagingFile");
    if (!create) return fail(L"NtCreatePagingFile");
    swprintf(path, MAX_PATH + 32, L"\\??\\%s\\pagefile.sys", vol + 4); /* skip \\?\ */
    us.Buffer = path;
    us.Length = (USHORT)(wcslen(path) * 2);
    us.MaximumLength = us.Length + 2;
    /* Start small and let Windows grow it. When Windows shrinks it again, NTFS
     * unmaps the freed part, which is how xram learns that data is dead. */
    least.QuadPart = min(size.QuadPart, 256ll << 20);
    st = create(&us, &least, &size, 0);
    if (st < 0) { say(L"error: NtCreatePagingFile failed: 0x%08lX", (unsigned long)st); return 1; }
    say(L"Swap is on: %lld to %lld MB on xram disk %d", least.QuadPart >> 20, size.QuadPart >> 20, disk);
    return 0;
}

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
typedef NTSTATUS(NTAPI *open_event_t)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES);
static query_system_t p_query_system;
static query_process_t p_query_process;
static BYTE *g_procs;
static HANDLE g_stop, g_full;

/* Part of Windows, or needed to use it; closing them gains little or does harm. */
static int spared(const UNICODE_STRING *n)
{
    static const wchar_t *const names[] = {
        L"svchost.exe", L"csrss.exe", L"smss.exe", L"wininit.exe", L"winlogon.exe", L"services.exe", L"lsass.exe",
        L"lsaiso.exe", L"dwm.exe", L"explorer.exe", L"fontdrvhost.exe", L"sihost.exe", L"MsMpEng.exe", L"LogonUI.exe",
        L"Registry", L"Memory Compression", L"Secure System", L"System", L"vmmem", L"vmms.exe" };
    size_t i, len = n->Length / 2;
    if (!n->Buffer || !len) return 1;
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
        if (!t->h || WaitForSingleObject(t->h, 0) == WAIT_OBJECT_0) continue;
        if (TerminateProcess(t->h, ERROR_NOT_ENOUGH_MEMORY)) {
            *v = *t;
            memset(t, 0, sizeof *t);
            found = 1;
        } else {
            *error = GetLastError();
        }
    }
    ReleaseSRWLockExclusive(&g_targets_lock);
    return found;
}

static int guard_init(void)
{
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    open_event_t open = (open_event_t)(void *)GetProcAddress(nt, "NtOpenEvent");
    UNICODE_STRING us = { sizeof XRAM_FULL_EVENT - 2, sizeof XRAM_FULL_EVENT, (PWSTR)XRAM_FULL_EVENT };
    OBJECT_ATTRIBUTES oa;
    ULONG n;
    p_query_system = (query_system_t)(void *)GetProcAddress(nt, "NtQuerySystemInformation");
    p_query_process = (query_process_t)(void *)GetProcAddress(nt, "NtQueryInformationProcess");
    InitializeObjectAttributes(&oa, &us, 0, NULL, NULL);
    if (!open || !p_query_system || !p_query_process || open(&g_full, SYNCHRONIZE | EVENT_MODIFY_STATE, &oa) < 0) return 0;
    if (!SetProcessWorkingSetSizeEx(GetCurrentProcess(), 24 << 20, 64 << 20, QUOTA_LIMITS_HARDWS_MIN_ENABLE | QUOTA_LIMITS_HARDWS_MAX_DISABLE)) return 0;
    g_procs = (BYTE *)VirtualAlloc(NULL, PROC_BUF, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!g_procs || !VirtualLock(g_procs, PROC_BUF)) return 0;
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    if (p_query_system(5, g_procs, PROC_BUF, &n) < 0) return 0;
    return CreateThread(NULL, 0, watch_targets, NULL, 0, NULL) != NULL;
}

static void stamp(void)
{
    SYSTEMTIME t;
    GetLocalTime(&t);
    say(L"--- %04d-%02d-%02d %02d:%02d:%02d, %llu s after boot", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, GetTickCount64() / 1000);
}

static void guard_run(void)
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
        WaitForSingleObject(v.h, 15000);    /* its memory is free once it is gone */
        gone = GetTickCount64() - start;
        CloseHandle(v.h);
        /* Give waiting writes time to finish before looking again. */
        if (WaitForSingleObject(g_stop, 1000) == WAIT_OBJECT_0) break;
        ResetEvent(g_full);
        stamp();
        say(L"Memory was full: closed %s, which used %llu MB (took %llu ms).", v.name, (unsigned long long)(v.bytes >> 20), gone);
        _snwprintf(text, 255, L"Memory was full. To keep Windows running, xram closed %s, which used %llu MB.", v.name, (unsigned long long)(v.bytes >> 20));
        text[255] = 0;
        if (!v.session) v.session = WTSGetActiveConsoleSessionId();
        WTSSendMessageW(WTS_CURRENT_SERVER_HANDLE, v.session, title, sizeof title - 2, text, (DWORD)wcslen(text) * 2, MB_OK | MB_ICONWARNING, 0, &r, FALSE);
    }
}

/* ---- service ------------------------------------------------------------ */

static SERVICE_STATUS_HANDLE g_ssh;

static void svc_state(DWORD state, DWORD code)
{
    SERVICE_STATUS s = { SERVICE_WIN32_OWN_PROCESS };
    s.dwCurrentState = state;
    if (code) { s.dwWin32ExitCode = ERROR_SERVICE_SPECIFIC_ERROR; s.dwServiceSpecificExitCode = code; }
    s.dwControlsAccepted = state == SERVICE_RUNNING ? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN : 0;
    s.dwWaitHint = state == SERVICE_START_PENDING ? 180000 : 0;
    SetServiceStatus(g_ssh, &s);
}

static DWORD WINAPI svc_ctrl(DWORD c, DWORD t, void *d, void *x)
{
    (void)t; (void)d; (void)x;
    if (c == SERVICE_CONTROL_STOP || c == SERVICE_CONTROL_SHUTDOWN) { SetEvent(g_stop); return NO_ERROR; }
    return c == SERVICE_CONTROL_INTERROGATE ? NO_ERROR : ERROR_CALL_NOT_IMPLEMENTED;
}

static void WINAPI svc_main(DWORD argc, wchar_t **argv)
{
    wchar_t dir[MAX_PATH], p[MAX_PATH + 16];
    int rc;
    (void)argc; (void)argv;
    g_stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_ssh = RegisterServiceCtrlHandlerExW(SVC_NAME, svc_ctrl, NULL);
    svc_state(SERVICE_START_PENDING, 0);
    GetModuleFileNameW(NULL, dir, MAX_PATH);
    *(wcsrchr(dir, L'\\') + 1) = 0;
    swprintf(p, MAX_PATH + 16, L"%sxram.log", dir);
    g_log = _wfopen(p, L"a");
    stamp();
    rc = swap_on();
    if (!rc && !guard_init()) { fail(L"start the out-of-memory guard"); rc = 1; }
    if (!rc) {
        say(L"Out-of-memory guard is on.");
        svc_state(SERVICE_RUNNING, 0);
        guard_run();
    }
    if (g_log) fclose(g_log);
    svc_state(SERVICE_STOPPED, rc);
}

/* ---- install ------------------------------------------------------------ */

static HDEVINFO find_device(SP_DEVINFO_DATA *dd)
{
    HDEVINFO set = SetupDiGetClassDevsW(NULL, L"ROOT", NULL, DIGCF_ALLCLASSES);
    DWORD i;
    if (set == INVALID_HANDLE_VALUE) return set;
    dd->cbSize = sizeof *dd;
    for (i = 0; SetupDiEnumDeviceInfo(set, i, dd); i++) {
        wchar_t id[512] = L"";
        if (SetupDiGetDeviceRegistryPropertyW(set, dd, SPDRP_HARDWAREID, NULL, (BYTE *)id, sizeof id - 4, NULL) && !_wcsicmp(id, HWID)) return set;
    }
    SetupDiDestroyDeviceInfoList(set);
    return INVALID_HANDLE_VALUE;
}

static int set_param(const wchar_t *name, DWORD v)
{
    LSTATUS e = RegSetKeyValueW(HKEY_LOCAL_MACHINE, DRV_PARAMS, name, REG_DWORD, &v, sizeof v);
    SetLastError((DWORD)e);
    return e == ERROR_SUCCESS;
}

/* Stop the service, so that its program file can be replaced. */
static void stop_service(SC_HANDLE scm)
{
    SC_HANDLE s = OpenServiceW(scm, SVC_NAME, SERVICE_STOP | SERVICE_QUERY_STATUS);
    SERVICE_STATUS st;
    int i;
    if (!s) return;
    ControlService(s, SERVICE_CONTROL_STOP, &st);
    for (i = 0; i < 100 && QueryServiceStatus(s, &st) && st.dwCurrentState != SERVICE_STOPPED; i++) Sleep(100);
    CloseServiceHandle(s);
}

static int install(DWORD percent, DWORD size_mb)
{
    static const GUID cls = { 0x4D36E97B, 0xE325, 0x11CE, { 0xBF, 0xC1, 0x08, 0x00, 0x2B, 0xE1, 0x03, 0x18 } };
    wchar_t self[MAX_PATH], inf[MAX_PATH + 16], dir[MAX_PATH], exe[MAX_PATH + 32], bin[MAX_PATH + 48];
    SP_DEVINFO_DATA dd = { sizeof dd };
    HDEVINFO set;
    SC_HANDLE scm, svc;
    BOOL reboot = FALSE, copied;
    int i;

    GetModuleFileNameW(NULL, self, MAX_PATH);
    wcscpy(inf, self);
    wcscpy(wcsrchr(inf, L'\\') + 1, L"xram.inf");
    if (GetFileAttributesW(inf) == INVALID_FILE_ATTRIBUTES) return fail(inf);
    set = find_device(&dd);
    if (set == INVALID_HANDLE_VALUE) {
        static const wchar_t ids[] = HWID L"\0";
        set = SetupDiCreateDeviceInfoList(&cls, NULL);
        dd.cbSize = sizeof dd;
        if (set == INVALID_HANDLE_VALUE || !SetupDiCreateDeviceInfoW(set, L"SCSIAdapter", &cls, NULL, NULL, DICD_GENERATE_ID, &dd) ||
            !SetupDiSetDeviceRegistryPropertyW(set, &dd, SPDRP_HARDWAREID, (const BYTE *)ids, sizeof ids) ||
            !SetupDiCallClassInstaller(DIF_REGISTERDEVICE, set, &dd))
            return fail(L"create device");
    }
    if (!set_param(L"SizePercent", percent) || !set_param(L"SizeMB", size_mb)) return fail(L"save settings (run as administrator)");
    if (!UpdateDriverForPlugAndPlayDevicesW(NULL, HWID, inf, INSTALLFLAG_FORCE, &reboot)) {
        fail(L"install driver");
        SetupDiCallClassInstaller(DIF_REMOVE, set, &dd);
        return 1;
    }
    SetupDiDestroyDeviceInfoList(set);

    ExpandEnvironmentStringsW(L"%ProgramFiles%\\xram", dir, MAX_PATH);
    CreateDirectoryW(dir, NULL);
    scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CREATE_SERVICE);
    if (!scm) return fail(L"service manager");
    stop_service(scm);
    swprintf(exe, MAX_PATH + 32, L"%s\\xramctl.exe", dir);
    /* The service's process can outlive its "stopped" state for a moment. */
    copied = !_wcsicmp(self, exe);
    for (i = 0; !copied && i < 100; i++) {
        copied = CopyFileW(self, exe, FALSE);
        if (!copied && GetLastError() != ERROR_SHARING_VIOLATION) break;
        if (!copied) Sleep(100);
    }
    if (!copied) return fail(L"copy xramctl.exe");
    swprintf(bin, MAX_PATH + 48, L"\"%s\" service", exe);
    svc = CreateServiceW(scm, SVC_NAME, L"xram swap", SERVICE_START | SERVICE_CHANGE_CONFIG, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START,
                         SERVICE_ERROR_NORMAL, bin, NULL, NULL, NULL, NULL, NULL);
    if (!svc && GetLastError() == ERROR_SERVICE_EXISTS) svc = OpenServiceW(scm, SVC_NAME, SERVICE_START);
    if (!svc) return fail(L"create service");
    if (reboot) {
        say(L"Installed. Restart Windows to finish.");
        reboot = FALSE;
    } else {
        say(L"Installed.");
        reboot = swap_on();     /* reused as the exit code */
        if (!reboot && !StartServiceW(svc, 0, NULL)) reboot = fail(L"start service");
    }
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return reboot == TRUE;
}


static int uninstall(void)
{
    SP_DEVINFO_DATA dd;
    HDEVINFO set = find_device(&dd);
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT), svc;
    SP_DEVINSTALL_PARAMS_W ip = { sizeof ip };
    if (!scm) return fail(L"service manager");
    stop_service(scm);
    svc = OpenServiceW(scm, SVC_NAME, DELETE);
    if (svc) { if (!DeleteService(svc)) return fail(L"remove service (run as administrator)"); CloseServiceHandle(svc); }
    CloseServiceHandle(scm);
    if (set == INVALID_HANDLE_VALUE) { say(L"The xram device is not installed."); return 0; }
    if (!SetupDiCallClassInstaller(DIF_REMOVE, set, &dd)) return fail(L"remove device");
    if (SetupDiGetDeviceInstallParamsW(set, &dd, &ip) && (ip.Flags & (DI_NEEDREBOOT | DI_NEEDRESTART)))
        say(L"Swap is in use. Restart Windows to finish removing xram.");
    else
        say(L"Removed.");
    SetupDiDestroyDeviceInfoList(set);
    return 0;
}

static int status(void)
{
    int disk = find_disk();
    xr_stats s;
    int64_t pages, used;
    if (disk < 0) { say(L"xram is not running."); return 1; }
    if (!get_stats(disk, &s)) return fail(L"read statistics (run as administrator)");
    pages = s.pages_zstd + s.pages_raw + s.pages_fill;
    used = s.mem_bytes - s.reserve_bytes;
    say(L"disk           %8lld MB  (PhysicalDrive%d, zstd)", s.disk_pages >> 8, disk);
    say(L"data stored    %8lld MB", pages >> 8);
    say(L"compressed to  %8lld MB", s.compr_bytes >> 20);
    say(L"RAM used       %8lld MB  (plus %lld MB fixed)", used >> 20, (s.reserve_bytes + s.meta_bytes) >> 20);
    if (used) say(L"ratio          %8.2f", (double)pages * XR_PAGE / (double)used);
    say(L"pages          zstd %lld, incompressible %lld, same-filled %lld", s.pages_zstd, s.pages_raw, s.pages_fill);
    say(L"operations     reads %lld, writes %lld, discards %lld", s.loads, s.stores, s.discards);
    say(L"errors         out of memory %lld, corrupt %lld", s.err_nomem, s.err_corrupt);
    return 0;
}

int wmain(int argc, wchar_t **argv)
{
    if (argc >= 2 && !wcscmp(argv[1], L"service")) {
        SERVICE_TABLE_ENTRYW t[] = { { SVC_NAME, svc_main }, { NULL, NULL } };
        return StartServiceCtrlDispatcherW(t) ? 0 : fail(L"service");
    }
    if (argc == 2 && !wcscmp(argv[1], L"status")) return status();
    if (argc == 2 && !wcscmp(argv[1], L"start")) return swap_on();
    if (argc == 2 && !wcscmp(argv[1], L"uninstall")) return uninstall();
    if (argc == 2 && !wcscmp(argv[1], L"install")) return install(100, 0);
    if (argc == 4 && !wcscmp(argv[1], L"install") && !wcscmp(argv[2], L"--size")) {
        wchar_t *end;
        unsigned long v = wcstoul(argv[3], &end, 10);
        if (!wcscmp(end, L"%") && v >= 1 && v <= 400) return install(v, 0);
        if (!_wcsicmp(end, L"MB") && v >= 64 && v <= 1024 * 1024) return install(100, v);
    }
    say(L"usage: xramctl install [--size 100%% | --size 8192MB]\n"
        L"       xramctl status\n"
        L"       xramctl start        put the pagefile on xram now (done at every boot)\n"
        L"       xramctl uninstall");
    return 2;
}
