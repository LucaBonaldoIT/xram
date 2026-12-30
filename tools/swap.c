/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Luca Bonaldo */
/* Finds the xram disk and puts a pagefile on it. */
#include "swap.h"
#include <winioctl.h>
#include <objbase.h>
#include <stdarg.h>
#include <stdlib.h>
#include <wchar.h>

FILE *g_log;

void say(const wchar_t *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfwprintf(g_log ? g_log : stdout, fmt, ap);
    va_end(ap);
    fputwc(L'\n', g_log ? g_log : stdout);
    fflush(g_log ? g_log : stdout);
}

void stamp(void)
{
    SYSTEMTIME t;
    GetLocalTime(&t);
    say(L"--- %04d-%02d-%02d %02d:%02d:%02d, %llu s after boot", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, GetTickCount64() / 1000);
}

int fail(const wchar_t *what)
{
    DWORD e = GetLastError();
    wchar_t msg[256] = L"";
    FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, e, 0, msg, 256, NULL);
    msg[wcscspn(msg, L"\r\n")] = 0;
    say(L"error: %s: %s (%lu)", what, msg, e);
    return 1;
}

/* ---- finding the disk --------------------------------------------------- */

HANDLE open_disk(int n, DWORD access)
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

int find_disk(void)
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

/* ---- pagefile ----------------------------------------------------------- */

/* Volume name without the trailing backslash, or 0 if there is none yet. */
int find_volume(int disk, wchar_t *out, DWORD cch)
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

int enable_privilege(const wchar_t *name)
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

/* ---- BitLocker ------------------------------------------------------------ */

/* With device encryption on, Windows encrypts every new fixed disk by itself.
 * Encrypted data does not compress, so xram would need more RAM than it saves.
 * It also protects nothing here: this disk only exists in RAM. So encryption is
 * turned off for this volume, and only for this one. */

static int volume_encrypted(const wchar_t *vol)
{
    HANDLE h = CreateFileW(vol, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    VOLUME_DISK_EXTENTS e;
    LARGE_INTEGER at;
    BYTE *b;
    DWORD n = 0;
    int yes = 0;
    BOOL ok;
    if (h == INVALID_HANDLE_VALUE) return 0;
    ok = DeviceIoControl(h, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, NULL, 0, &e, sizeof e, &n, NULL);
    CloseHandle(h);
    if (!ok || e.NumberOfDiskExtents != 1) return 0;
    h = open_disk((int)e.Extents[0].DiskNumber, GENERIC_READ);  /* below BitLocker */
    if (h == INVALID_HANDLE_VALUE) return 0;
    b = (BYTE *)VirtualAlloc(NULL, 4096, MEM_COMMIT, PAGE_READWRITE);
    at = e.Extents[0].StartingOffset;
    if (b && SetFilePointerEx(h, at, NULL, FILE_BEGIN) && ReadFile(h, b, 4096, &n, NULL) && n == 4096) yes = !memcmp(b + 3, "-FVE-FS-", 8);
    if (b) VirtualFree(b, 0, MEM_RELEASE);
    CloseHandle(h);
    return yes;
}

static void decrypt(const wchar_t *vol)
{
    wchar_t sys[MAX_PATH], cmd[2 * MAX_PATH];
    int i;
    GetSystemDirectoryW(sys, MAX_PATH);
    swprintf(cmd, 2 * MAX_PATH, L"\"%s\\manage-bde.exe\" -off %s\\", sys, vol);
    run(cmd);
    for (i = 0; i < 150 && volume_encrypted(vol); i++) Sleep(100);
    if (i == 150) say(L"warning: BitLocker is still encrypting the xram volume; xram will save little or no memory");
    else say(L"BitLocker had started to encrypt the xram volume; turned off for this volume.");
}

/* Encryption can also start later. */
static DWORD WINAPI watch_encryption(void *arg)
{
    wchar_t *vol = (wchar_t *)arg;
    int i;
    for (i = 0; i < 600; i++, Sleep(i < 120 ? 500 : 5000)) if (volume_encrypted(vol)) decrypt(vol);
    free(vol);
    return 0;
}

static void keep_unencrypted(const wchar_t *vol)
{
    wchar_t sys[MAX_PATH], c[16];
    wchar_t *copy = _wcsdup(vol);
    int i;
    HANDLE t;
    GetSystemDirectoryW(sys, MAX_PATH);
    swprintf(c, 16, L"\\\\.\\%c:", sys[0]);
    /* Where Windows' own disk is encrypted, this one is about to be. */
    if (volume_encrypted(c)) for (i = 0; i < 80 && !volume_encrypted(vol); i++) Sleep(100);
    if (volume_encrypted(vol)) decrypt(vol);
    t = copy ? CreateThread(NULL, 0, watch_encryption, copy, 0, NULL) : NULL;
    if (t) CloseHandle(t);
}

typedef NTSTATUS(NTAPI *create_paging_file_t)(PUNICODE_STRING, PLARGE_INTEGER, PLARGE_INTEGER, ULONG);

int swap_on(void)
{
    wchar_t vol[MAX_PATH], path[MAX_PATH + 32], cmd[MAX_PATH + 96], fs[32] = L"", sys[MAX_PATH];
    ULARGE_INTEGER avail;
    LARGE_INTEGER size;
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
    keep_unencrypted(vol);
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
    /* Full size at once: free pages cost nothing, and programs are refused
     * memory while Windows is still busy growing a pagefile. */
    st = create(&us, &size, &size, 0);
    if (st < 0) { say(L"error: NtCreatePagingFile failed: 0x%08lX", (unsigned long)st); return 1; }
    say(L"Swap is on: %lld MB on xram disk %d", size.QuadPart >> 20, disk);
    return 0;
}


/* A pagefile in use cannot be opened, but NTFS describes it when asked about the
 * whole volume. */
unsigned pagefile_runs(HANDLE volume, ULONGLONG first_page, BYTE *buf, xram_run *run, unsigned max)
{
    static const wchar_t want[] = L"pagefile.sys";
    QUERY_FILE_LAYOUT_INPUT in = { 0 };
    unsigned runs = 0;
    DWORD n;
    in.Flags = QUERY_FILE_LAYOUT_RESTART | QUERY_FILE_LAYOUT_INCLUDE_NAMES | QUERY_FILE_LAYOUT_INCLUDE_STREAMS |
               QUERY_FILE_LAYOUT_INCLUDE_EXTENTS | QUERY_FILE_LAYOUT_INCLUDE_STREAMS_WITH_NO_CLUSTERS_ALLOCATED;
    in.FilterType = QUERY_FILE_LAYOUT_FILTER_TYPE_NONE;
    for (; DeviceIoControl(volume, FSCTL_QUERY_FILE_LAYOUT, &in, sizeof in, buf, LAYOUT_BUF, &n, NULL); in.Flags &= ~QUERY_FILE_LAYOUT_RESTART) {
        QUERY_FILE_LAYOUT_OUTPUT *o = (QUERY_FILE_LAYOUT_OUTPUT *)buf;
        FILE_LAYOUT_ENTRY *f = (FILE_LAYOUT_ENTRY *)(buf + o->FirstFileOffset);
        DWORD k;
        for (k = 0; k < o->FileEntryCount; k++, f = (FILE_LAYOUT_ENTRY *)((BYTE *)f + f->NextFileOffset)) {
            FILE_LAYOUT_NAME_ENTRY *m = (FILE_LAYOUT_NAME_ENTRY *)((BYTE *)f + f->FirstNameOffset);
            STREAM_LAYOUT_ENTRY *s = (STREAM_LAYOUT_ENTRY *)((BYTE *)f + f->FirstStreamOffset);
            int match = 0;
            while (f->FirstNameOffset) {
                /* 5 is the root directory of an NTFS volume */
                if ((m->ParentFileReferenceNumber & 0xFFFFFFFFFFFFull) == 5 && m->FileNameLength == sizeof want - 2 &&
                    !_wcsnicmp(m->FileName, want, ARRAYSIZE(want) - 1)) match = 1;
                if (!m->NextNameOffset) break;
                m = (FILE_LAYOUT_NAME_ENTRY *)((BYTE *)m + m->NextNameOffset);
            }
            while (match && f->FirstStreamOffset) {
                if (s->AttributeTypeCode == 0x80 /* data */ && s->ExtentInformationOffset) {
                    RETRIEVAL_POINTERS_BUFFER *p = &((STREAM_EXTENT_ENTRY *)((BYTE *)s + s->ExtentInformationOffset))->ExtentInformation.RetrievalPointers;
                    LONGLONG v = p->StartingVcn.QuadPart;
                    DWORD i;
                    for (i = 0; i < p->ExtentCount; v = p->Extents[i++].NextVcn.QuadPart) {
                        xram_run *u = &run[runs];
                        if (p->Extents[i].Lcn.QuadPart < 0) continue;
                        if (runs == max) return runs;   /* the rest is just not released */
                        u->file_page = v;
                        u->disk_page = first_page + p->Extents[i].Lcn.QuadPart;
                        u->count = p->Extents[i].NextVcn.QuadPart - v;
                        runs++;
                    }
                }
                if (!s->NextStreamOffset) break;
                s = (STREAM_LAYOUT_ENTRY *)((BYTE *)s + s->NextStreamOffset);
            }
            if (match) return runs;
            if (!f->NextFileOffset) break;
        }
    }
    return 0;
}

int service_enabled(const wchar_t *name)
{
    static BYTE buf[8192];
    SC_HANDLE m = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT), s = m ? OpenServiceW(m, name, SERVICE_QUERY_CONFIG) : NULL;
    QUERY_SERVICE_CONFIGW *c = (QUERY_SERVICE_CONFIGW *)buf;
    DWORD n;
    int on = s && QueryServiceConfigW(s, c, sizeof buf, &n) && c->dwStartType != SERVICE_DISABLED;
    if (s) CloseServiceHandle(s);
    if (m) CloseServiceHandle(m);
    return on;
}
