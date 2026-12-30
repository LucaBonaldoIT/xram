/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 Luca Bonaldo */
#ifndef XRAM_DICT_H
#define XRAM_DICT_H
#include <stddef.h>
/* Makes a zstd dictionary from a sample of what programs on this PC keep in
 * memory now. Only ever kept in RAM. Returns its size, 0 on failure.
 * gain, if not NULL: by how much (0.05 = 5%) it makes pages it was not made
 * from smaller than the old dictionary does, or than none if old is NULL. */
size_t dict_make(void *out, size_t cap, const void *old, size_t old_n, int level, double *gain);
#endif
