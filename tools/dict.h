/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Luca Bonaldo */
#ifndef XRAM_DICT_H
#define XRAM_DICT_H
#include <stddef.h>
/* Makes a zstd dictionary from a sample of what programs on this PC keep in
 * memory now. Only ever kept in RAM. Returns its size, 0 on failure. */
size_t dict_make(void *out, size_t cap);
#endif
