/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Luca Bonaldo */
#ifndef XRAM_RECLAIM_H
#define XRAM_RECLAIM_H

#include "../core/xr_core.h"
#include "xram_ioctl.h"

/* map must have room for two bits per disk page, in whole 32-bit words. */
void reclaim(xr_store *z, uint64_t disk_pages, ULONG *map, xram_reclaim *r);

/* What Windows' map says about a disk page now: 1 in use, 0 free, -1 unknown. */
int reclaim_in_use(uint64_t disk_page);

#endif
