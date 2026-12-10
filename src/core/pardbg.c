// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
#include "core/pardbg.h"
#include "core/numparse.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int64_t           ray_pardbg_par_min;
int64_t           ray_pardbg_task_morsels = RAY_DISPATCH_MORSELS;
int64_t           ray_pardbg_task_rows;
_Atomic(uint64_t) ray_pardbg_dispatches;
_Atomic(uint64_t) ray_pardbg_tasks;
_Atomic(uint64_t) ray_pardbg_parked;

int64_t ray_pardbg_env(const char* name, int64_t max, int64_t unset) {
    const char* s = getenv(name);
    if (!s || !*s) return unset;   /* q's setenv cannot unset on POSIX: "" is how a q test restores an unset knob */
    size_t  n = strlen(s);
    int64_t v;
    if (ray_parse_i64(s, n, &v) == n && v >= 1 && v <= max) return v;
    fprintf(stderr, "q: ignoring %s='%s' (want an integer in 1..%lld)\n", name, s, (long long)max);
    return unset;
}

void ray_pardbg_init(void) {
    ray_pardbg_par_min = ray_pardbg_env("PEACHQ_PAR_MIN", INT64_MAX / 2, 0);
    ray_pardbg_task_morsels = ray_pardbg_env("PEACHQ_PAR_TASK_MORSELS", RAY_PARDBG_TASK_MORSELS_MAX, RAY_DISPATCH_MORSELS);
    ray_pardbg_task_rows = ray_pardbg_env("PEACHQ_PAR_TASK_ROWS", INT64_MAX / 2, 0);
}
