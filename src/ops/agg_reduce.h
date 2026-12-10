// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* agg_reduce.h — THE whole-vector reduction: a scan of a row range into accumulators, the merge of two scans and the
 * atom an aggregate answers from them.  ray_reduce_vec is what sum, avg, min, max and prd of a vector call. */
#ifndef RAY_AGG_REDUCE_H
#define RAY_AGG_REDUCE_H

#include <rayforce.h>
#include <string.h>
#include "ops/ops.h"
#include "table/domain.h"

typedef struct {
    double sum_f, min_f, max_f, prod_f, sum_sq_f;
    int64_t sum_i, min_i, max_i, prod_i, sum_sq_i;
    double sum_d;                          /* the integer stream summed as double: avg of a sum that leaves int64 */
    int64_t cnt;
    int64_t null_count;
} reduce_acc_t;

/* SYM min/max order by string content (as asc/desc), never by intern id; both ids are cells of one column, resolved
 * through that column's domain. */
static inline bool sym_lex_lt(struct ray_sym_domain_s* dom, int64_t a, int64_t b) {
    if (a == b) return false;
    ray_t* sa = ray_sym_domain_str(dom, a);
    ray_t* sb = ray_sym_domain_str(dom, b);
    if (!sa || !sb) return a < b;
    const char* pa = ray_str_ptr(sa);
    const char* pb = ray_str_ptr(sb);
    size_t la = ray_str_len(sa);
    size_t lb = ray_str_len(sb);
    size_t m = la < lb ? la : lb;
    int c = memcmp(pa, pb, m);
    if (c != 0) return c < 0;
    return la < lb;
}
static inline bool sym_lex_gt(struct ray_sym_domain_s* dom, int64_t a, int64_t b) {
    return sym_lex_lt(dom, b, a);
}

/* STR and GUID items do not fit an 8-byte accumulator: their min/max/first/last is a winning ROW, materialised. */
static inline bool agg_is_wide_type(int8_t t) {
    return t == RAY_STR || t == RAY_GUID;
}
int64_t wide_winner_row(ray_t* input, uint16_t op, const int64_t* sel, int64_t scan_n, bool has_nulls);
ray_t* agg_wide_reduce(ray_t* input, uint16_t op, const int64_t* sel, int64_t scan_n, bool has_nulls);

void reduce_acc_init(reduce_acc_t* acc);
/* rows [start, end) of input, or rows idx[start..end) when idx is given, folded into acc */
void reduce_range(ray_t* input, int64_t start, int64_t end, reduce_acc_t* acc, bool has_nulls, const int64_t* idx);
void reduce_merge(reduce_acc_t* dst, const reduce_acc_t* src, int8_t in_type, struct ray_sym_domain_s* sym_dom);
/* THE variance finalizer: op (OP_VAR, OP_VAR_POP, OP_STDDEV, OP_STDDEV_POP) of cnt live items from their sum and sum
 * of squares, clamped at zero; false when cnt is too few for op to answer */
bool agg_var_final(uint16_t op, int64_t cnt, double sum, double sumsq, double* out);
/* what a reduction of `input` answers from the scan's accumulators; n = the rows scanned */
ray_t* reduction_result(ray_op_t* op, ray_t* input, const reduce_acc_t* acc, int64_t n);

/* op (OP_SUM, OP_PROD, OP_AVG, OP_MIN, OP_MAX) of the vector x as an owned atom.  Above the parallel threshold the
 * rows are cut by core/runner.h: each task folds its rows into its own partial and the partials merge in task order,
 * so a float answer is fixed by the plan, never by which worker ran what.  `sentinels`: a null sentinel in x is read
 * as a null even where x's null flag is clear. */
ray_t* ray_reduce_vec(uint16_t op, ray_t* x, bool sentinels);

/* op (OP_SUM, OP_PROD, OP_AVG, OP_MIN, OP_MAX) of rows [start, end) of a fixed-width vector x, sentinels off, as an
 * owned atom: the one serial fold and finish ray_reduce_vec runs on a vector of those rows.  NULL: a range long enough
 * that the runner would cut it into tasks. */
ray_t* ray_reduce_range(uint16_t op, ray_t* x, int64_t start, int64_t end);

/* ray_reduce_vec, sentinels off, once per RUN of x — run j is the lens[j] rows after run j-1 — as an owned LIST of n atoms.  NULL: a
 * run long enough that ray_reduce_vec would cut it into tasks, whose merge is not one scan. */
ray_t* ray_reduce_runs(uint16_t op, ray_t* x, const int64_t* lens, int64_t n);

/* How ray_reduce_vec is built, for a caller that cuts the rows itself (the C unit): one task's partial of rows
 * [start, end), and the atom the partials answer once merged in order. */
void ray_reduce_fold(uint16_t op, ray_t* x, int64_t start, int64_t end, reduce_acc_t* acc, bool sentinels);
ray_t* ray_reduce_finish(uint16_t op, ray_t* x, reduce_acc_t* parts, uint32_t n_parts);

#endif /* RAY_AGG_REDUCE_H */
