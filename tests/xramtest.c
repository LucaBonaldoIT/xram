/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Luca Bonaldo */
/* Driver tests. For test machines only.
 *   xramtest disk <PhysicalDrive number> <seconds>   destroys the xram disk's contents
 *   xramtest mem <MB> <seconds> [percent random]     fills and re-checks memory
 *   xramtest apps <count> <MB each> <seconds>        switches between programs
 * "apps" works with any swap, so that xram can be compared with Windows' own. */
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <winioctl.h>
#include <tlhelp32.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define THREADS 8
#define PAGE 4096u
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s (error %lu)\n", __LINE__, #x, GetLastError()); fflush(stdout); _exit(1); } } while (0)

static volatile LONG g_stop, g_random = 12;
static volatile LONG64 g_ops, g_bytes;
static int g_disk;
static uint64_t g_pages;
static uint64_t *g_mem;

static uint64_t rnd(uint64_t *s) { uint64_t x = *s; x ^= x << 13; x ^= x >> 7; x ^= x << 17; return *s = x; }

/* Pages taken from real programs (see "sample"), if there are any. */
static const uint64_t *g_sample;
static uint64_t g_sample_n;

/* The seed is in the first 8 bytes, so a page can be checked on its own. */
static void gen(uint64_t *q, uint64_t seed)
{
    if (g_sample) {
        memcpy(q, g_sample + (seed * 0x9E3779B97F4A7C15ull >> 20) % g_sample_n * 512, PAGE);
        q[0] = seed;
        q[256] ^= seed << 24;       /* no two pages are the same */
        return;
    }
    {
    uint64_t s = seed * 0x9E3779B97F4A7C15ull | 1, i;
    int random;
    rnd(&s); rnd(&s);
    random = (int)(rnd(&s) % 100) < g_random;
    q[0] = seed;
    for (i = 1; i < PAGE / 8; i++) {
        uint64_t r = rnd(&s);
        q[i] = random ? r : (r & 15) < 4 ? r >> 40 : (r & 16) ? 0 : 0x00007FF600000000ull + (r >> 52 << 4);
    }
    }
}

/* Saves pages of all running programs, evenly, for "apps" to use. The file
 * holds pieces of their memory: only for a test machine. */
static int sample(const char *file, unsigned per_program)
{
    static BYTE b[PAGE];
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0), t;
    PROCESSENTRY32 e = { sizeof e };
    TOKEN_PRIVILEGES p = { 1 };
    FILE *f = fopen(file, "wb");
    unsigned long total = 0;
    CHECK(f);
    OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &t);
    p.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    LookupPrivilegeValueA(NULL, "SeDebugPrivilege", &p.Privileges[0].Luid);
    AdjustTokenPrivileges(t, FALSE, &p, 0, NULL, NULL);
    if (Process32First(s, &e)) do {
        HANDLE h = OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_INFORMATION, FALSE, e.th32ProcessID);
        MEMORY_BASIC_INFORMATION m;
        BYTE *a;
        size_t pages = 0, step, at = 0, i;
        int pass;
        if (!h) continue;
        for (pass = 0, step = 0; pass < 2; pass++) {
            for (a = NULL; VirtualQueryEx(h, a, &m, sizeof m) == sizeof m; a = (BYTE *)m.BaseAddress + m.RegionSize) {
                SIZE_T r;
                if (m.State != MEM_COMMIT || m.Type != MEM_PRIVATE || (m.Protect & (PAGE_NOACCESS | PAGE_GUARD))) continue;
                if (!pass) { pages += m.RegionSize / PAGE; continue; }
                for (i = 0; i < m.RegionSize / PAGE; i++)
                    if (at++ % step == 0 && ReadProcessMemory(h, (BYTE *)m.BaseAddress + i * PAGE, b, PAGE, &r)) { fwrite(b, PAGE, 1, f); total++; }
            }
            step = pages / per_program + 1;
        }
        CloseHandle(h);
    } while (Process32Next(s, &e));
    fclose(f);
    printf("sample: %lu pages\n", total);
    return total < 1000;
}

static void use_sample(void)
{
    char n[MAX_PATH];
    HANDLE f;
    LARGE_INTEGER z;
    if (!GetEnvironmentVariableA("XRAM_SAMPLE", n, MAX_PATH)) return;
    f = CreateFileA(n, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    CHECK(f != INVALID_HANDLE_VALUE && GetFileSizeEx(f, &z));
    g_sample_n = z.QuadPart / PAGE;
    f = CreateFileMappingA(f, NULL, PAGE_READONLY, 0, 0, NULL);
    CHECK(f);
    g_sample = MapViewOfFile(f, FILE_MAP_READ, 0, 0, 0);
    CHECK(g_sample && g_sample_n);
}

static DWORD WINAPI disk_thread(void *arg)
{
    uint64_t id = (uintptr_t)arg, s = id * 7919 + 13, slots = g_pages / THREADS / 16, k, i;
    uint64_t *ver = calloc(slots, 8);
    uint8_t *a = VirtualAlloc(NULL, 256 << 10, MEM_COMMIT, PAGE_READWRITE), *b = a + (64 << 10);
    char p[64];
    HANDLE h;
    sprintf(p, "\\\\.\\PhysicalDrive%d", g_disk);
    h = CreateFileA(p, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_FLAG_NO_BUFFERING, NULL);
    CHECK(ver && a && h != INVALID_HANDLE_VALUE);
    while (!g_stop) {
        /* each thread owns every 8th run of 16 pages, and moves 1 to 16 pages */
        uint64_t n = 1 + rnd(&s) % 16, page;
        LARGE_INTEGER off;
        DWORD got;
        k = rnd(&s) % slots;
        page = (k * THREADS + id) * 16;
        off.QuadPart = page * PAGE;
        CHECK(SetFilePointerEx(h, off, NULL, FILE_BEGIN));
        if (rnd(&s) % 2) {
            uint64_t v = (rnd(&s) & 0xFFFFFFFFFFFFull) << 5 | 32;
            for (i = 0; i < 16; i++) gen((uint64_t *)(a + i * PAGE), v + i);
            n = 16; /* one version per run */
            CHECK(WriteFile(h, a, (DWORD)(n * PAGE), &got, NULL) && got == n * PAGE);
            ver[k] = v;
        } else {
            CHECK(ReadFile(h, b, (DWORD)(n * PAGE), &got, NULL) && got == n * PAGE);
            for (i = 0; i < n; i++) {
                if (ver[k]) gen((uint64_t *)a, ver[k] + i); else memset(a, 0, PAGE);
                CHECK(!memcmp(a, b + i * PAGE, PAGE));
            }
        }
        InterlockedIncrement64(&g_ops);
        InterlockedAdd64(&g_bytes, n * PAGE);
    }
    CloseHandle(h);
    return 0;
}

static int disk_test(int disk, int seconds)
{
    HANDLE t[THREADS], h;
    char p[64];
    __declspec(align(8)) char b[1024] = { 0 };
    STORAGE_PROPERTY_QUERY q = { StorageDeviceProperty, PropertyStandardQuery };
    STORAGE_DEVICE_DESCRIPTOR *d = (STORAGE_DEVICE_DESCRIPTOR *)b;
    GET_LENGTH_INFORMATION len;
    DWORD n;
    int i;
    sprintf(p, "\\\\.\\PhysicalDrive%d", disk);
    h = CreateFileA(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    CHECK(h != INVALID_HANDLE_VALUE);
    CHECK(DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof q, b, sizeof b - 1, &n, NULL));
    CHECK(d->VendorIdOffset && !strncmp(b + d->VendorIdOffset, "XRAM", 4)); /* never touch another disk */
    CHECK(DeviceIoControl(h, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0, &len, sizeof len, &n, NULL));
    CloseHandle(h);
    g_disk = disk;
    g_pages = len.Length.QuadPart / PAGE;
    if (g_pages > 1 << 19) g_pages = 1 << 19;   /* 2 GB is plenty, and fits in RAM */
    for (i = 0; i < THREADS; i++) t[i] = CreateThread(0, 0, disk_thread, (void *)(uintptr_t)i, 0, 0);
    Sleep(seconds * 1000);
    g_stop = 1;
    WaitForMultipleObjects(THREADS, t, TRUE, INFINITE);
    printf("disk: %lld operations, %lld MB, %lld MB/s, no wrong data\n", g_ops, g_bytes >> 20, (g_bytes >> 20) / seconds);
    return 0;
}

/* Fill, then keep re-checking and rewriting pages in random order. */
static DWORD WINAPI mem_thread(void *arg)
{
    uint64_t id = (uintptr_t)arg, s = id * 104729 + 7, i, n = g_pages / THREADS;
    uint64_t tmp[PAGE / 8];
    for (i = 0; i < n && !g_stop; i++) {
        gen(g_mem + (i * THREADS + id) * 512, (rnd(&s) << 1) | 1);
        InterlockedIncrement64(&g_bytes);
    }
    while (!g_stop) {
        uint64_t *p = g_mem + (rnd(&s) % n * THREADS + id) * 512;
        CHECK(p[0] & 1);
        gen(tmp, p[0]);
        CHECK(!memcmp(tmp, p, PAGE));
        if (rnd(&s) % 4 == 0) gen(p, (rnd(&s) << 1) | 1);
        InterlockedIncrement64(&g_ops);
    }
    return 0;
}

static int mem_test(uint64_t mb, int seconds)
{
    HANDLE t[THREADS];
    int i;
    uint64_t start = GetTickCount64(), filled = 0;
    g_pages = mb << 8;
    g_mem = VirtualAlloc(NULL, mb << 20, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!g_mem) { printf("mem: Windows refused to commit %llu MB (error %lu)\n", mb, GetLastError()); return 1; }
    printf("mem: committed %llu MB\n", mb); fflush(stdout);
    for (i = 0; i < THREADS; i++) t[i] = CreateThread(0, 0, mem_thread, (void *)(uintptr_t)i, 0, 0);
    for (i = 0; i < seconds; i++) {
        MEMORYSTATUSEX m = { sizeof m };
        Sleep(1000);
        if (!filled && (uint64_t)g_bytes >= g_pages / THREADS * THREADS) { filled = GetTickCount64() - start; }
        if (i % 10 == 9) {
            GlobalMemoryStatusEx(&m);
            printf("  %3d s: filled %lld MB, checks %lld, free RAM %llu MB\n", i + 1, g_bytes >> 8, g_ops, m.ullAvailPhys >> 20);
            fflush(stdout);
        }
    }
    g_stop = 1;
    WaitForMultipleObjects(THREADS, t, TRUE, INFINITE);
    printf("mem: %s, filled in %.1f s, %lld page checks, no wrong data\n", filled ? "completed" : "NOT FULLY FILLED", filled / 1000.0, g_ops);
    return filled ? 0 : 1;
}

/* One program of the "apps" test: when told to, it goes through all its memory
 * in runs of 16 pages, in random order, checks it, and changes a tenth. */
static int app_child(int id, uint64_t mb)
{
    char n[64];
    HANDLE go, done;
    uint64_t pages = mb << 8, runs = pages / 16, s = id * 7331 + 99, i, k, tmp[PAGE / 8];
    uint32_t *order = malloc(runs * 4);
    sprintf(n, "xrgo%d", id); go = OpenEventA(EVENT_ALL_ACCESS, FALSE, n);
    sprintf(n, "xrdone%d", id); done = OpenEventA(EVENT_ALL_ACCESS, FALSE, n);
    g_mem = VirtualAlloc(NULL, mb << 20, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!g_mem || !order || !go || !done) return 3;
    for (i = 0; i < runs; i++) order[i] = (uint32_t)i;
    for (i = 0; i < pages; i++) gen(g_mem + i * 512, rnd(&s) | 1);
    for (;;) {
        SetEvent(done);
        WaitForSingleObject(go, INFINITE);
        for (i = runs - 1; i; i--) { uint32_t j = (uint32_t)(rnd(&s) % (i + 1)), t = order[i]; order[i] = order[j]; order[j] = t; }
        for (i = 0; i < runs; i++)
            for (k = 0; k < 16; k++) {
                uint64_t *p = g_mem + ((uint64_t)order[i] * 16 + k) * 512;
                if (rnd(&s) % 8 == 0) { gen(tmp, p[0]); if (memcmp(tmp, p, PAGE)) return 4; }
                else if (!(p[0] & 1)) return 4;
                if (rnd(&s) % 10 == 0) gen(p, rnd(&s) | 1);
            }
    }
}

static int cmp_double(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }
static uint64_t cpu_busy(uint64_t *total)
{
    FILETIME i, k, u;
    uint64_t a, b, c;
    GetSystemTimes(&i, &k, &u);
    memcpy(&a, &i, 8); memcpy(&b, &k, 8); memcpy(&c, &u, 8);
    *total = b + c;
    return b + c - a;
}

static int apps_test(int count, int mb, int seconds)
{
    static PROCESS_INFORMATION pi[64];
    static HANDLE go[64], done[64];
    static double ms[100000];
    char self[MAX_PATH], cmd[MAX_PATH + 64], n[64];
    HANDLE job = CreateJobObjectA(NULL, NULL);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION jl = { 0 };
    LARGE_INTEGER f, a, b;
    uint64_t end, c0, c1, t0, t1, fill;
    int i, k = 0, prev = -1;
    double sum = 0;
    CHECK(count > 1 && count <= 64);
    jl.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jl, sizeof jl);
    GetModuleFileNameA(NULL, self, MAX_PATH);
    QueryPerformanceFrequency(&f);
    fill = GetTickCount64();
    for (i = 0; i < count; i++) {
        STARTUPINFOA si = { sizeof si };
        HANDLE w[2];
        sprintf(n, "xrgo%d", i); go[i] = CreateEventA(NULL, FALSE, FALSE, n);
        sprintf(n, "xrdone%d", i); done[i] = CreateEventA(NULL, FALSE, FALSE, n);
        sprintf(cmd, "\"%s\" app %d %d", self, i, mb);
        CHECK(CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED, NULL, NULL, &si, &pi[i]));
        AssignProcessToJobObject(job, pi[i].hProcess);
        ResumeThread(pi[i].hThread);
        w[0] = done[i]; w[1] = pi[i].hProcess;
        if (WaitForMultipleObjects(2, w, FALSE, INFINITE) != WAIT_OBJECT_0) { printf("apps: program %d did not start: not enough memory\n", i + 1); return 1; }
    }
    fill = GetTickCount64() - fill;
    end = GetTickCount64() + seconds * 1000ull;
    srand(1);
    c0 = cpu_busy(&t0);
    while (GetTickCount64() < end && k < 100000) {
        HANDLE w[2];
        do i = rand() % count; while (i == prev);
        prev = i;
        QueryPerformanceCounter(&a);
        SetEvent(go[i]);
        w[0] = done[i]; w[1] = pi[i].hProcess;
        if (WaitForMultipleObjects(2, w, FALSE, INFINITE) != WAIT_OBJECT_0) {
            DWORD code = 0;
            GetExitCodeProcess(pi[i].hProcess, &code);
            printf("FAIL apps: program %d ended with code %lu%s\n", i + 1, code, code == 4 ? " (wrong data)" : "");
            return 1;
        }
        QueryPerformanceCounter(&b);
        ms[k] = (b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart;
        sum += ms[k++];
    }
    c1 = cpu_busy(&t1);
    qsort(ms, k, sizeof *ms, cmp_double);
    printf("apps: %d x %d MB, opened in %.1f s, %d switches: mean %.0f ms, median %.0f, 95%% %.0f, worst %.0f, CPU %.0f%%, no wrong data\n",
           count, mb, fill / 1000.0, k, sum / k, ms[k / 2], ms[k * 95 / 100], ms[k - 1], 100.0 * (c1 - c0) / (t1 - t0));
    return 0;
}

int main(int argc, char **argv)
{
    use_sample();
    if (argc == 4 && !strcmp(argv[1], "sample")) return sample(argv[2], atoi(argv[3]));
    if (argc == 4 && !strcmp(argv[1], "app")) return app_child(atoi(argv[2]), strtoull(argv[3], NULL, 10));
    if (argc == 5 && !strcmp(argv[1], "apps")) return apps_test(atoi(argv[2]), atoi(argv[3]), atoi(argv[4]));
    if (argc == 4 && !strcmp(argv[1], "disk")) return disk_test(atoi(argv[2]), atoi(argv[3]));
    if (argc >= 4 && !strcmp(argv[1], "mem")) {
        if (argc > 4) g_random = atoi(argv[4]);
        return mem_test(strtoull(argv[2], NULL, 10), atoi(argv[3]));
    }
    printf("usage: xramtest disk <drive> <seconds> | xramtest mem <MB> <seconds> [percent random]\n"
           "       xramtest apps <programs> <MB each> <seconds> | xramtest sample <file> <pages per program>\n"
           "With XRAM_SAMPLE=<file>, programs hold pages from that sample instead of made-up ones.\n");
    return 2;
}
