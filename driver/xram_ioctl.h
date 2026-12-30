/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Luca Bonaldo */
/* Shared by the driver and the control tool. */
#ifndef XRAM_IOCTL_H
#define XRAM_IOCTL_H

#include "layouts.h"

#define XRAM_VENDOR    "XRAM    "           /* 8 characters */
#define XRAM_PRODUCT   "Compressed RAM  "   /* 16 characters */
#define XRAM_SIGNATURE "XRAMCTL1"           /* SRB_IO_CONTROL.Signature */
#define XRAM_CTL_STATS 1                    /* returns xr_stats */

/* Releasing free pagefile pages. Windows never says which ones are free, so
 * the driver looks them up in Windows' own map (see reclaim.c). Sent with
 * IOCTL_MINIPORT_PROCESS_SERVICE_IRP: first BEGIN, then find out where the
 * pagefile is on the disk, then RECLAIM. */
#define XRAM_RECLAIM_MAGIC   0x4D415258u    /* XRAM */
#define XRAM_RECLAIM_BEGIN   1
#define XRAM_RECLAIM_CHECK   2              /* compare the maps, release nothing */
#define XRAM_RECLAIM_RELEASE 3
#define XRAM_MAX_RUNS 256
#define XRAM_MAX_NAME 128

enum {
    XRAM_RECLAIM_OK = 0,
    XRAM_RECLAIM_KERNEL,    /* this build of Windows is not in the table */
    XRAM_RECLAIM_NOT_FOUND, /* no pagefile with this name */
    XRAM_RECLAIM_LAYOUT,    /* the structures do not look as expected */
    XRAM_RECLAIM_COUNT      /* the map disagrees with Windows' own count */
};

typedef struct { unsigned __int64 file_page, disk_page, count; } xram_run;

typedef struct {
    unsigned int magic, op;
    unsigned int scan;          /* out of BEGIN, into the others */
    unsigned int result;        /* XRAM_RECLAIM_* */
    unsigned int kernel_time, kernel_size;              /* out: identifies the build */
    unsigned int size, free_count, map_free, map_usable; /* out, in pages */
    unsigned __int64 released;  /* out */
    unsigned __int64 reads[4];  /* out: reads of released pages: gap, free, in use, unknown */
    struct { unsigned int page, count, first, last; } odd[4]; /* out: samples of "in use" */
    xram_layout layout;         /* in: used if the driver does not know this build itself; all zero if unknown */
    unsigned int runs, name_bytes;
    wchar_t name[XRAM_MAX_NAME]; /* as given to NtCreatePagingFile */
    xram_run run[XRAM_MAX_RUNS];
} xram_reclaim;

/* A zstd dictionary for all pages stored from now on (see tools/dict.c). Sent
 * the same way, once. */
#define XRAM_DICT_MAGIC 0x54434944u         /* DICT */
#define XRAM_DICT_MAX 16384u
typedef struct {
    unsigned int magic, bytes;
    unsigned int result;                    /* out: XR_* */
    unsigned int reserved;
    unsigned char data[XRAM_DICT_MAX];
} xram_dict;

/* Notification event, set by the driver while writes find no memory. */
#define XRAM_FULL_EVENT L"\\KernelObjects\\XramMemoryFull"

#endif
