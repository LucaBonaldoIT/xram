/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Luca Bonaldo */
/* Where Windows keeps its map of free pagefile pages, for each known build of
 * the kernel. From Microsoft's public symbols; used by driver/reclaim.c and
 * compat/kdump.c, which explain the checks made before anything is trusted. */
#ifndef XRAM_LAYOUTS_H
#define XRAM_LAYOUTS_H

typedef struct {
    unsigned int time, image_size;      /* from the PE header of the kernel */
    unsigned int partition;             /* MiSystemPartition */
    unsigned int count, files;          /* Vp.NumberOfPagingFiles, Vp.PagingFile */
    unsigned int size, free, name, bitmaps, flags, lock;    /* in _MMPAGING_FILE */
    unsigned int special;               /* flags of files that are not plain pagefiles */
    unsigned int allocated, reserved;   /* _RTL_BITMAP in _MI_PAGING_FILE_SPACE_BITMAPS */
} xram_layout;

#define XRAM_LAYOUTS \
    /* 10.0.26100.9457 */ \
    { 0xFDA9ED74, 0x01450000, 0xE38D40, 0x4858, 0x4860, 0x00, 0x0C, 0x40, 0x50, 0xAC, 0xC8, 0x0850, 0x08, 0x18 },

#endif
