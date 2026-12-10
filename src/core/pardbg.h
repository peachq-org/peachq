// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
#ifndef RAY_PARDBG_H
#define RAY_PARDBG_H

/* Parallel-test scaffolding: the runtime knobs PEACHQ_PAR_MIN, PEACHQ_PAR_TASK_MORSELS and PEACHQ_PAR_TASK_ROWS,
 * and the dispatch counters the parallel tests read. */

#include "ops/ops.h"
#include <stdatomic.h>

#define RAY_PARDBG_TASK_MORSELS_MAX (1 << 20)

extern int64_t           ray_pardbg_par_min;       /* 0 = PEACHQ_PAR_MIN unset: each site keeps its own constant */
extern int64_t           ray_pardbg_task_morsels;
extern int64_t           ray_pardbg_task_rows;     /* core/runner.h's slice alone; 0 = PEACHQ_PAR_TASK_ROWS unset */
extern _Atomic(uint64_t) ray_pardbg_dispatches;
extern _Atomic(uint64_t) ray_pardbg_tasks;
extern _Atomic(uint64_t) ray_pardbg_parked;        /* dispatch calls made while workers exist and none is admitted */

void ray_pardbg_init(void);
int64_t ray_pardbg_env(const char* name, int64_t max, int64_t unset);   /* the integer in 1..max, else unset */

static inline int64_t ray_pardbg_min(int64_t production) {
    return ray_pardbg_par_min ? ray_pardbg_par_min : production;
}

static inline int64_t ray_pardbg_task_grain(void) { return ray_pardbg_task_morsels * RAY_MORSEL_ELEMS; }

static inline void ray_pardbg_count(uint32_t n_tasks, uint32_t n_admitted, uint32_t n_workers) {
    if (!n_admitted) {
        if (n_workers) atomic_fetch_add_explicit(&ray_pardbg_parked, 1, memory_order_relaxed);
        return;
    }
    atomic_fetch_add_explicit(&ray_pardbg_dispatches, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&ray_pardbg_tasks, n_tasks, memory_order_relaxed);
}

#endif /* RAY_PARDBG_H */
