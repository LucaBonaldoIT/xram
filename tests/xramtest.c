/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Luca Bonaldo */
/* Driver tests. For test machines only.
 *   xramtest disk <PhysicalDrive number> <seconds>   destroys the xram disk's contents
 *   xramtest mem <MB> <seconds> [percent random]     fills and re-checks memory */
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <winioctl.h>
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

/* The seed is in the first 8 bytes, so a page can be checked on its own. */
static void gen(uint64_t *q, uint64_t seed)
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

int main(int argc, char **argv)
{
    if (argc == 4 && !strcmp(argv[1], "disk")) return disk_test(atoi(argv[2]), atoi(argv[3]));
    if (argc >= 4 && !strcmp(argv[1], "mem")) {
        if (argc > 4) g_random = atoi(argv[4]);
        return mem_test(strtoull(argv[2], NULL, 10), atoi(argv[3]));
    }
    printf("usage: xramtest disk <drive> <seconds> | xramtest mem <MB> <seconds> [percent random]\n");
    return 2;
}
