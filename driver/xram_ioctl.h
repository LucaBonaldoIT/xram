/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Luca Bonaldo */
/* Shared by the driver and the control tool. */
#ifndef XRAM_IOCTL_H
#define XRAM_IOCTL_H

#define XRAM_VENDOR    "XRAM    "           /* 8 characters */
#define XRAM_PRODUCT   "Compressed RAM  "   /* 16 characters */
#define XRAM_SIGNATURE "XRAMCTL1"           /* SRB_IO_CONTROL.Signature */
#define XRAM_CTL_STATS 1                    /* returns xr_stats */

#endif
