// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* q_math.c — atomic unary/dyadic math (libm family, xexp/xlog), comparison
 * wrappers (= <> & not), neg/null, and the float-matrix verbs (mmu/inv/lsq)
 *
 * Split from q_registry.c (2026-07-14) — pure function moves; the shared
 * internal surface lives in q_registry_internal.h.  See q_registry.h for
 * the registry contract. */
#define _POSIX_C_SOURCE 200809L
#include "qlang/q_count.h"
#include "qlang/q_registry_internal.h" /* the split's shared surface — brings qlang/q_registry.h + qlang/q_ops.h */
#include "qlang/base/q_err.h"
#include "qlang/ops/q_dollar.h" /* q_dollar_cast — THE conversion home */
#include "lang/eval.h"     /* ray_eq_fn/ray_neq_fn, ray_neg_fn */
#include "lang/internal.h" /* atomic_map_unary, as_f64, is_numeric_or_temporal, make_f64, ray_pow_fn */
#include "qlang/base/q_type.h"  /* q_type_as_i64 / q_type_is_bool / q_type_is_char_atom */
#include "qlang/io/q_handles.h" /* q_handles_pq_neg — a `:pq:` handle's async form */
#include "qlang/eval/q_eval.h"  /* q_eval_apply_value — `%:` applies `%` and ltime */
#include <math.h>          /* sin/cos/tan/asin/acos/atan, exp/log, isfinite, floor/floorf, ceil/ceilf */
#include <string.h>        /* memcpy */
#include <stdlib.h>        /* malloc, free */


/* q monadic `_` / `floor` (ref/floor.md:70-71): a float answers the long at or below it, a float null the long
 * null; every other admitted type answers itself. */
static const char FLOOR_ROW[] = "...hijjjcs........";

ray_t* q_floor_wrap(ray_t* x) {
    char r = x ? q_type_row(FLOOR_ROW, x->type) : 0;
    if (!r || r == '.') return q_err(QE_TYPE);
    if (r == q_type_char(x->type)) { ray_retain(x); return x; }
    if (RAY_ATOM_IS_NULL(x)) return ray_typed_null(-RAY_I64);
    return ray_i64((int64_t)floor(as_f64(x)));
}

/* q `signum x` — sign as INT (i32): null or negative -> -1i, zero -> 0i,
 * positive -> 1i (ref/signum.md).  Kdb ALWAYS returns int, whatever the input
 * width.  A float null (0n) tests as null -> -1i (kdb treats null as negative).
 * Every numeric OR temporal lane reads through as_f64 (which owns the payload
 * per type, incl. the three temporal lanes) — the sign is exact for all of
 * them, so the type-ladder collapses to one admission + one read
 * (`signum 1999.12.31` -> -1i, a pre-epoch date is negative). */
static ray_t* signum_atom(ray_t* x) {
    if (!x) return q_err(QE_TYPE);
    if (RAY_ATOM_IS_NULL(x)) return ray_i32(-1);
    if (is_numeric_or_temporal(x)) {
        double v = as_f64(x);
        return ray_i32(v < 0 ? -1 : (v > 0 ? 1 : 0));
    }
    return q_err(QE_TYPE);
}

/* Broadcast + collapse carrier: registered
 * RAY_FN_NONE so THIS wrapper drives the broadcast, letting a top-level boxed
 * list of i32 atoms collapse to an int vector — kdb shows `signum (0n;0N;0Nt)`
 * as ONE `-1 -1 -1i` line, not one atom per line. */
ray_t* q_signum_wrap(ray_t* x) {
    ray_t* r = is_collection(x) ? atomic_map_unary(signum_atom, x)
                                : signum_atom(x);
    if (!r || RAY_IS_ERR(r) || r->type != RAY_LIST) return r;
    ray_t* c = q_list_collapse(r);   /* owned: retains-or-builds */
    ray_release(r);
    return c;
}

/* q `ceiling x` — least integer >= x, returned as a LONG (kdb `ceiling 2.1` is
 * 3j).  The q_floor_wrap twin: rayfall's `ceil` keeps f64, so this wrapper rounds
 * to i64 exactly like q_floor_wrap.  Ints/bools pass through; f64 null -> long
 * null. */
ray_t* q_ceiling_wrap(ray_t* x) {
    if (!x) return q_err(QE_TYPE);
    if (x->type == -RAY_F64) {
        if (RAY_ATOM_IS_NULL(x)) return ray_typed_null(-RAY_I64);
        return ray_i64((int64_t)ceil(x->f64));
    }
    if (x->type == -RAY_F32) {
        if (RAY_ATOM_IS_NULL(x)) return ray_typed_null(-RAY_I64);
        return ray_i64((int64_t)ceilf((float)x->f64));
    }
    if (x->type == -RAY_I64 || x->type == -RAY_I32 || x->type == -RAY_I16) {
        ray_retain(x);
        return x;
    }
    /* ref/ceiling.md:64-65: b x c -> i */
    if (x->type == -RAY_BOOL || ray_is_bytelike(-x->type)) return ray_i32(x->u8);
    return q_err(QE_TYPE);
}

/* the range type a row names, built from the lane p (owned) by the one cast home */
static ray_t* row_cast(char r, ray_t* p) {
    if (RAY_IS_ERR(p)) return p;
    ray_t* out = q_dollar_cast(q_type_of_char(r), p);
    ray_release(p);
    return out;
}

/* sqrt and the trig verbs print one row (ref/sqrt.md:70-71, sin.md:58-59, cos.md:44-45, tan.md:61-62): the libm
 * call on the lane, a temporal read as its count; a datetime answers a datetime.  A null argument or NaN result is
 * the range type's null. */
static const char LIBM_ROW[] = "f.fffffff.fffzffff";

#define Q_LIBM_UNARY(NAME, FN)                                                                         \
    ray_t* NAME(ray_t* x) {                                                                            \
        char r = x ? q_type_row(LIBM_ROW, x->type) : 0;                                                \
        if (!r || r == '.') return q_err(QE_TYPE);                                                     \
        return row_cast(r, RAY_ATOM_IS_NULL(x) ? ray_typed_null(-RAY_F64) : make_f64(FN(as_f64(x)))); \
    }
Q_LIBM_UNARY(q_sqrt_wrap, sqrt)
Q_LIBM_UNARY(q_sin_wrap,  sin)
Q_LIBM_UNARY(q_cos_wrap,  cos)
Q_LIBM_UNARY(q_tan_wrap,  tan)
Q_LIBM_UNARY(q_asin_wrap, asin)
Q_LIBM_UNARY(q_acos_wrap, acos)
Q_LIBM_UNARY(q_atan_wrap, atan)
#undef Q_LIBM_UNARY

/* ref/neg.md:43-44, and ref/abs.md:49-50 prints the same row */
static const char NEG_ROW[] = "i.ihijefi.pmdznuvt";

/* q `neg` / monadic `-`: a temporal keeps its type and a bool, byte or char answers an int, each rebuilt from its
 * negated lane (0Wd <-> -0Wd); the ints and floats are the base kernel's (its INT_MIN->null width guards).  A
 * temporal's only INT64_MIN is its null, caught first.  A `:pq:` handle sym negs to its async form (a peachq
 * extension). */
ray_t* q_neg_wrap(ray_t* x) {
    if (x && x->type == -RAY_SYM) {
        ray_t* h = q_handles_pq_neg(x);
        return h ? h : q_err(QE_TYPE);
    }
    char r = x ? q_type_row(NEG_ROW, x->type) : 0;
    if (r == '.') return q_err(QE_TYPE);
    int costume = r && temporal_tag((int8_t)-x->type);
    if (!r || (r == q_type_char(x->type) && !costume)) return ray_neg_fn(x);
    if (costume && RAY_ATOM_IS_NULL(x)) { ray_retain(x); return x; }
    return row_cast(r, RAY_IS_TEMPORAL(-x->type) ? ray_i64(-q_type_as_i64(x)) : ray_f64(-as_f64(x)));
}

/* q `abs`: a temporal with a negative count is its neg, any other is itself; the numbers stay the base kernel's.
 * A char is its numeric value in range i, the blank 32 as neg reads it, never a null returned as itself (Dwkqvh). */
ray_t* q_abs_wrap(ray_t* x) {
    if (x && q_type_row(NEG_ROW, x->type) == '.') return q_err(QE_TYPE);
    if (x && temporal_tag((int8_t)-x->type)) {
        if (as_f64(x) < 0) return q_neg_wrap(x);
        ray_retain(x);
        return x;
    }
    if (q_type_is_char_atom(x)) return ray_i32((int32_t)x->u8);
    return ray_abs_fn(x);
}

/* q `x xexp y` — C pow(), the kdb 4.0 2020.07.15 law (embedPy tests/curvefit.t), not ref/exp.md's older exp y * log x:
 * `2 xexp 3` is exactly 8f and `-1 xexp 2` is 1f.  A negative base with a fractional or infinite exponent is 0n,
 * which pow alone misses at pow(-2, inf) = inf and pow(-inf, .5) = inf.  The published domain is `b x h i j e f` on
 * both axes: char is refused although it shares the byte lane, and a null is refused by its TYPE before it is honoured
 * as a null (0Ng). */
ray_t* q_xexp_wrap(ray_t* x, ray_t* y) {
    if (!x || !y || !is_numeric(x) || !is_numeric(y) || q_type_is_char_atom(x) || q_type_is_char_atom(y))
        return q_err(QE_TYPE);
    if (RAY_ATOM_IS_NULL(x) || RAY_ATOM_IS_NULL(y))
        return ray_typed_null(-RAY_F64);
    double xf = as_f64(x), yf = as_f64(y);
    if (xf < 0 && (!isfinite(yf) || yf != floor(yf)))
        return ray_typed_null(-RAY_F64);
    return ray_pow_fn(x, y);
}

/* An int-backed x takes a float y as the long it casts to, in div and so in mod (x-y*x div y): `5 div 2.5` is 1 and
 * `5 mod 1.5 0n 2.5` is 2 0n 2.5 (IsItQ on q 5.0.20260723), while `5.5 div 2.5` stays 2f.  xbar keeps base's plain
 * floor (ref/xbar.md "rounded down to the nearest multiple of x").  q_vecop's lanes read the same divisor. */
static int div_rounds(ray_t* x, ray_t* y) {
    int8_t xt = q_type_elem_tag(x);
    return !q_type_is_float_tag(xt) && xt != -RAY_DATETIME && q_type_is_float_tag(q_type_elem_tag(y));
}

ray_t* q_div_wrap(ray_t* x, ray_t* y) {
    if (!div_rounds(x, y)) return ray_idiv_fn(x, y);
    ray_t* n = q_dollar_cast(RAY_I64, y);
    if (RAY_IS_ERR(n)) return n;
    ray_t* r = ray_idiv_fn(x, n);
    ray_release(n);
    return r;
}

/* x-y*x div y over the rounded divisor; a divisor that rounds to zero, like a null, is the null */
double q_math_round_mod(double x, double y) {
    double n = y != y ? 0.0 : (double)q_dollar_float_lane(RAY_I64, y);
    return n == 0.0 ? NAN : x - y * floor(x / n);
}

ray_t* q_mod_wrap(ray_t* x, ray_t* y) {
    ray_t* r = ray_mod_fn(x, y);
    if (RAY_IS_ERR(r) || !q_type_is_float_tag(r->type) || atom_is_oob_null(x) || atom_is_oob_null(y) || !div_rounds(x, y))
        return r;
    int8_t t = r->type;
    ray_release(r);
    return make_typed_float(t, q_math_round_mod(as_f64(x), as_f64(y)));
}

/* q `x xlog y` — base-x logarithm of y as a FLOAT: log(yf)/log(xf) with both
 * operands cast to float first (ref/log.md "the base-xf logarithm of yf").
 * y null -> 0n; y negative -> 0n (log NaN); y zero -> -inf -> 0n (kdb -0w —
 * the documented single-null divergence).  CHAR operands read as their code
 * points (ref/log.md pins `"A" xlog "C"` == `65 xlog 67` -> 1.00726); xexp
 * does NOT share the char arm (its domain table rejects chars). */
static int xlog_operand(ray_t* v, double* out) {
    if (!v) return 0;
    if (v->type == -RAY_STR && ray_str_len(v) == 1) {   /* legacy 1-char string */
        *out = (double)(unsigned char)ray_str_ptr(v)[0];
        return 1;
    }
    if (v->type == -RAY_CHARV) { *out = (double)v->u8; return 1; }  /* char atom */
    /* Temporal operands cast to float via their payload (ref/log.md domain
     * table: p m d n u v t all map to f; z and s are excluded — codex r2).
     * Temporal NULLS pass through here too; the wrap's null gate turns them
     * into 0n before the payload is used. */
    if (v->type < 0 && RAY_IS_TEMPORAL32(-v->type)) { *out = (double)v->i32; return 1; }
    if (v->type < 0 && RAY_IS_TEMPORAL64(-v->type)) { *out = (double)v->i64; return 1; }
    if (is_numeric(v) || RAY_ATOM_IS_NULL(v)) { *out = as_f64(v); return 1; }
    return 0;
}
ray_t* q_xlog_wrap(ray_t* x, ray_t* y) {
    double xf, yf;
    if (!xlog_operand(x, &xf) || !xlog_operand(y, &yf))
        return q_err(QE_TYPE);
    if ((x->type != -RAY_STR && RAY_ATOM_IS_NULL(x)) ||
        (y->type != -RAY_STR && RAY_ATOM_IS_NULL(y)))
        return ray_typed_null(-RAY_F64);
    return make_f64(log(yf) / log(xf));
}

/* mmu, inv and lsq are plain IEEE arithmetic in their written order: the build's -fassociative-math and
 * -ffp-contract=fast would let any change elsewhere in this unit move their last bits, which the doc goldens pin. */
#if defined(__clang__)
#pragma float_control(push)
#pragma clang fp contract(off) reassociate(off)
#elif defined(__GNUC__)
#pragma GCC push_options
#pragma GCC optimize("no-associative-math", "fp-contract=off")
#endif
/* q `x mmu y` — matrix multiply / dot product (ref/mmu.md).  f64-only (`real`/int
 * -> type; the doc says "float").  A vector is an f64 vec whose axis drops from the
 * result; a matrix is a rectangular list of f64 vecs.  Shape validated up front:
 * ragged / count-y != count-first-x -> length; an empty inner axis sums to 0f (#107). */
int q_mmu_class(ray_t* v, int64_t* first) {  /* 0=vector, 1=matrix, else QMMU_* */
    if (v && v->type == RAY_F64) { *first = q_count(v); return 0; }   /* count x */
    if (v && v->type == RAY_LIST && q_count(v) > 0) {
        ray_t** e = (ray_t**)ray_data(v);
        int64_t w = -1;
        for (int64_t i = 0; i < q_count(v); i++) {
            if (!e[i] || e[i]->type != RAY_F64) return QMMU_BAD;
            int64_t l = q_count(e[i]);
            if (w < 0) w = l; else if (l != w) return QMMU_RAGGED;
        }
        *first = w;                                                   /* count first x */
        return 1;
    }
    return QMMU_BAD;
}

int q_math_numeric_matrix(ray_t* v) {
    if (!v || v->type != RAY_LIST || q_count(v) == 0) return 0;
    ray_t** e = (ray_t**)ray_data(v);
    for (int64_t i = 0; i < q_count(v); i++) {
        if (!e[i] || e[i]->type <= 0 || !q_type_is_num_tag(e[i]->type)) return 0;
    }
    return 1;
}

/* The inner product mmu is built from — every operand reaching it has already been
 * proved a RAY_F64 vector of length n by q_mmu_class, so the read is direct.  NaN
 * folds to the one float null, as the make_f64 this replaced did; ±Inf survives. */
static double mmu_dot(const double* a, const double* b, int64_t n) {
    double acc = 0.0;
    for (int64_t i = 0; i < n; i++) acc += a[i] * b[i];
    return __builtin_isnan(acc) ? NULL_F64 : acc;
}

static void mmu_fold_nan(double* d, int64_t n) {
    for (int64_t j = 0; j < n; j++) if (__builtin_isnan(d[j])) d[j] = NULL_F64;
}

typedef double mmu_v4 __attribute__((vector_size(32)));
enum { MMU_MR = 4, MMU_NR = 8, MMU_KC = 256, MMU_NC = 512 };

/* Every cell is mmu_dot's sum, bit for bit: 0.0 then + x[i;k]*y[k;j] in ascending k, carried across k tiles in
 * out — speed may only come from vectorising across cells and from tiling, never from reordering the sum. */
static void mmu_gemm(ray_t* const* xr, ray_t* const* yr, ray_t* const* outr, int64_t R, int64_t K, int64_t C) {
    const double* yp[MMU_KC];
    for (int64_t i = 0; i < R; i++) memset(ray_data(outr[i]), 0, (size_t)C * sizeof(double));
    for (int64_t jc = 0; jc < C; jc += MMU_NC) {
        int64_t je = C - jc < MMU_NC ? C : jc + MMU_NC;
        for (int64_t kc = 0; kc < K; kc += MMU_KC) {
            int64_t kn = K - kc < MMU_KC ? K - kc : MMU_KC;
            for (int64_t k = 0; k < kn; k++) yp[k] = (const double*)ray_data(yr[kc + k]);
            for (int64_t i = 0; i < R; i += MMU_MR) {
                int64_t mr = R - i < MMU_MR ? R - i : MMU_MR, j = jc;
                const double* xp[MMU_MR];
                double* op[MMU_MR];
                for (int64_t r = 0; r < mr; r++) {
                    xp[r] = (const double*)ray_data(xr[i + r]) + kc;
                    op[r] = (double*)ray_data(outr[i + r]);
                }
                if (mr == MMU_MR)
                    for (; j + MMU_NR <= je; j += MMU_NR) {
                        mmu_v4 c[MMU_MR][2];
                        for (int r = 0; r < MMU_MR; r++) memcpy(c[r], op[r] + j, sizeof c[r]);
                        for (int64_t k = 0; k < kn; k++) {
                            mmu_v4 y0, y1;
                            memcpy(&y0, yp[k] + j, sizeof y0);
                            memcpy(&y1, yp[k] + j + 4, sizeof y1);
                            for (int r = 0; r < MMU_MR; r++) {
                                double a = xp[r][k];
                                c[r][0] += a * y0;
                                c[r][1] += a * y1;
                            }
                        }
                        for (int r = 0; r < MMU_MR; r++) memcpy(op[r] + j, c[r], sizeof c[r]);
                    }
                for (int64_t r = 0; r < mr; r++)
                    for (int64_t k = 0; k < kn; k++) {
                        double a = xp[r][k];
                        for (int64_t jj = j; jj < je; jj++) op[r][jj] += a * yp[k][jj];
                    }
            }
        }
    }
    for (int64_t i = 0; i < R; i++) mmu_fold_nan(ray_data(outr[i]), C);
}

static void mmu_rows_dot(ray_t* const* xr, const double* y, double* od, int64_t R, int64_t K) {
    int64_t i = 0;
    for (; i + 4 <= R; i += 4) {
        const double *a0 = ray_data(xr[i]), *a1 = ray_data(xr[i + 1]), *a2 = ray_data(xr[i + 2]), *a3 = ray_data(xr[i + 3]);
        double s0 = 0.0, s1 = 0.0, s2 = 0.0, s3 = 0.0;
        for (int64_t k = 0; k < K; k++) {
            double b = y[k];
            s0 += a0[k] * b; s1 += a1[k] * b; s2 += a2[k] * b; s3 += a3[k] * b;
        }
        od[i] = s0; od[i + 1] = s1; od[i + 2] = s2; od[i + 3] = s3;
    }
    for (; i < R; i++) od[i] = mmu_dot(ray_data(xr[i]), y, K);
    mmu_fold_nan(od, R);
}

ray_t* q_mmu_wrap(ray_t* x, ray_t* y) {
    int64_t kx, ky;                                     /* count-first (matrix) / count (vec) */
    int xc = q_mmu_class(x, &kx), yc = q_mmu_class(y, &ky);
    if (xc == QMMU_BAD || yc == QMMU_BAD) return q_err(QE_TYPE);
    if (xc == QMMU_RAGGED || yc == QMMU_RAGGED) return q_err(QE_LENGTH);
    if (kx != q_count(y)) return q_err(QE_LENGTH);          /* count y must match */

    if (!xc && !yc) return make_f64(mmu_dot(ray_data(x), ray_data(y), kx));

    int64_t R = xc ? q_count(x) : 1, C = yc ? ky : 1;   /* result rows / cols (an axis drops for a vec operand) */
    if (xc && !yc) {
        ray_t* out = ray_vec_new(RAY_F64, R);
        if (!out || RAY_IS_ERR(out)) return out ? out : q_err(QE_OOM);
        out->len = R;
        mmu_rows_dot((ray_t**)ray_data(x), ray_data(y), ray_data(out), R, kx);
        return out;
    }
    if (!xc) {
        ray_t* out = ray_vec_new(RAY_F64, C > 0 ? C : 1);
        if (!out || RAY_IS_ERR(out)) return out ? out : q_err(QE_OOM);
        out->len = C;
        mmu_gemm(&x, (ray_t**)ray_data(y), &out, 1, kx, C);
        return out;
    }
    ray_t* out = ray_list_new(R);
    if (!out || RAY_IS_ERR(out)) return out ? out : q_err(QE_OOM);
    for (int64_t i = 0; i < R; i++) {
        ray_t* row = ray_vec_new(RAY_F64, C > 0 ? C : 1);
        if (!row || RAY_IS_ERR(row)) { ray_release(out); return row ? row : q_err(QE_OOM); }
        row->len = C;
        out = ray_list_append(out, row); ray_release(row);   /* append RETAINS */
        if (RAY_IS_ERR(out)) return out;
    }
    mmu_gemm((ray_t**)ray_data(x), (ray_t**)ray_data(y), (ray_t**)ray_data(out), R, kx, C);
    return out;
}

/* inv/lsq factor in flat row-major scratch; results rebuild as the q_mmu_wrap shape. */
static double* mat_flat(ray_t* m, int64_t rows, int64_t cols) {
    double* a = (double*)malloc((size_t)(rows * cols) * sizeof(double));
    if (!a) return NULL;
    ray_t** rowv = (ray_t**)ray_data(m);
    for (int64_t i = 0; i < rows; i++)
        memcpy(a + i * cols, ray_data(rowv[i]), (size_t)cols * sizeof(double));
    return a;
}

static ray_t* mat_rows_new(const double* a, int64_t rows, int64_t cols) {
    ray_t* out = ray_list_new(rows > 0 ? rows : 1);
    if (!out || RAY_IS_ERR(out)) return out ? out : q_err(QE_OOM);
    for (int64_t i = 0; i < rows; i++) {
        ray_t* row = ray_vec_from_raw(RAY_F64, a + i * cols, cols);
        if (!row || RAY_IS_ERR(row)) { ray_release(out); return row ? row : q_err(QE_OOM); }
        out = ray_list_append(out, row); ray_release(row);   /* append RETAINS */
        if (RAY_IS_ERR(out)) return out;
    }
    return out;
}

/* q `inv x` — matrix inverse of a non-singular float matrix by LU decomposition
 * with partial pivoting (ref/inv.md "Since V3.6 2017.09.26 inv uses LU
 * decomposition"; float-only per ref/matrixes.md).  Right-looking elimination,
 * then one permuted-identity solve per result column — this exact order
 * reproduces the doc goldens' rounding noise (`a mmu inv a` off-diagonals).
 * A zero pivot (singular) answers an n x n of 0n: quantQ inspects inv's nulls (#113). */
ray_t* q_inv_wrap(ray_t* x) {
    int64_t w;
    int xc = q_mmu_class(x, &w);
    if (xc == QMMU_BAD || xc == 0) return q_err(QE_TYPE);
    if (xc == QMMU_RAGGED) return q_err(QE_LENGTH);
    int64_t n = q_count(x);
    if (w != n) return q_err(QE_LENGTH);

    double* a = mat_flat(x, n, n);
    int64_t* piv = a ? (int64_t*)malloc((size_t)n * sizeof(int64_t)) : NULL;
    double* r = piv ? (double*)malloc((size_t)(n * n + n) * sizeof(double)) : NULL;
    if (!r) { free(piv); free(a); return q_err(QE_WSFULL); }
    double* b = r + n * n;
    for (int64_t i = 0; i < n; i++) piv[i] = i;

    int singular = 0;
    for (int64_t k = 0; k < n && !singular; k++) {
        int64_t p = k;
        for (int64_t i = k + 1; i < n; i++)
            if (fabs(a[i * n + k]) > fabs(a[p * n + k])) p = i;
        if (a[p * n + k] == 0.0) { singular = 1; break; }
        if (p != k) {
            for (int64_t j = 0; j < n; j++) { double t = a[k * n + j]; a[k * n + j] = a[p * n + j]; a[p * n + j] = t; }
            int64_t t = piv[k]; piv[k] = piv[p]; piv[p] = t;
        }
        for (int64_t i = k + 1; i < n; i++) {
            a[i * n + k] /= a[k * n + k];
            for (int64_t j = k + 1; j < n; j++) a[i * n + j] -= a[i * n + k] * a[k * n + j];
        }
    }

    for (int64_t i = 0; singular && i < n * n; i++) r[i] = NULL_F64;
    for (int64_t c = 0; !singular && c < n; c++) {
        for (int64_t i = 0; i < n; i++) b[i] = piv[i] == c ? 1.0 : 0.0;
        for (int64_t i = 0; i < n; i++) {                    /* L (unit diag) forward */
            double s = b[i];
            for (int64_t j = 0; j < i; j++) s -= a[i * n + j] * b[j];
            b[i] = s;
        }
        for (int64_t i = n - 1; i >= 0; i--) {               /* U backward */
            double s = b[i];
            for (int64_t j = i + 1; j < n; j++) s -= a[i * n + j] * b[j];
            b[i] = s / a[i * n + i];
        }
        for (int64_t i = 0; i < n; i++) r[i * n + c] = b[i];
    }

    ray_t* out = mat_rows_new(r, n, n);
    free(r); free(piv); free(a);
    return out;
}

/* q `x lsq y` — least squares: R such that R mmu y best fits x, both float
 * matrixes sharing a column count (ref/lsq.md: "lsq solves a normal equations
 * matrix via Cholesky decomposition"; float-only per ref/matrixes.md).  NEVER
 * `x mmu inv y` — that shortcut needs square y, and ref/lsq.md's own second
 * example divides a 3x4 by a 3x4.  G = y mmu flip y, C = x mmu flip y (the
 * existing kernels); G symmetric makes R G = C a per-row solve through the
 * Cholesky factor.  Non-positive-definite G -> 'domain. */
ray_t* q_lsq_wrap(ray_t* x, ray_t* y) {
    int64_t px, py;
    int xc = q_mmu_class(x, &px), yc = q_mmu_class(y, &py);
    if (xc == QMMU_BAD || yc == QMMU_BAD || xc == 0 || yc == 0) return q_err(QE_TYPE);
    if (xc == QMMU_RAGGED || yc == QMMU_RAGGED) return q_err(QE_LENGTH);
    if (px != py) return q_err(QE_LENGTH);
    int64_t m = q_count(x), n = q_count(y);

    ray_t* yt = q_flip_wrap(y);
    if (!yt || RAY_IS_ERR(yt)) return yt ? yt : q_err(QE_OOM);
    ray_t* gm = q_mmu_wrap(y, yt);                          /* n x n normal matrix */
    if (!gm || RAY_IS_ERR(gm)) { ray_release(yt); return gm ? gm : q_err(QE_OOM); }
    ray_t* cm = q_mmu_wrap(x, yt);                          /* m x n right-hand sides */
    ray_release(yt);
    if (!cm || RAY_IS_ERR(cm)) { ray_release(gm); return cm ? cm : q_err(QE_OOM); }

    double* g = mat_flat(gm, n, n);
    double* c = g ? mat_flat(cm, m, n) : NULL;
    ray_release(gm); ray_release(cm);
    if (!c) { free(g); return q_err(QE_WSFULL); }

    for (int64_t i = 0; i < n; i++) {                        /* Cholesky G = L L' in place */
        for (int64_t j = 0; j <= i; j++) {
            double s = g[i * n + j];
            for (int64_t k = 0; k < j; k++) s -= g[i * n + k] * g[j * n + k];
            if (i == j) {
                if (s <= 0.0) { free(c); free(g); return q_err(QE_DOMAIN); }
                g[i * n + j] = sqrt(s);
            } else
                g[i * n + j] = s / g[j * n + j];
        }
    }

    for (int64_t row = 0; row < m; row++) {                  /* per row: L z = c, L' r = z */
        double* b = c + row * n;
        for (int64_t i = 0; i < n; i++) {
            double s = b[i];
            for (int64_t k = 0; k < i; k++) s -= g[i * n + k] * b[k];
            b[i] = s / g[i * n + i];
        }
        for (int64_t i = n - 1; i >= 0; i--) {
            double s = b[i];
            for (int64_t k = i + 1; k < n; k++) s -= g[k * n + i] * b[k];
            b[i] = s / g[i * n + i];
        }
    }

    ray_t* out = mat_rows_new(c, m, n);
    free(c); free(g);
    return out;
}
#if defined(__clang__)
#pragma float_control(pop)
#elif defined(__GNUC__)
#pragma GCC pop_options
#endif

/* q char-string comparison — q treats a string as a char vector, so `=`/`<>`
 * compare element-wise and yield a boolean vector (`"abc"="abd"` -> 110b).
 * rayfall's `==`/`!=` (ray_eq_fn/ray_neq_fn) compare two -RAY_STR atoms as
 * whole values (a single 0b/1b), so the q verbs wrap them.  Two -RAY_STR
 * operands take the element-wise path here (equal length -> boolean vector,
 * unequal -> a q `length` error); everything else delegates to rayfall. */
static int is_str_atom(ray_t* x) { return x && x->type == -RAY_STR; }

static ray_t* str_cmp_vec(ray_t* a, ray_t* b, int eq) {
    const char* pa = ray_str_ptr(a); size_t la = ray_str_len(a);
    const char* pb = ray_str_ptr(b); size_t lb = ray_str_len(b);
    if (la != lb)
        return q_err(QE_LENGTH);
    uint8_t stack[128];
    uint8_t* bits = (la <= sizeof stack) ? stack : (uint8_t*)malloc(la ? la : 1);
    if (!bits) return q_err(QE_WSFULL);
    for (size_t i = 0; i < la; i++)
        bits[i] = (uint8_t)(eq ? (pa[i] == pb[i]) : (pa[i] != pb[i]));
    ray_t* r = ray_vec_from_raw(RAY_BOOL, bits, (int64_t)la);
    if (bits != stack) free(bits);
    return r;
}

/* q `=`/`<>` own their structure dispatch (Q_OPS rows are QR_FN2, NON-atomic):
 * legacy STR pairs keep str_cmp_vec; every other collection shape — charv
 * included, exactly as u8 — delegates to the SAME opcode-0 atomic broadcast
 * eval used before the rows dropped RAY_FN_ATOMIC (recursion re-enters this
 * wrapper per element and terminates at the two-atom scalar kernel). */
ray_t* q_eq_wrap(ray_t* a, ray_t* b) {
    if (is_str_atom(a) && is_str_atom(b)) return str_cmp_vec(a, b, 1);
    if (is_collection(a) || is_collection(b))
        return atomic_map_binary(q_eq_wrap, a, b);
    return ray_eq_fn(a, b);
}

ray_t* q_ne_wrap(ray_t* a, ray_t* b) {
    if (is_str_atom(a) && is_str_atom(b)) return str_cmp_vec(a, b, 0);
    if (is_collection(a) || is_collection(b))
        return atomic_map_binary(q_ne_wrap, a, b);
    return ray_neq_fn(a, b);
}

/* q dyadic `&`/`|` — Lesser/Greater: min/max, and on flags boolean and/or.
 * ref/lesser.md gives "the lesser of their underlying VALUES returned as the
 * higher of the two TYPES" — a compare-and-retag, never a promoted
 * computation, so the whole domain is one ordering probe (ray_min2_fn) plus
 * the printed result-type matrix (q_type_common) discharged through THE cast
 * home.  Registered ATOMIC: eval maps the vector/dict/table shapes. */
static ray_t* minmax2(ray_t* a, ray_t* b, int want_min) {
    if (!a || !b || !ray_is_atom(a) || !ray_is_atom(b))
        return q_err(QE_TYPE);
    int8_t ta = (int8_t)-a->type, tb = (int8_t)-b->type;
    int8_t t = q_type_common(ta, tb);
    if (!t && ta == RAY_GUID && tb == RAY_GUID) t = RAY_GUID;   /* KDB-X 5.0 orders guids for & and |, not arithmetic */
    if (!t) return q_err(QE_TYPE);
    ray_t* r = want_min ? ray_min2_fn(a, b) : ray_max2_fn(a, b);
    /* the matrix diagonal is the identity, so a same-tag pair needs no retag */
    if (ta == tb || !r || RAY_IS_ERR(r)) return r;
    /* min2/max2 PICK an operand, so the winner's tag is ta or tb by identity —
     * when it already is the result tag the retag is a no-op too. */
    if (((r == a) ? ta : tb) == t) return r;
    ray_t* c = q_dollar_cast(t, r);
    ray_release(r);
    return c;
}

/* `%:` is reciprocal and, on a temporal, ltime — one kdb primitive (code 4), so a temporal ltime refuses
 * (ref/gtime.md: timestamp or datetime) is refused whichever name applies it */
ray_t* q_reciprocal_wrap(ray_t* x) {
    if (x && temporal_tag((int8_t)(x->type < 0 ? -x->type : x->type)))
        return x->type < 0 ? q_ltime_wrap(x) : q_eval_apply_value(q_registry_lookup_name("ltime", 5, Q_MONADIC), &x, 1);
    ray_t* args[2] = { ray_i64(1), x };
    ray_t* r = q_eval_apply_value(q_registry_lookup_name("%", 1, Q_DYADIC), args, 2);
    ray_release(args[0]);
    return r;
}

ray_t* q_min2_wrap(ray_t* a, ray_t* b) { return minmax2(a, b, 1); }
ray_t* q_max2_wrap(ray_t* a, ray_t* b) { return minmax2(a, b, 0); }

/* q `not x` — "0b where x is not equal to zero, and 1b otherwise" (ref/not.md).
 * That IS `x=0`: ray_eq_fn already owns every lane's zero, the null rule
 * ("nulls and infinities never equal zero").  `~:` is also hdel
 * (basics/parsetrees.md qfind"~:" -> `not`hdel): a symbol atom is hdel's — a file symbol is deleted, a plain one
 * 'nyi; a symbol vector is 'type (atomic1). */
ray_t* q_not_wrap(ray_t* x) {
    if (x && x->type == -RAY_SYM) return q_hdel_wrap(x);
    ray_t* z = ray_i64(0);
    ray_t* r = ray_eq_fn(x, z);
    ray_release(z);
    return r;
}
