/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Luca Bonaldo */
/* Reads Windows' map of free pagefile pages without a driver, from the live
 * kernel dump that Windows itself can write (as Task Manager does). */
#ifndef XRAM_KDUMP_H
#define XRAM_KDUMP_H
#include <windows.h>
#include <stdint.h>
#include "../driver/layouts.h"

typedef xram_layout kd_layout;

typedef struct {
    uint32_t size, free_count, map_free, usable;    /* pages */
    uint32_t *map;                      /* allocated or reserved: one bit per page; free with VirtualFree */
    double dump_ms, read_ms;
    uint64_t dump_bytes;
    const char *error;                  /* NULL if the map can be trusted */
    int short_of_memory;                /* Windows gave up for that reason */
} kd_result;

/* tail: the end of the pagefile's name, with its volume: others have the same name.
 * forced: go on even if Windows finds that memory is getting short. */
int kd_read_maps(const wchar_t *file, const wchar_t *tail, int forced, kd_result *r);
#endif
