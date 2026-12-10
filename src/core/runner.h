// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* runner.h — THE row-range task runner: rows cut into tasks of the runner's own slice size and run over the pool.
 *
 * What a task body keeps to: it is handed its task id and rows [start, end); it writes those rows and slot `task` of
 * whatever the caller sized by plan.tasks, never anything indexed by worker.  It writes them whole, never adds to
 * them: a task may be run twice.  It never raises: a body that can fail writes the error to its slot and the caller
 * raises after ray_run returns.  Interrupts are the caller's to poll between calls, never a task's. */
#ifndef RAY_RUNNER_H
#define RAY_RUNNER_H

#include <stdint.h>

#define RAY_MORSEL_ELEMS        1024
#define RAY_PARALLEL_THRESHOLD  (64 * RAY_MORSEL_ELEMS)   /* the rows below which a kernel runs as one task */

typedef void (*ray_run_fn)(void* ctx, uint32_t task, int64_t start, int64_t end);

typedef struct {
    int64_t  rows;
    int64_t  grain;                        /* task i is rows [i*grain, min(rows, (i+1)*grain)) */
    uint32_t tasks;                        /* never 0; 1 = the caller runs it alone, the pool untouched */
} ray_run_plan_t;

/* How `rows` rows run if started now.  One task below par_min, with no second thread admitted, or from inside a
 * dispatch; else the runner's slice size, widened until the task count fits one dispatch. */
ray_run_plan_t ray_run_plan(int64_t rows, int64_t par_min);

/* Returns once every task of the plan has run.  From inside a dispatch the caller runs them all itself. */
void ray_run(const ray_run_plan_t* plan, ray_run_fn fn, void* ctx);

/* a task body that answers a predicate of its rows [start, end), under the same rules as a ray_run_fn */
typedef int (*ray_run_rows_fn)(void* ctx, int64_t start, int64_t end);

/* fn over every row of `rows` as ray_run_plan(rows, par_min) cuts them, or over all of them at once when there is no
 * room for the per-task answers; 1 when any call answered nonzero, else 0. */
int ray_run_any(int64_t rows, int64_t par_min, ray_run_rows_fn fn, void* ctx);

#endif /* RAY_RUNNER_H */
