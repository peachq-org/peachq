// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
#include <rayforce.h>
#include "core/runner.h"
#include "core/pardbg.h"
#include "core/pool.h"

ray_run_plan_t ray_run_plan(int64_t rows, int64_t par_min) {
    ray_run_plan_t p = {.rows = rows, .grain = rows, .tasks = 1};
    int64_t grain = ray_pardbg_task_rows ? ray_pardbg_task_rows : ray_pardbg_task_grain();
    if (rows < par_min || rows <= grain || ray_pool_in_dispatch()) return p;
    ray_pool_t* pool = ray_pool_get();
    if (!pool || ray_pool_admitted_total(pool) < 2) return p;
    /* The pool would clamp a longer window and drop its tail: widen instead, on morsel boundaries unless the slice
     * size was asked off them. */
    if ((rows - 1) / grain >= RAY_POOL_MAX_TASKS) {
        int64_t unit = grain % RAY_MORSEL_ELEMS ? 1 : RAY_MORSEL_ELEMS;
        grain = ((rows - 1) / RAY_POOL_MAX_TASKS / unit + 1) * unit;
    }
    p.grain = grain;
    p.tasks = (uint32_t)((rows - 1) / grain + 1);
    return p;
}

typedef struct {
    const ray_run_plan_t* plan;
    ray_run_fn fn;
    void* ctx;
    _Atomic(uint32_t) ran;
} run_t;

static void run_task(void* arg, uint32_t worker, int64_t task, int64_t next) {
    (void)worker;
    (void)next;
    run_t* r = arg;
    const ray_run_plan_t* p = r->plan;
    int64_t start = task * p->grain;
    r->fn(r->ctx, (uint32_t)task, start, p->rows - start < p->grain ? p->rows : start + p->grain);
    atomic_fetch_add_explicit(&r->ran, 1, memory_order_relaxed);
}

void ray_run(const ray_run_plan_t* plan, ray_run_fn fn, void* ctx) {
    if (plan->tasks < 2) {
        fn(ctx, 0, 0, plan->rows);
        return;
    }
    run_t r = {.plan = plan, .fn = fn, .ctx = ctx};
    ray_pool_t* pool = ray_pool_in_dispatch() ? NULL : ray_pool_get();
    if (pool && !atomic_load_explicit(&pool->cancelled, memory_order_relaxed)) {
        ray_pool_dispatch_n(pool, run_task, &r, plan->tasks);
        if (atomic_load_explicit(&r.ran, memory_order_relaxed) == plan->tasks) return;
    }
    /* The pool ran fewer tasks than the plan holds (it skips tasks once cancelled and clamps a window its ring
     * cannot hold), or was not asked.  Which ones ran is not known, so the caller runs them all. */
    for (uint32_t i = 0; i < plan->tasks; i++) run_task(&r, 0, i, 0);
}

typedef struct {
    ray_run_rows_fn fn;
    void* ctx;
    uint8_t* any;
} any_t;

static void any_task(void* ctx, uint32_t task, int64_t start, int64_t end) {
    const any_t* a = ctx;
    a->any[task] = a->fn(a->ctx, start, end) != 0;
}

int ray_run_any(int64_t rows, int64_t par_min, ray_run_rows_fn fn, void* ctx) {
    ray_run_plan_t plan = ray_run_plan(rows, par_min);
    ray_t* flags = plan.tasks > 1 ? ray_vec_new(RAY_BOOL, plan.tasks) : NULL;
    if (!flags || RAY_IS_ERR(flags)) {
        if (flags) ray_error_free(flags);
        return fn(ctx, 0, rows) != 0;
    }
    any_t a = {fn, ctx, ray_data(flags)};
    ray_run(&plan, any_task, &a);
    int any = 0;
    for (uint32_t i = 0; i < plan.tasks; i++) any |= a.any[i];
    ray_release(flags);
    return any;
}
