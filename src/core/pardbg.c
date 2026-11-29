#include "core/pardbg.h"
#include "core/numparse.h"
#include <rayforce.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int64_t           ray_pardbg_par_min;
int64_t           ray_pardbg_task_morsels = RAY_DISPATCH_MORSELS;
int64_t           ray_pardbg_task_rows;
_Atomic(uint64_t) ray_pardbg_dispatches;
_Atomic(uint64_t) ray_pardbg_tasks;
_Atomic(uint64_t) ray_pardbg_parked;
int64_t           ray_pardbg_no_replace;
_Atomic(uint64_t) ray_pardbg_replaced;

static int64_t pardbg_env(const char* name, int64_t max, int64_t unset) {
    const char* s = getenv(name);
    if (!s) return unset;
    size_t  n = strlen(s);
    int64_t v;
    if (n && ray_parse_i64(s, n, &v) == n && v >= 1 && v <= max) return v;
    fprintf(stderr, "q: ignoring %s='%s' (want an integer in 1..%lld)\n", name, s, (long long)max);
    return unset;
}

void ray_pardbg_init(void) {
    ray_pardbg_par_min = pardbg_env("PEACHQ_PAR_MIN", INT64_MAX / 2, 0);
    ray_pardbg_task_morsels = pardbg_env("PEACHQ_PAR_TASK_MORSELS", RAY_PARDBG_TASK_MORSELS_MAX, RAY_DISPATCH_MORSELS);
    ray_pardbg_task_rows = pardbg_env("PEACHQ_PAR_TASK_ROWS", INT64_MAX / 2, 0);
    ray_pardbg_no_replace = pardbg_env("PEACHQ_NO_REPLACE", 1, 0);
}

ray_t* ray_pardbg_par_fn(ray_t* x) {
    (void)x;
    static const char* const names[] = { "dispatches", "tasks", "parMin", "taskMorsels", "parked", "taskRows",
                                         "replaced" };
    int64_t vals[] = { (int64_t)atomic_load_explicit(&ray_pardbg_dispatches, memory_order_relaxed),
                       (int64_t)atomic_load_explicit(&ray_pardbg_tasks, memory_order_relaxed),
                       ray_pardbg_min(RAY_PARALLEL_THRESHOLD), ray_pardbg_task_morsels,
                       (int64_t)atomic_load_explicit(&ray_pardbg_parked, memory_order_relaxed), ray_pardbg_task_rows,
                       (int64_t)atomic_load_explicit(&ray_pardbg_replaced, memory_order_relaxed) };
    enum { N = sizeof names / sizeof *names };
    _Static_assert(N == sizeof vals / sizeof *vals, "one value per name");
    ray_t* keys = ray_sym_vec_new(RAY_SYM_W64, N);
    for (int i = 0; i < N && keys && !RAY_IS_ERR(keys); i++) {
        int64_t id = ray_sym_intern_runtime(names[i], strlen(names[i]));
        keys = ray_vec_append(keys, &id);
    }
    return ray_dict_new(keys, ray_vec_from_raw(RAY_I64, vals, N));
}
