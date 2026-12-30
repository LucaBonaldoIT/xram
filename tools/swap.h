/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Luca Bonaldo */
/* Shared by xramctl (with the driver) and xramd (without it). */
#ifndef XRAM_SWAP_H
#define XRAM_SWAP_H
#ifndef UNICODE
#define UNICODE
#define _UNICODE
#endif
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "../core/xr_core.h"    /* includes windows.h */
#include "../driver/xram_ioctl.h"
#include <winternl.h>
#include <stdio.h>

#define XRAM_VERSION "0.1.0-alpha.2"

extern FILE *g_log;             /* set when running as a service */
void say(const wchar_t *fmt, ...);
int fail(const wchar_t *what);
void stamp(void);
int enable_privilege(const wchar_t *name);

/* Is there such a service, and is it not disabled? */
int service_enabled(const wchar_t *name);

HANDLE open_disk(int n, DWORD access);
int find_disk(void);
int find_volume(int disk, wchar_t *out, DWORD cch);
/* Partition and format the xram disk if needed, and put a pagefile on it. */
int swap_on(void);

/* Where the pagefile is on the disk. buf: LAYOUT_BUF bytes. Returns the number
 * of runs, 0 on failure. */
#define LAYOUT_BUF (1u << 20)
unsigned pagefile_runs(HANDLE volume, ULONGLONG first_page, BYTE *buf, xram_run *run, unsigned max);

/* Out-of-memory guard. full: event to act on. ws: working set to reserve. */
extern wchar_t g_protect[512];  /* programs never to close, as "word.exe;excel.exe" */
extern int g_message;           /* tell the user when one was closed */
int guard_init(HANDLE stop, HANDLE full, SIZE_T ws);
void guard_run(void);
extern void (*g_explain)(void);

#endif
