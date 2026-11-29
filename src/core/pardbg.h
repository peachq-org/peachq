#ifndef RAY_PARDBG_H
#define RAY_PARDBG_H

/* TEMPORARY test scaffolding for the morsel programme: tools/q-release-beta.sh refuses to cut a release while this
 * file exists.  `grep -rn pardbg` over the repo lists every file and line to delete with it. */

#include "ops/ops.h"
#include <stdatomic.h>

#define RAY_PARDBG_TASK_MORSELS_MAX (1 << 20)

extern int64_t           ray_pardbg_par_min;       /* 0 = PEACHQ_PAR_MIN unset: each site keeps its own constant */
extern int64_t           ray_pardbg_task_morsels;
extern int64_t           ray_pardbg_task_rows;     /* core/runner.h's slice alone; 0 = PEACHQ_PAR_TASK_ROWS unset */
extern _Atomic(uint64_t) ray_pardbg_dispatches;
extern _Atomic(uint64_t) ray_pardbg_tasks;
extern _Atomic(uint64_t) ray_pardbg_parked;        /* dispatch calls made while workers exist and none is admitted */
extern int64_t           ray_pardbg_no_replace;    /* PEACHQ_NO_REPLACE=1: the adverb site replaces nothing */
extern _Atomic(uint64_t) ray_pardbg_replaced;      /* adverb applications answered by one direct call */

void ray_pardbg_init(void);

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

ray_t* ray_pardbg_par_fn(ray_t* x);

#endif /* RAY_PARDBG_H */
