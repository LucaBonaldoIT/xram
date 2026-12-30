/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Luca Bonaldo */
#ifndef XRAM_SYMBOLS_H
#define XRAM_SYMBOLS_H
#include <windows.h>
#include "../driver/layouts.h"

/* The layout of the installed kernel: from the table, or learned earlier.
 * Returns 0 if it is not known. */
int layout_known(xram_layout *l);
/* Learn it from Microsoft's public symbols and remember it. pdb: a file that is
 * already there, or NULL to download it, which tells Microsoft's symbol server
 * the build of Windows. Returns NULL, or what went wrong. */
const wchar_t *layout_learn(const wchar_t *pdb, xram_layout *l);
#endif
