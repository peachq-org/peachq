// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
#include "ops/agg_reduce.h"
#include "ops/internal.h"
#include "lang/internal.h"
#include "core/pardbg.h"
#include "core/runner.h"
#include "vec/str.h"

/* ±INFINITY, not ±DBL_MAX: a live infinity must win the compare, and cnt > 0 — never the init value — says whether
 * anything was seen. */
void reduce_acc_init(reduce_acc_t* acc) {
    acc->sum_f = 0; acc->min_f = INFINITY; acc->max_f = -INFINITY;
    acc->prod_f = 1.0; acc->sum_sq_f = 0;
    acc->sum_i = 0; acc->min_i = INT64_MAX; acc->max_i = INT64_MIN;
    acc->prod_i = 1; acc->sum_sq_i = 0;
    acc->sum_d = 0;
    acc->cnt = 0; acc->null_count = 0;
}

/* The winning row of op (OP_MIN/OP_MAX by content, OP_FIRST/OP_LAST by position, null included), or -1 when the scan
 * is empty or every scanned row is null.  A null guid is all-zero bytes and competes as the smallest (KDB-X 5.0). */
int64_t wide_winner_row(ray_t* input, uint16_t op, const int64_t* sel, int64_t scan_n, bool has_nulls) {
    if (op == OP_FIRST) return scan_n > 0 ? (sel ? sel[0] : 0) : -1;
    if (op == OP_LAST)  return scan_n > 0 ? (sel ? sel[scan_n - 1] : scan_n - 1) : -1;
    const bool want_min = (op == OP_MIN);
    int64_t best = -1;
    if (input->type == RAY_GUID) {
        const uint8_t* d = (const uint8_t*)ray_data(input);
        for (int64_t i = 0; i < scan_n; i++) {
            int64_t row = sel ? sel[i] : i;
            if (best < 0) { best = row; continue; }
            int c = memcmp(d + (size_t)row * 16, d + (size_t)best * 16, 16);
            if (want_min ? (c < 0) : (c > 0)) best = row;
        }
    } else {
        for (int64_t i = 0; i < scan_n; i++) {
            int64_t row = sel ? sel[i] : i;
            if (has_nulls && ray_vec_is_null(input, row)) continue;
            if (best < 0) { best = row; continue; }
            size_t la = 0, lb = 0;
            const char* sa = ray_str_vec_get(input, row,  &la);
            const char* sb = ray_str_vec_get(input, best, &lb);
            size_t m = la < lb ? la : lb;
            int c = (m && sa && sb) ? memcmp(sa, sb, m) : 0;
            if (!c) c = (la > lb) - (la < lb);
            if (want_min ? (c < 0) : (c > 0)) best = row;
        }
    }
    return best;
}

ray_t* agg_wide_reduce(ray_t* input, uint16_t op, const int64_t* sel, int64_t scan_n, bool has_nulls) {
    int64_t best = wide_winner_row(input, op, sel, scan_n, has_nulls);
    if (best < 0 && input->type == RAY_GUID && op == OP_MIN) {
        uint8_t ff[16];
        memset(ff, 0xff, sizeof ff);
        return ray_guid(ff);
    }
    if (best < 0) return ray_typed_null(-input->type);
    int alloc;
    return collection_elem(input, best, &alloc);
}

/* Reads native T, accumulates as int64.  HAS_NULLS and HAS_IDX are literal 0/1 so each specialisation drops the
 * selects it does not need.  A null is SELECTED out, never branched round: it contributes each accumulator's identity.
 * The accumulators are locals for the loop (through the pointer the null-aware loop ran at 2.4x the plain one), and
 * the sums wrap as unsigned. */
#define REDUCE_LOOP_I(T, NULL_SENT, base, start, end, acc, HAS_NULLS, HAS_IDX, idx) \
    do { \
        const T* d = (const T*)(base); \
        int64_t sum = (acc)->sum_i, sq = (acc)->sum_sq_i, prod = (acc)->prod_i; \
        int64_t mn = (acc)->min_i, mx = (acc)->max_i, live_n = 0; \
        double sum_d = (acc)->sum_d; \
        for (int64_t i = start; i < end; i++) { \
            int64_t row = (HAS_IDX) ? (idx)[i] : i; \
            T raw = d[row]; \
            bool live = !(HAS_NULLS) || raw != (T)(NULL_SENT); \
            int64_t v = live ? (int64_t)raw : 0; \
            int64_t lo = live ? v : INT64_MAX, hi = live ? v : INT64_MIN; \
            sum  = (int64_t)((uint64_t)sum  + (uint64_t)v); \
            sq   = (int64_t)((uint64_t)sq   + (uint64_t)v * (uint64_t)v); \
            prod = (int64_t)((uint64_t)prod * (uint64_t)(live ? v : 1)); \
            sum_d += (double)v; \
            if (lo < mn) mn = lo; \
            if (hi > mx) mx = hi; \
            live_n += live; \
        } \
        (acc)->sum_i = sum; (acc)->sum_sq_i = sq; (acc)->prod_i = prod; \
        (acc)->min_i = mn; (acc)->max_i = mx; (acc)->sum_d = sum_d; \
        (acc)->cnt += live_n; \
        (acc)->null_count += ((end) - (start)) - live_n; \
    } while (0)

/* A float null is its NaN (only a NaN fails v == v); ±inf are live.  A NaN loses both min/max compares by itself. */
#define REDUCE_LOOP_F(T, base, start, end, acc, HAS_NULLS, HAS_IDX, idx) \
    do { \
        const T* d = (const T*)(base); \
        double sum = (acc)->sum_f, sq = (acc)->sum_sq_f, prod = (acc)->prod_f; \
        double mn = (acc)->min_f, mx = (acc)->max_f; \
        int64_t live_n = 0; \
        for (int64_t i = start; i < end; i++) { \
            int64_t row = (HAS_IDX) ? (idx)[i] : i; \
            double raw = d[row]; \
            bool live = !(HAS_NULLS) || raw == raw; \
            double v = live ? raw : 0.0; \
            sum += v; sq += v * v; prod *= live ? raw : 1.0; \
            if (raw < mn) mn = raw; \
            if (raw > mx) mx = raw; \
            live_n += live; \
        } \
        (acc)->sum_f = sum; (acc)->sum_sq_f = sq; (acc)->prod_f = prod; \
        (acc)->min_f = mn; (acc)->max_f = mx; \
        (acc)->cnt += live_n; \
        (acc)->null_count += ((end) - (start)) - live_n; \
    } while (0)

#define DISPATCH_I(T, NULL_SENT, base, start, end, acc, has_nulls, idx) \
    do { \
        if (!(has_nulls) && !(idx)) \
            REDUCE_LOOP_I(T, NULL_SENT, base, start, end, acc, 0, 0, idx); \
        else if (!(has_nulls)) \
            REDUCE_LOOP_I(T, NULL_SENT, base, start, end, acc, 0, 1, idx); \
        else if (!(idx)) \
            REDUCE_LOOP_I(T, NULL_SENT, base, start, end, acc, 1, 0, idx); \
        else \
            REDUCE_LOOP_I(T, NULL_SENT, base, start, end, acc, 1, 1, idx); \
    } while (0)

#define DISPATCH_F(T, base, start, end, acc, has_nulls, idx) \
    do { \
        if (!(has_nulls) && !(idx)) \
            REDUCE_LOOP_F(T, base, start, end, acc, 0, 0, idx); \
        else if (!(has_nulls)) \
            REDUCE_LOOP_F(T, base, start, end, acc, 0, 1, idx); \
        else if (!(idx)) \
            REDUCE_LOOP_F(T, base, start, end, acc, 1, 0, idx); \
        else \
            REDUCE_LOOP_F(T, base, start, end, acc, 1, 1, idx); \
    } while (0)

/* One SYM cell: id 0 is the null sym, and min/max compare by string content. */
#define REDUCE_SYM(ROW, SKIP_NULL) \
    do { \
        int64_t v = read_col_i64(base, ROW, input->type, input->attrs); \
        if ((SKIP_NULL) && v == 0) { acc->null_count++; continue; } \
        acc->sum_i += v; acc->sum_sq_i += v * v; \
        acc->prod_i = (int64_t)((uint64_t)acc->prod_i * (uint64_t)v); \
        if (acc->cnt == 0) { acc->min_i = v; acc->max_i = v; } \
        else { if (sym_lex_lt(dom, v, acc->min_i)) acc->min_i = v; \
               if (sym_lex_gt(dom, v, acc->max_i)) acc->max_i = v; } \
        acc->cnt++; \
    } while (0)

void reduce_range(ray_t* input, int64_t start, int64_t end, reduce_acc_t* acc, bool has_nulls, const int64_t* idx) {
    void* base = ray_data(input);
    switch (input->type) {
    case RAY_BOOL: RAY_BYTE_CASES: {
        const uint8_t* d = (const uint8_t*)base;
        for (int64_t i = start; i < end; i++) {
            int64_t row = idx ? idx[i] : i;
            if (has_nulls && ray_vec_is_null(input, row)) { acc->null_count++; continue; }
            int64_t v = (int64_t)d[row];
            acc->sum_i    = (int64_t)((uint64_t)acc->sum_i    + (uint64_t)v);
            acc->sum_sq_i = (int64_t)((uint64_t)acc->sum_sq_i + (uint64_t)v * (uint64_t)v);
            acc->prod_i   = (int64_t)((uint64_t)acc->prod_i   * (uint64_t)v);
            acc->sum_d   += (double)v;
            if (v < acc->min_i) acc->min_i = v;
            if (v > acc->max_i) acc->max_i = v;
            acc->cnt++;
        }
        break;
    }
    case RAY_I16:
        DISPATCH_I(int16_t, NULL_I16, base, start, end, acc, has_nulls, idx); break;
    case RAY_I32: RAY_TEMPORAL32_CASES:
        DISPATCH_I(int32_t, NULL_I32, base, start, end, acc, has_nulls, idx); break;
    case RAY_I64: RAY_TEMPORAL64_CASES:
        DISPATCH_I(int64_t, NULL_I64, base, start, end, acc, has_nulls, idx); break;
    case RAY_F64: RAY_TEMPORALF_CASES:
        DISPATCH_F(double, base, start, end, acc, has_nulls, idx); break;
    case RAY_F32:
        DISPATCH_F(float, base, start, end, acc, true, idx); break;
    case RAY_SYM: {
        struct ray_sym_domain_s* dom = ray_sym_vec_domain(input);
        if (!has_nulls && !idx)  for (int64_t i = start; i < end; i++) REDUCE_SYM(i, 0);
        else if (!has_nulls)     for (int64_t i = start; i < end; i++) REDUCE_SYM(idx[i], 0);
        else if (!idx)           for (int64_t i = start; i < end; i++) REDUCE_SYM(i, 1);
        else                     for (int64_t i = start; i < end; i++) REDUCE_SYM(idx[i], 1);
        break;
    }
    default: break;
    }
}

void reduce_merge(reduce_acc_t* dst, const reduce_acc_t* src, int8_t in_type, struct ray_sym_domain_s* sym_dom) {
    if (float_family(in_type)) {
        dst->sum_f += src->sum_f;
        dst->sum_sq_f += src->sum_sq_f;
        dst->prod_f *= src->prod_f;
        if (src->min_f < dst->min_f) dst->min_f = src->min_f;
        if (src->max_f > dst->max_f) dst->max_f = src->max_f;
    } else {
        dst->sum_i    = (int64_t)((uint64_t)dst->sum_i    + (uint64_t)src->sum_i);
        dst->sum_sq_i = (int64_t)((uint64_t)dst->sum_sq_i + (uint64_t)src->sum_sq_i);
        dst->prod_i   = (int64_t)((uint64_t)dst->prod_i   * (uint64_t)src->prod_i);
        dst->sum_d   += src->sum_d;
        if (in_type == RAY_SYM) {
            if (src->cnt > 0) {
                if (dst->cnt == 0) { dst->min_i = src->min_i; dst->max_i = src->max_i; }
                else { if (sym_lex_lt(sym_dom, src->min_i, dst->min_i)) dst->min_i = src->min_i;
                       if (sym_lex_gt(sym_dom, src->max_i, dst->max_i)) dst->max_i = src->max_i; }
            }
        } else {
            if (src->min_i < dst->min_i) dst->min_i = src->min_i;
            if (src->max_i > dst->max_i) dst->max_i = src->max_i;
        }
    }
    dst->cnt += src->cnt;
    dst->null_count += src->null_count;
}

/* `src` is the reduced SYM column when out_type == RAY_SYM: the value is a cell id in src's domain and the answer is
 * a SYM atom, which is runtime-domain. */
static ray_t* reduction_i64_result(int64_t val, int8_t out_type, ray_t* src) {
    switch (out_type) {
        case RAY_BOOL:      return ray_bool((bool)val);
        case RAY_DATE:      return ray_date((int32_t)val);
        case RAY_MONTH:     return ray_month((int32_t)val);
        case RAY_TIME:      return ray_time(val);
        case RAY_MINUTE:    return ray_minute((int32_t)val);
        case RAY_SECOND:    return ray_second((int32_t)val);
        case RAY_TIMESTAMP: return ray_timestamp(val);
        case RAY_TIMESPAN:  return ray_timespan(val);
        case RAY_I32:       return ray_i32((int32_t)val);
        case RAY_I16:       return ray_i16((int16_t)val);
        case RAY_BYTE_ONLY: return ray_u8((uint8_t)val);
        case RAY_CHARV:     return ray_char((uint8_t)val);
        case RAY_SYM:       return ray_sym(src ? sym_id_runtime(src, val) : val);
        default:            return ray_i64(val);
    }
}

/* a real keeps its width (e in, e out) and narrows once, from the double the scan accumulated in */
static ray_t* reduction_f_result(double v, int8_t t) {
    return RAY_IS_TEMPORALF(t) ? ray_datetime(v) : make_typed_float((int8_t)-(t == RAY_F32 ? RAY_F32 : RAY_F64), v);
}

/* Empty or all null answers the type's infinity, not null (ref/min.md:21, ref/max.md:19); a boolean, a byte and a char
 * have none, so theirs is the identity of `&` and `|`: the type's greatest and least value (ref/logic.md:15; Dnhugk). */
static ray_t* reduction_extreme_result(ray_op_t* op, int8_t in_type, bool found, double fval, int64_t ival, ray_t* src) {
    int8_t out_type = op->out_type ? op->out_type : in_type;
    if (float_family(out_type)) {
        if (!found) fval = (op->opcode == OP_MIN) ? INFINITY : -INFINITY;
        return reduction_f_result(fval, out_type);
    }
    if (!found && (out_type == RAY_BOOL || ray_is_bytelike(out_type)))
        return reduction_i64_result(op->opcode == OP_MIN ? 0xff : 0, out_type, NULL);
    if (!found && !ray_type_inf(out_type, op->opcode == OP_MIN, &ival))
        return ray_typed_null(-out_type);
    return reduction_i64_result(ival, out_type, out_type == RAY_SYM ? src : NULL);
}

static ray_t* reduction_sum_result(int64_t sum, int8_t in_type) {
    int8_t t = agg_sum_type(in_type);
    return agg_sum_overflows(t, sum) ? ray_typed_null(-RAY_I32) : reduction_i64_result(sum, t, NULL);
}

bool agg_var_final(uint16_t op, int64_t cnt, double sum, double sumsq, double* out) {
    bool sample = op == OP_VAR || op == OP_STDDEV;
    if (cnt <= sample) return false;
    double mean = sum / cnt;
    double v = sumsq / cnt - mean * mean;
    if (v < 0) v = 0;
    if (sample) v = v * cnt / (cnt - 1);
    *out = (op == OP_STDDEV || op == OP_STDDEV_POP) ? sqrt(v) : v;
    return true;
}

ray_t* reduction_result(ray_op_t* op, ray_t* input, const reduce_acc_t* acc, int64_t n) {
    int8_t in_type = input->type;
    bool isf = float_family(in_type);
    bool real = in_type == RAY_F64 || in_type == RAY_F32;
    switch (op->opcode) {
        case OP_SUM:   return real ? reduction_f_result(acc->sum_f, in_type) : reduction_sum_result(acc->sum_i, in_type);
        case OP_PROD:  return real ? reduction_f_result(acc->prod_f, in_type)
                                   : reduction_i64_result(acc->prod_i, agg_sum_type(in_type), NULL);
        case OP_MIN:   return reduction_extreme_result(op, in_type, acc->cnt > 0, acc->min_f, acc->min_i, input);
        case OP_MAX:   return reduction_extreme_result(op, in_type, acc->cnt > 0, acc->max_f, acc->max_i, input);
        case OP_COUNT: return ray_i64(n);              /* cardinality: nulls count */
        case OP_AVG:   return acc->cnt > 0 ? ray_f64((isf ? acc->sum_f : acc->sum_d) / acc->cnt) : ray_typed_null(-RAY_F64);
        case OP_VAR: case OP_VAR_POP:
        case OP_STDDEV: case OP_STDDEV_POP: {
            double v;
            bool ok = agg_var_final(op->opcode, acc->cnt, isf ? acc->sum_f : acc->sum_d,
                                    isf ? acc->sum_sq_f : (double)acc->sum_sq_i, &v);
            return ok ? ray_f64(v) : ray_typed_null(-RAY_F64);
        }
        default:       return ray_error("nyi", NULL);
    }
}

/* A float's null is its NaN whatever the flag says (a computed NaN sets none); a slice's flag is its parent's. */
static bool may_hold_nulls(const ray_t* x) {
    if (float_family(x->type)) return true;
    const ray_t* own = (x->attrs & RAY_ATTR_SLICE) ? x->slice_parent : x;
    return (own->attrs & RAY_ATTR_HAS_NULLS) != 0;
}

/* The integer sum alone: every cell is added and the nulls counted beside it, then their sentinels taken back out
 * (exact: the arithmetic wraps), so a column whose flag only says "may hold nulls" sums at the plain loop's speed. */
#define SUM_LIVE(T, SENT, HAS_NULLS) \
    do { \
        const T* d = (const T*)ray_data(x); \
        uint64_t all = 0, nulls = 0; \
        if (HAS_NULLS) for (int64_t i = start; i < end; i++) { all += (uint64_t)(int64_t)d[i]; nulls += d[i] == (T)(SENT); } \
        else           for (int64_t i = start; i < end; i++) all += (uint64_t)(int64_t)d[i]; \
        acc->sum_i = (int64_t)(all - nulls * (uint64_t)(int64_t)(T)(SENT)); \
    } while (0)

/* What one aggregate needs of reduce_range's scan and no more: the scan of everything costs a sum, an average or an
 * extreme two to three times its own loop.  The double sum in item order is the exact integer sum while every partial
 * is exact, as it is while every live item lies in [-edge, edge), a power of two with n*edge <= 2^53.  Biased by edge
 * such an item is below 2*edge, so the OR of a block shows whether all of it is.  The blocks that are have their sum
 * taken as SUM_LIVE takes it and converted once; from the first that is not, the items are added in order. */
#define AVG_I(T, SENT, HAS_NULLS) \
    do { \
        const T* d = (const T*)ray_data(x); \
        uint64_t room = ((uint64_t)1 << 53) / (uint64_t)(end > start ? end - start : 1); \
        uint64_t edge = (uint64_t)1 << (63 - __builtin_clzll(room)), all = 0, nulls = 0; \
        int64_t i = start; \
        while (i < end) { \
            int64_t stop = end - i < 1024 ? end : i + 1024; \
            uint64_t seen = 0, block = 0, block_nulls = 0; \
            for (int64_t j = i; j < stop; j++) { \
                bool null = (HAS_NULLS) && d[j] == (T)(SENT); \
                seen |= null ? edge : (uint64_t)(int64_t)d[j] + edge; \
                block += (uint64_t)(int64_t)d[j]; \
                block_nulls += null; \
            } \
            if (seen >= 2 * edge) break; \
            all += block; nulls += block_nulls; i = stop; \
        } \
        double sum_d = (double)(int64_t)(all - nulls * (uint64_t)(int64_t)(T)(SENT)); \
        for (; i < end; i++) { \
            bool live = !(HAS_NULLS) || d[i] != (T)(SENT); \
            sum_d += (double)(live ? (int64_t)d[i] : 0); \
            nulls += !live; \
        } \
        acc->sum_d = sum_d; acc->cnt = (end - start) - (int64_t)nulls; \
    } while (0)

/* An integer extreme is exact in any order, so from 16 items up 16 running bests stand side by side for the vectoriser
 * to take as lanes.  A null is selected to the far end, never branched round, and cnt says only whether anything won:
 * a min whose one live value is the far end answers that value as the empty min's 0W. */
#define EXTREME_I(T, SENT, HAS_NULLS, FAR, CMP, FIELD) \
    do { \
        const T* d = (const T*)ray_data(x); \
        T best = FAR; \
        int64_t i = start; \
        if (end - start >= 16) { \
            T lane[16]; \
            for (int k = 0; k < 16; k++) lane[k] = FAR; \
            for (; i + 16 <= end; i += 16) \
                for (int k = 0; k < 16; k++) { \
                    T v = !(HAS_NULLS) || d[i + k] != (T)(SENT) ? d[i + k] : (T)(FAR); \
                    lane[k] = v CMP lane[k] ? v : lane[k]; \
                } \
            for (int k = 0; k < 16; k++) best = lane[k] CMP best ? lane[k] : best; \
        } \
        for (; i < end; i++) { \
            T v = !(HAS_NULLS) || d[i] != (T)(SENT) ? d[i] : (T)(FAR); \
            best = v CMP best ? v : best; \
        } \
        acc->FIELD = best; acc->cnt = (HAS_NULLS) ? best != (T)(FAR) : end - start; \
    } while (0)

/* An integer product wraps, so it is exact in any order: 8 running products cut the multiply's chain from item to
 * item.  A null multiplies by 1. */
#define PROD_I(T, SENT, HAS_NULLS) \
    do { \
        const T* d = (const T*)ray_data(x); \
        uint64_t lane[8] = { 1, 1, 1, 1, 1, 1, 1, 1 }, prod = 1; \
        int64_t i = start; \
        for (; i + 8 <= end; i += 8) \
            for (int k = 0; k < 8; k++) \
                lane[k] *= !(HAS_NULLS) || d[i + k] != (T)(SENT) ? (uint64_t)(int64_t)d[i + k] : 1; \
        for (; i < end; i++) prod *= !(HAS_NULLS) || d[i] != (T)(SENT) ? (uint64_t)(int64_t)d[i] : 1; \
        for (int k = 0; k < 8; k++) prod *= lane[k]; \
        acc->prod_i = (int64_t)prod; \
    } while (0)

/* A min starts from T's greatest value, ~SENT, and a max from its least, SENT: a null for a signed T, 0 for a byte. */
#define FOLD_I(T, SENT, NULLS) \
    do { \
        if (op == OP_SUM)       { if (NULLS) SUM_LIVE(T, SENT, 1); else SUM_LIVE(T, SENT, 0); } \
        else if (op == OP_AVG)  { if (NULLS) AVG_I(T, SENT, 1);    else AVG_I(T, SENT, 0); } \
        else if (op == OP_PROD) { if (NULLS) PROD_I(T, SENT, 1);   else PROD_I(T, SENT, 0); } \
        else if (op == OP_MIN)  { if (NULLS) EXTREME_I(T, SENT, 1, (T)~(T)(SENT), <, min_i); \
                                  else       EXTREME_I(T, SENT, 0, (T)~(T)(SENT), <, min_i); } \
        else                    { if (NULLS) EXTREME_I(T, SENT, 1, (T)(SENT), >, max_i); \
                                  else       EXTREME_I(T, SENT, 0, (T)(SENT), >, max_i); } \
    } while (0)

/* Of equal floats the first must win (a zero keeps its sign), so the best so far stands still while a block of 8 is
 * tested against it, and only a block holding a better item is walked, in order.  A NaN loses every compare by itself,
 * and a float extreme needs no live count: all cnt decides is the identity against the value, and with nothing live
 * the value is still the identity it started from. */
#define EXTREME_F(T, FAR, CMP, FIELD) \
    do { \
        const T* d = (const T*)ray_data(x); \
        double best = FAR; \
        int64_t i = start; \
        for (; i + 8 <= end; i += 8) { \
            int beats = 0; \
            for (int k = 0; k < 8; k++) beats |= (double)d[i + k] CMP best; \
            if (!beats) continue; \
            for (int k = 0; k < 8; k++) if ((double)d[i + k] CMP best) best = (double)d[i + k]; \
        } \
        for (; i < end; i++) if ((double)d[i] CMP best) best = (double)d[i]; \
        acc->FIELD = best; acc->cnt = best != FAR; \
    } while (0)

#define FOLD_F(T) \
    do { \
        if (op == OP_MIN)      EXTREME_F(T, INFINITY, <, min_f); \
        else if (op == OP_MAX) EXTREME_F(T, -INFINITY, >, max_f); \
        else { \
            const T* d = (const T*)ray_data(x); \
            double sum = 0; \
            int64_t live_n = 0; \
            for (int64_t i = start; i < end; i++) { \
                double raw = d[i]; \
                bool live = raw == raw; \
                sum += live ? raw : 0.0; \
                live_n += live; \
            } \
            acc->sum_f = sum; acc->cnt = live_n; \
        } \
    } while (0)

void ray_reduce_fold(uint16_t op, ray_t* x, int64_t start, int64_t end, reduce_acc_t* acc, bool sentinels) {
    bool has_nulls = sentinels || may_hold_nulls(x);
    reduce_acc_init(acc);
    if (op == OP_SUM && x->type == RAY_BOOL) {
        const uint8_t* d = (const uint8_t*)ray_data(x);
        int64_t sum = 0;
        for (int64_t i = start; i < end; i++) sum += d[i] != 0;        /* a decoded boolean may hold any nonzero byte */
        acc->sum_i = sum;
        return;
    }
    /* FOLD_F would take a float product for a sum: it stays in reduce_range, in item order */
    if (op == OP_SUM || op == OP_AVG || op == OP_MIN || op == OP_MAX || (op == OP_PROD && !float_family(x->type)))
        switch (x->type) {
            case RAY_BOOL: RAY_BYTE_CASES:      FOLD_I(uint8_t, 0, 0); return;
            case RAY_I16:                       FOLD_I(int16_t, NULL_I16, has_nulls); return;
            case RAY_I32: RAY_TEMPORAL32_CASES: FOLD_I(int32_t, NULL_I32, has_nulls); return;
            case RAY_I64: RAY_TEMPORAL64_CASES: FOLD_I(int64_t, NULL_I64, has_nulls); return;
            case RAY_F32:                       FOLD_F(float); return;
            case RAY_F64: RAY_TEMPORALF_CASES:  FOLD_F(double); return;
            default: break;
        }
    reduce_range(x, start, end, acc, has_nulls, NULL);
}

ray_t* ray_reduce_finish(uint16_t op, ray_t* x, reduce_acc_t* parts, uint32_t n_parts) {
    for (uint32_t i = 1; i < n_parts; i++) reduce_merge(&parts[0], &parts[i], x->type, ray_sym_vec_domain(x));
    return reduction_result(&(ray_op_t){ .opcode = op }, x, &parts[0], x->len);
}

typedef struct {
    uint16_t op;
    bool sentinels;
    ray_t* x;
    reduce_acc_t* parts;
} fold_t;

static void fold_task(void* ctx, uint32_t task, int64_t start, int64_t end) {
    const fold_t* f = ctx;
    reduce_acc_t acc;
    ray_reduce_fold(f->op, f->x, start, end, &acc, f->sentinels);
    f->parts[task] = acc;
}

ray_t* ray_reduce_vec(uint16_t op, ray_t* x, bool sentinels) {
    if (agg_is_wide_type(x->type) && (op == OP_MIN || op == OP_MAX))
        return agg_wide_reduce(x, op, NULL, x->len, may_hold_nulls(x));
    ray_run_plan_t alone = { .rows = x->len, .grain = x->len, .tasks = 1 };
    /* A float product is one task: a partial can overflow where the product in item order stays finite, and no bound
     * covers a finite answer turned 0w. */
    bool cut = !(op == OP_PROD && float_family(x->type));
    ray_run_plan_t plan = cut ? ray_run_plan(x->len, ray_pardbg_min(RAY_PARALLEL_THRESHOLD)) : alone;
    reduce_acc_t one;
    ray_t* hdr = NULL;
    fold_t f = { .op = op, .sentinels = sentinels, .x = x,
                 .parts = plan.tasks > 1 ? scratch_alloc(&hdr, plan.tasks * sizeof one) : NULL };
    if (!f.parts) {
        plan = alone;
        f.parts = &one;
    }
    ray_run(&plan, fold_task, &f);
    /* A float sum that leaves the finite range is taken again in item order: a partial of two large items can pass
     * DBL_MAX where the items in order, a negative one first, never do. */
    double total = 0;
    for (uint32_t i = 0; i < plan.tasks; i++) total += f.parts[i].sum_f;
    if (plan.tasks > 1 && !isfinite(total)) {
        plan = alone;
        ray_reduce_fold(op, x, 0, x->len, &f.parts[0], sentinels);
    }
    ray_t* r = ray_reduce_finish(op, x, f.parts, plan.tasks);
    scratch_free(hdr);
    return r;
}

ray_t* ray_reduce_range(uint16_t op, ray_t* x, int64_t start, int64_t end) {
    if (ray_run_plan(end - start, ray_pardbg_min(RAY_PARALLEL_THRESHOLD)).tasks > 1) return NULL;
    reduce_acc_t acc;
    ray_reduce_fold(op, x, start, end, &acc, false);
    ray_t* v = reduction_result(&(ray_op_t){ .opcode = op }, x, &acc, end - start);
    return v ? v : ray_error("oom", NULL);
}

ray_t* ray_reduce_runs(uint16_t op, ray_t* x, const int64_t* lens, int64_t n) {
    ray_t* out = ray_list_new(n > 0 ? n : 1);
    for (int64_t j = 0, off = 0; j < n && !RAY_IS_ERR(out); off += lens[j], j++) {
        ray_t* v = ray_reduce_range(op, x, off, off + lens[j]);
        if (!v) { ray_release(out); return NULL; }
        if (RAY_IS_ERR(v)) { ray_release(out); return v; }
        out = ray_list_append(out, v);
        ray_release(v);
    }
    return out;
}
