/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Luca Bonaldo */
/* xramctl: installs xram, puts a pagefile on it at every boot, shows its state. */
#include "swap.h"
#include "dict.h"
#include "symbols.h"
#include <winioctl.h>
#include <ntddscsi.h>
#include <setupapi.h>
#include <newdev.h>
#include <stdlib.h>
#include <wchar.h>

#define SVC_NAME L"xramswap"
#define HWID L"Root\\xram"
#define DRV_PARAMS L"SYSTEM\\CurrentControlSet\\Services\\xram\\Parameters"

#define SETTINGS L"SOFTWARE\\xram"

static HANDLE g_stop;
static int uninstall_pending(void);
static int uninstall_finish(void);

/* The adapter the disk belongs to; it takes our own requests. */
static HANDLE open_adapter(int disk)
{
    SCSI_ADDRESS sa = { sizeof sa };
    HANDLE h = open_disk(disk, GENERIC_READ | GENERIC_WRITE);
    wchar_t p[32];
    DWORD n;
    BOOL ok;
    if (h == INVALID_HANDLE_VALUE) return h;
    ok = DeviceIoControl(h, IOCTL_SCSI_GET_ADDRESS, NULL, 0, &sa, sizeof sa, &n, NULL);
    CloseHandle(h);
    if (!ok) return INVALID_HANDLE_VALUE;
    swprintf(p, 32, L"\\\\.\\Scsi%d:", sa.PortNumber);
    return CreateFileW(p, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
}

static int get_stats(int disk, xr_stats *st)
{
#pragma pack(push, 4)       /* the reply follows the 28-byte header directly */
    struct { SRB_IO_CONTROL c; xr_stats s; } io = { 0 };
#pragma pack(pop)
    C_ASSERT(sizeof io == sizeof(SRB_IO_CONTROL) + sizeof(xr_stats));
    HANDLE h = open_adapter(disk);
    DWORD n;
    BOOL ok;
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

/* ---- releasing free pages ------------------------------------------------ */

/* The driver finds out which pagefile pages are free (driver/reclaim.c). It
 * needs to know where the pagefile is on the disk. A pagefile in use cannot be
 * opened, but NTFS describes it when asked about the whole volume. */


typedef struct {
    HANDLE adapter, volume;
    BYTE *buf;
    ULONGLONG first_page;       /* of the volume on the disk */
    xram_reclaim r;
} reclaimer;

static int reclaim_open(reclaimer *c)
{
    wchar_t vol[MAX_PATH];
    VOLUME_DISK_EXTENTS e;
    DWORD n, spc, bps, fc, tc;
    int disk = find_disk();
    memset(c, 0, sizeof *c);
    c->adapter = c->volume = INVALID_HANDLE_VALUE;
    if (disk < 0 || !find_volume(disk, vol, MAX_PATH)) return 0;
    c->adapter = open_adapter(disk);
    c->volume = CreateFileW(vol, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    c->buf = (BYTE *)VirtualAlloc(NULL, LAYOUT_BUF, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (c->adapter == INVALID_HANDLE_VALUE || c->volume == INVALID_HANDLE_VALUE || !c->buf) return 0;
    if (!DeviceIoControl(c->volume, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, NULL, 0, &e, sizeof e, &n, NULL) ||
        e.NumberOfDiskExtents != 1 || e.Extents[0].DiskNumber != (DWORD)disk || e.Extents[0].StartingOffset.QuadPart % XR_PAGE) return 0;
    c->first_page = e.Extents[0].StartingOffset.QuadPart / XR_PAGE;
    c->r.name_bytes = 2 * (unsigned)swprintf(c->r.name, XRAM_MAX_NAME, L"\\??\\%s\\pagefile.sys", vol + 4);
    wcscat(vol, L"\\");
    layout_known(&c->r.layout);
    return GetDiskFreeSpaceW(vol, &spc, &bps, &fc, &tc) && spc * bps == XR_PAGE && enable_privilege(SE_CREATE_PAGEFILE_NAME);
}

static void reclaim_close(reclaimer *c)
{
    if (c->adapter != INVALID_HANDLE_VALUE) CloseHandle(c->adapter);
    if (c->volume != INVALID_HANDLE_VALUE) CloseHandle(c->volume);
    if (c->buf) VirtualFree(c->buf, 0, MEM_RELEASE);
}

/* Read the extents of pagefile.sys into c->r.run. */
static int reclaim_send(reclaimer *c, unsigned op)
{
    DWORD n;
    c->r.magic = XRAM_RECLAIM_MAGIC;
    c->r.op = op;
    return DeviceIoControl(c->adapter, IOCTL_MINIPORT_PROCESS_SERVICE_IRP, &c->r, sizeof c->r, &c->r, sizeof c->r, &n, NULL) && n == sizeof c->r;
}

/* The order matters: see xr_scan_begin. */
static int reclaim_run(reclaimer *c, unsigned op)
{
    c->r.runs = 0;
    if (!reclaim_send(c, XRAM_RECLAIM_BEGIN)) return 0;
    if (c->r.result != XRAM_RECLAIM_OK) return 1;
    c->r.runs = pagefile_runs(c->volume, c->first_page, c->buf, c->r.run, XRAM_MAX_RUNS);
    return c->r.runs && reclaim_send(c, op);
}

static const wchar_t *reclaim_text(unsigned r)
{
    static const wchar_t *const t[] = { L"ok", L"this build of Windows is not supported", L"pagefile not found",
                                        L"unexpected structures", L"the map disagrees with Windows' count" };
    return r < ARRAYSIZE(t) ? t[r] : L"unknown";
}

/* Any sign that the map is not what we think it is ends this for good. */
static DWORD WINAPI reclaim_thread(void *stop)
{
    static reclaimer c;
    int disk = find_disk(), known = 0;
    DWORD wait = 0;
    if (!reclaim_open(&c) || !VirtualLock(c.buf, LAYOUT_BUF)) {
        fail(L"Freed pages are not released: open the xram volume");
        return 1;
    }
    while (WaitForSingleObject((HANDLE)stop, wait) == WAIT_TIMEOUT) {
        MEMORYSTATUSEX m = { sizeof m };
        xr_stats s;
        GlobalMemoryStatusEx(&m);
        wait = m.ullAvailPhys > m.ullTotalPhys / 3 ? 2000 : 300;
        if (!reclaim_run(&c, XRAM_RECLAIM_RELEASE)) continue;   /* short of memory: try again */
        if (c.r.result == XRAM_RECLAIM_OK && get_stats(disk, &s) && s.err_dropped) {
            stamp();
            say(L"error: Windows read %lld pages after they were released. Restart Windows. Freed pages are no longer released.", s.err_dropped);
            return 1;
        }
        if (c.r.result != XRAM_RECLAIM_OK) {
            stamp();
            say(L"Freed pages are not released: %s (kernel %08X/%08X, %u pages, free %u, map %u).", reclaim_text(c.r.result),
                c.r.kernel_time, c.r.kernel_size, c.r.size, c.r.free_count, c.r.map_free);
            return 1;
        }
        if (!known) { say(L"Releasing freed pages is on."); known = 1; }
    }
    return 0;
}

/* Some time after the start, when there are programs to learn from. */
static DWORD WINAPI dict_thread(void *stop)
{
    xram_dict *d;
    HANDLE a;
    DWORD n;
    if (WaitForSingleObject((HANDLE)stop, 45000) != WAIT_TIMEOUT) return 0;
    d = (xram_dict *)calloc(1, sizeof *d);
    a = open_adapter(find_disk());
    if (!d || a == INVALID_HANDLE_VALUE) return 1;
    d->magic = XRAM_DICT_MAGIC;
    d->bytes = (unsigned)dict_make(d->data, XRAM_DICT_MAX, NULL, 0, 1, NULL);
    stamp();
    if (!d->bytes) say(L"No dictionary: not enough to learn from.");
    else if (!DeviceIoControl(a, IOCTL_MINIPORT_PROCESS_SERVICE_IRP, d, sizeof *d, d, sizeof *d, &n, NULL)) fail(L"send the dictionary");
    else say(d->result == XR_OK ? L"Compressing with a dictionary of %u KB from now on." : L"The dictionary of %u KB was refused (%u).", d->bytes >> 10, d->result);
    SecureZeroMemory(d, sizeof *d);
    free(d);
    CloseHandle(a);
    return 0;
}

/* The event with which the driver reports that memory is full. */
static HANDLE full_event(void)
{
    typedef NTSTATUS(NTAPI *open_event_t)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES);
    open_event_t open = (open_event_t)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtOpenEvent");
    UNICODE_STRING us = { sizeof XRAM_FULL_EVENT - 2, sizeof XRAM_FULL_EVENT, (PWSTR)XRAM_FULL_EVENT };
    OBJECT_ATTRIBUTES oa;
    HANDLE h = NULL;
    InitializeObjectAttributes(&oa, &us, 0, NULL, NULL);
    return open && open(&h, SYNCHRONIZE | EVENT_MODIFY_STATE, &oa) >= 0 ? h : NULL;
}

static int reclaim_command(unsigned op)
{
    static reclaimer c;
    LARGE_INTEGER f, a, b;
    unsigned i;
    if (!reclaim_open(&c)) return fail(L"open the xram volume (run as administrator)");
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&a);
    if (!reclaim_run(&c, op)) return fail(L"reclaim");
    QueryPerformanceCounter(&b);
    say(L"%s (kernel %08X/%08X, %.1f ms)", reclaim_text(c.r.result), c.r.kernel_time, c.r.kernel_size, (b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart);
    say(L"pagefile %u pages, free: %u counted by Windows, %u in the map, %u not reserved either; released %llu",
        c.r.size, c.r.free_count, c.r.map_free, c.r.map_usable, c.r.released);
    say(L"reads of released pages: %llu gaps, %llu free, %llu in use, %llu unknown", c.r.reads[0], c.r.reads[1], c.r.reads[2], c.r.reads[3]);
    for (i = 0; i < 4 && c.r.odd[i].count; i++) say(L"  in use: read of %u pages at %u, released %u to %u", c.r.odd[i].count, c.r.odd[i].page, c.r.odd[i].first, c.r.odd[i].last);
    for (i = 0; i < c.r.runs && i < 8; i++) say(L"  file page %llu at disk page %llu, %llu pages", c.r.run[i].file_page, c.r.run[i].disk_page, c.r.run[i].count);
    reclaim_close(&c);
    return c.r.result != XRAM_RECLAIM_OK;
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
    if (uninstall_pending()) {
        svc_state(SERVICE_RUNNING, 0);
        rc = uninstall_finish();
        if (g_log) fclose(g_log);
        svc_state(SERVICE_STOPPED, rc);
        return;
    }
    rc = swap_on();
    if (!rc && !guard_init(g_stop, full_event(), 24 << 20)) { fail(L"start the out-of-memory guard"); rc = 1; }
    if (!rc) {
        say(L"Out-of-memory guard is on.");
        CreateThread(NULL, 0, reclaim_thread, g_stop, 0, NULL);
        CreateThread(NULL, 0, dict_thread, g_stop, 0, NULL);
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
    if (service_enabled(L"xramd")) { say(L"error: xram is installed without its driver; remove that first: xramd uninstall"); return 1; }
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
    RegDeleteKeyValueW(HKEY_LOCAL_MACHINE, SETTINGS, L"Uninstall");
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


/* Windows does not let go of a disk with a pagefile in use. Then xram, with its
 * guard, keeps running, and the service removes everything at the next start,
 * instead of turning swap on. */

static int uninstall_pending(void)
{
    DWORD v = 0, n = sizeof v;
    return !RegGetValueW(HKEY_LOCAL_MACHINE, SETTINGS, L"Uninstall", RRF_RT_REG_DWORD, NULL, &v, &n) && v;
}

/* 1: gone, or never there. 0: only after a restart. -1: failed. */
static int remove_device(void)
{
    SP_DEVINFO_DATA dd;
    HDEVINFO set = find_device(&dd);
    SP_DEVINSTALL_PARAMS_W ip = { sizeof ip };
    int r = 1;
    if (set == INVALID_HANDLE_VALUE) return 1;
    if (!SetupDiCallClassInstaller(DIF_REMOVE, set, &dd)) r = GetLastError() == ERROR_NOT_DISABLEABLE ? 0 : -1;
    else if (SetupDiGetDeviceInstallParamsW(set, &dd, &ip) && (ip.Flags & (DI_NEEDREBOOT | DI_NEEDRESTART))) r = 0;
    if (r < 0) fail(L"remove device (run as administrator)");
    SetupDiDestroyDeviceInfoList(set);
    return r;
}

/* Every update leaves a copy of the driver in Windows' driver store. */
static void remove_packages(void)
{
    wchar_t dir[MAX_PATH], p[MAX_PATH + 32];
    WIN32_FIND_DATAW f;
    HANDLE h;
    GetWindowsDirectoryW(dir, MAX_PATH);
    swprintf(p, MAX_PATH + 32, L"%s\\INF\\oem*.inf", dir);
    h = FindFirstFileW(p, &f);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        wchar_t who[64] = L"", cat[64] = L"";
        INFCONTEXT c;
        HINF inf;
        swprintf(p, MAX_PATH + 32, L"%s\\INF\\%s", dir, f.cFileName);
        inf = SetupOpenInfFileW(p, NULL, INF_STYLE_WIN4, NULL);
        if (inf == INVALID_HANDLE_VALUE) continue;
        if (SetupFindFirstLineW(inf, L"Version", L"Provider", &c)) SetupGetStringFieldW(&c, 1, who, 64, NULL);
        if (SetupFindFirstLineW(inf, L"Version", L"CatalogFile", &c)) SetupGetStringFieldW(&c, 1, cat, 64, NULL);
        SetupCloseInfFile(inf);
        if (!wcscmp(who, L"xram project") && !_wcsicmp(cat, L"xram.cat") && !SetupUninstallOEMInfW(f.cFileName, 0, NULL)) fail(f.cFileName);
    } while (FindNextFileW(h, &f));
    FindClose(h);
}

static void delete_service(SC_HANDLE scm, const wchar_t *name)
{
    SC_HANDLE s = OpenServiceW(scm, name, DELETE);
    if (!s) return;
    if (!DeleteService(s) && GetLastError() != ERROR_SERVICE_MARKED_FOR_DELETE) fail(name);
    CloseServiceHandle(s);
}

/* Once the device is gone. */
static int remove_rest(void)
{
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    wchar_t dir[MAX_PATH], sys[MAX_PATH], cmd[5 * MAX_PATH];
    STARTUPINFOW si = { sizeof si };
    PROCESS_INFORMATION pi;
    DWORD values = 1, keys = 1;
    HKEY k;
    if (!scm) return fail(L"service manager");
    remove_packages();
    delete_service(scm, L"xram");
    delete_service(scm, SVC_NAME);
    CloseServiceHandle(scm);
    RegDeleteKeyValueW(HKEY_LOCAL_MACHINE, SETTINGS, L"Layout");
    RegDeleteKeyValueW(HKEY_LOCAL_MACHINE, SETTINGS, L"Uninstall");
    if (!RegOpenKeyExW(HKEY_LOCAL_MACHINE, SETTINGS, 0, KEY_QUERY_VALUE, &k)) {
        RegQueryInfoKeyW(k, NULL, NULL, NULL, &keys, NULL, NULL, &values, NULL, NULL, NULL, NULL);
        RegCloseKey(k);
        if (!keys && !values) RegDeleteKeyW(HKEY_LOCAL_MACHINE, SETTINGS);
    }
    say(L"Removed.");
    /* A program cannot delete its own file, so this is left to a command that
     * waits for it to end. The folder stays if there is anything else in it. */
    ExpandEnvironmentStringsW(L"%ProgramFiles%\\xram", dir, MAX_PATH);
    GetSystemDirectoryW(sys, MAX_PATH);
    swprintf(cmd, 5 * MAX_PATH, L"\"%s\\cmd.exe\" /d /c \"\"%s\\ping.exe\" -n 6 127.0.0.1 >nul & del /q \"%s\\xramctl.exe\" \"%s\\xram.log\" & rmdir \"%s\"\"",
             sys, sys, dir, dir, dir);
    if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, sys, &si, &pi)) return fail(L"delete the program files");
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 0;
}

static int uninstall_finish(void)
{
    int r = remove_device();
    if (!r) say(L"error: the device is still in use; trying again at the next start");
    return r > 0 ? remove_rest() : 1;
}

static int uninstall(void)
{
    static const DWORD yes = 1;
    SC_HANDLE scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CREATE_SERVICE);
    LSTATUS e;
    int r;
    if (!scm) return fail(L"service manager (run as administrator)");
    r = remove_device();
    if (r > 0) { stop_service(scm); CloseServiceHandle(scm); return remove_rest(); }
    CloseServiceHandle(scm);
    if (r < 0) return 1;
    e = RegSetKeyValueW(HKEY_LOCAL_MACHINE, SETTINGS, L"Uninstall", REG_DWORD, &yes, sizeof yes);
    if (e) { SetLastError((DWORD)e); return fail(L"save settings"); }
    if (!service_enabled(SVC_NAME)) { say(L"Swap is in use, and the xram service is missing. Restart Windows and run this again."); return 1; }
    say(L"Swap is in use, so xram keeps running for now. Restart Windows to finish removing it.");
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
    say(L"released       %lld pages that Windows had freed", s.dropped);
    say(L"errors         out of memory %lld, corrupt %lld, released too early %lld", s.err_nomem, s.err_corrupt, s.err_dropped);
    return 0;
}

static int symbols(const wchar_t *pdb)
{
    xram_layout l;
    const wchar_t *e = layout_learn(pdb, &l);
    if (e) { say(L"error: %s", e); return 1; }
    say(L"Learned the layout of kernel %08X/%08X: partition %X, count %X, files %X; size %X, free %X, name %X, bitmaps %X, flags %X, lock %X, special %X; allocated %X, reserved %X.\nTakes effect at the next start of Windows.",
        l.time, l.image_size, l.partition, l.count, l.files, l.size, l.free, l.name, l.bitmaps, l.flags, l.lock, l.special, l.allocated, l.reserved);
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
    if (argc == 2 && !wcscmp(argv[1], L"check")) return reclaim_command(XRAM_RECLAIM_CHECK);
    if (argc == 2 && !wcscmp(argv[1], L"reclaim")) return reclaim_command(XRAM_RECLAIM_RELEASE);
    if (argc >= 2 && argc <= 3 && !wcscmp(argv[1], L"symbols")) return symbols(argc == 3 ? argv[2] : NULL);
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
        L"       xramctl symbols      after an update of Windows: learn from Microsoft's public symbols where\n"
        L"                            it notes freed pages (tells Microsoft the build of Windows)\n"
        L"       xramctl uninstall");
    return 2;
}
