/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "../core/xr_core.h"
typedef struct {
    xr_stats s;
    int alive, wanted;              /* connections */
    int closed;                     /* programs closed because memory was full */
} top_data;
/* Shows the state until q is pressed. Returns 0 if there is no console to show it on. */
int top_run(void (*get)(top_data *), const wchar_t *version);
