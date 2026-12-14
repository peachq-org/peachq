// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* ops/q_sort.c — the q grade family: iasc/idesc over vectors, general lists,
 * dicts, tables and keyed tables, plus xbar bucketing.  Holds THE ordering law
 * (q_sort_cmp) for the values the radix kernel has no key for.
 *
 * Split from q_list.c (2026-07-27) — pure function moves, no behaviour change.
 * asc/desc/rank/xrank/xasc/xdesc are q.q derivations over these (QR_QSRC), not
 * C; asc and desc ask `.Q.c.asc`/`.Q.c.desc` here for a value sort first.  See
 * q_registry.h for the registry contract. */
#define _POSIX_C_SOURCE 200809L
#include "qlang/q_count.h"
#include "qlang/q_registry_internal.h" /* the split's shared surface — brings qlang/q_registry.h + qlang/q_ops.h */
#include "qlang/base/q_err.h"
#include "qlang/q_builtins.h"  /* q_builtins_type_num — the q type-id key */
#include "qlang/eval/q_eval.h" /* carrier kind / iter id / lambda source */
#include "qlang/ops/q_index.h" /* q_index_elem_at — THE element read */
#include "qlang/ops/q_dollar.h" /* q_dollar_cast — THE conversion home */
#include "qlang/ops/q_vecop.h"  /* q_vecop_binary — the vector lanes xbar steps on */
#include "lang/eval.h"     /* ray_at_fn, ray_idiv_fn, ray_mul_fn */
#include "lang/internal.h" /* ray_iasc_fn / ray_idesc_fn, as_f64 */
#include "vec/vec.h"
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

/* ===== q grade / bucket family ============================================
 * GRADE IS THE PRIMITIVE: iasc/idesc own ordering for every structure (vector →
 * ray_iasc_fn; general list → ord_grade; dict → keys by the value grade;
 * table/keyed → grade_table), and asc/desc/rank/xrank/xasc/xdesc are q.q
 * derivations over them (index once, ONE gather).  xbar is `x*y div x`. */

/* Reorder a keys-or-vals vector by a grade-index vector (owned grade).  A grade never misses, so a typed vector is
 * ONE gather; anything else is indexed boxed and collapsed back to a typed vector.  Releases `grade`. */
static ray_t* reindex_collapse(ray_t* vec, ray_t* grade) {
    if (!grade || RAY_IS_ERR(grade)) return grade;
    if (ray_is_vec(vec) && vec->type != RAY_LIST && vec->type != RAY_ENUM) {
        ray_t* r = ray_gather_by_idx(vec, (int64_t*)ray_data(grade), q_count(grade));
        ray_release(grade);
        return r;
    }
    ray_t* boxed = ray_at_fn(vec, grade);
    ray_release(grade);
    if (!boxed || RAY_IS_ERR(boxed)) return boxed;
    if (boxed->type == RAY_LIST) {
        ray_t* c = q_list_collapse(boxed);
        ray_release(boxed);
        return c;
    }
    return boxed;
}

/* ===== THE ordering law, for values the radix kernel has no key for ========
 * ref/asc.md: a mixed list sorts "within datatype" (:21), a nested list
 * "lexicographically" (:22).  So: TYPE NUMBER FIRST — the `type each` transcript
 * at :60-68 puts bool before long before char before date — then the published
 * intra-type order.  ONE comparison: every q door (iasc/idesc, asc/desc, xasc,
 * a By key) inherits it by being a derivation, and `bin` (ops/q_search.c) orders
 * every same-type pair with it.  bin itself REFUSES a cross-type pair where this
 * law must ORDER it (bin.md: "an atom of exactly the same type"). */

/* Groups run in ascending |type number| — `test/q/sort/asc.qcmd`'s mixed-list
 * row is the anchor (`-1 -7 -7 -10 -10 -14h`), so this half is published, not
 * chosen.  The rest is ours: an atom sorts adjacent to, and BEFORE, the vector
 * of its own datatype, and the general list (0h) leads.  Injective over the tag
 * range, so equal keys mean equal types.  FUNCTION values key on their q type
 * id (100h..) — community law, test/q/community/sort_functions.qcmd — which
 * ascending |type| places after every data type (peachq's own placement). */
static int64_t ord_type_key(ray_t* x) {
    int64_t t = q_builtins_type_num(x);
    if (t >= 100) return 2 * t;
    return t < 0 ? -2 * t : 2 * t + 1;
}

/* The datatypes q publishes NO intra-type order for — an ENUMERATED catalogue,
 * never a default arm, because a default is what makes "no law here" and "law
 * not implemented yet" indistinguishable.  They tie, and the stable grade then
 * keeps input order: q is total, and the order among genuinely unspecified
 * elements is not something a caller can depend on. */
static int ord_unordered(int8_t t) {
    switch (t < 0 ? -t : t) {
    case RAY_TABLE: case RAY_DICT:
        return 1;
    default:
        return 0;
    }
}

static int ord_cmp_i64(int64_t x, int64_t y) { return x < y ? -1 : x > y; }

/* NaN, the float null, sorts first; every other pair compares exactly. */
static int ord_cmp_f64(double x, double y) {
    if (isnan(x) || isnan(y)) return isnan(x) ? (isnan(y) ? 0 : -1) : 1;
    return x < y ? -1 : x > y;
}

static int ord_cmp_str(ray_t* sa, ray_t* sb) {
    if (!sa || !sb) return 0;
    int c = ray_str_cmp(sa, sb);
    return c < 0 ? -1 : c > 0;
}

/* Within one function type: primitives compare by their manifest kdb_op
 * identity number (`::` IS unary primitive 0), iterators by adverb id,
 * lambdas by VERBATIM SOURCE (a recorded peachq choice — kdb recurses the
 * value structure, which pins bytecode); proj/comp/deriv carriers tie and
 * the stable grade keeps input order. */
static int64_t ord_fn_id(ray_t* x, int8_t qt) {
    if (RAY_IS_NULL(x)) return 0;
    if (qt == 103) return q_eval_apply_iter_id(x);
    if (qt == 101 || qt == 102) return q_registry_kdb_op_of(x, NULL);
    return 0;
}

static int ord_cmp_fn(ray_t* a, ray_t* b, int8_t qt) {
    if (qt == 100) {
        return ord_cmp_str(q_eval_apply_lambda_src(a), q_eval_apply_lambda_src(b));   /* borrowed; NULL on engine lambdas */
    }
    return ord_cmp_i64(ord_fn_id(a, qt), ord_fn_id(b, qt));
}

/* Lexicographic over items, shorter-prefix-first.  Two vectors of one datatype compare straight off their storage,
 * by the lane q_sort_cmp reads their atoms in: bytes, booleans and guids in one memcmp, then the int, float and
 * symbol lanes; any other pair reads its items. */
static int ord_cmp_items(ray_t* a, ray_t* b) {
    int64_t la = q_count(a), lb = q_count(b), n = la < lb ? la : lb;
    int8_t t = a->type;
    int w = q_type_int_index_width(t);
    const void* pa = ray_data(a);
    const void* pb = ray_data(b);
    int c = 0;
    if (ray_is_bytelike(t) || t == RAY_BOOL || t == RAY_GUID) {
        c = n ? memcmp(pa, pb, (size_t)n * ray_type_sizes[t]) : 0;
        c = c < 0 ? -1 : c > 0;
    } else if (w > 1) {
        for (int64_t i = 0; i < n && !c; i++)
            c = w == 8 ? ord_cmp_i64(((const int64_t*)pa)[i], ((const int64_t*)pb)[i])
              : w == 4 ? ord_cmp_i64(((const int32_t*)pa)[i], ((const int32_t*)pb)[i])
                       : ord_cmp_i64(((const int16_t*)pa)[i], ((const int16_t*)pb)[i]);
    } else if (t == RAY_F32) {
        for (int64_t i = 0; i < n && !c; i++) c = ord_cmp_f64(((const float*)pa)[i], ((const float*)pb)[i]);
    } else if (q_type_is_float_tag(t) || RAY_IS_TEMPORALF(t)) {
        for (int64_t i = 0; i < n && !c; i++) c = ord_cmp_f64(((const double*)pa)[i], ((const double*)pb)[i]);
    } else if (t == RAY_SYM) {
        for (int64_t i = 0; i < n && !c; i++) c = ord_cmp_str(ray_sym_vec_cell(a, i), ray_sym_vec_cell(b, i));
    } else {
        for (int64_t i = 0; i < n && !c; i++) {
            ray_t* ea = q_index_elem_at(a, i);
            ray_t* eb = q_index_elem_at(b, i);
            c = (ea && eb && !RAY_IS_ERR(ea) && !RAY_IS_ERR(eb)) ? q_sort_cmp(ea, eb) : 0;
            if (ea) ray_release(ea);
            if (eb) ray_release(eb);
        }
    }
    return c ? c : ord_cmp_i64(la, lb);
}

/* THE comparison: ascending |type number|, then the lane's own order (the key
 * is ord_type_key, NOT the signed tag).  Nulls sort FIRST —
 * NaN by the explicit test, the int sentinels by being their lane's minimum,
 * which is also the radix kernel's ascending convention. */
int q_sort_cmp(ray_t* a, ray_t* b) {
    if (a == b) return 0;
    if (!a || !b) return a ? 1 : -1;
    if (q_enum_is(a) || q_enum_is(b)) {   /* an enum orders by its symbols (q_enum_meet), as the vector grade does */
        ray_t* m[2];
        ray_t* bad = q_enum_meet(a, b, 1, m);
        if (bad) { ray_error_free(bad); return 0; }
        int c = q_sort_cmp(m[0], m[1]);
        ray_release(m[0]);
        ray_release(m[1]);
        return c;
    }
    if (a->type != b->type || !(a->type < 0 || ray_is_vec(a))) {   /* a data atom's or vector's type is its tag */
        int64_t ka = ord_type_key(a), kb = ord_type_key(b);
        if (ka != kb) return ka < kb ? -1 : 1;
        if (ka >= 200) return ord_cmp_fn(a, b, (int8_t)(ka / 2));
    }
    if (a->type < 0) {
        switch (-a->type) {
        case RAY_BOOL:   /* the one lane as_i64 has no explicit read for */
            return ord_cmp_i64(a->b8, b->b8);
        RAY_BYTE_CASES: case RAY_I16: case RAY_I32: case RAY_I64:
        RAY_TEMPORAL32_CASES: RAY_TEMPORAL64_CASES:
            return ord_cmp_i64(q_type_as_i64(a), q_type_as_i64(b));
        case RAY_F32: case RAY_F64: RAY_TEMPORALF_CASES:
            return ord_cmp_f64(as_f64(a), as_f64(b));
        case RAY_SYM:   /* symbols order by their STRING */
            return ord_cmp_str(ray_sym_str(a->i64), ray_sym_str(b->i64));
        case RAY_STR:
            return ord_cmp_str(a, b);
        case RAY_GUID: { int c = memcmp(ray_guid_bytes(a), ray_guid_bytes(b), 16); return c < 0 ? -1 : c > 0; }
        default: break;
        }
    } else if (a->type == RAY_LIST || ray_is_vec(a)) {
        return ord_cmp_items(a, b);
    }
    assert(ord_unordered(a->type) && "ordering law: type outside the catalogue");
    return 0;
}

/* One comparison between two ITEMS of v, by index. */
static int ord_cmp_at(ray_t* v, int64_t i, int64_t j) {
    ray_t* a = q_index_elem_at(v, i);
    ray_t* b = q_index_elem_at(v, j);
    int c = (a && b && !RAY_IS_ERR(a) && !RAY_IS_ERR(b)) ? q_sort_cmp(a, b) : 0;
    if (a) ray_release(a);
    if (b) ray_release(b);
    return c;
}

bool q_sort_non_descending(ray_t* x, int64_t from, int64_t n) {
    for (int64_t i = from; i + 1 < from + n; i++)
        if (ord_cmp_at(x, i, i + 1) > 0) return false;
    return true;
}

/* THE comparison grade: a stable bottom-up merge sort of `til count x` under
 * q_sort_cmp.  Ties take the left run, so equals keep input order for idesc too. */
static ray_t* ord_grade(ray_t* x, int desc) {
    int64_t n = q_count(x);
    ray_t* g = ray_vec_new(RAY_I64, n);
    if (!g || RAY_IS_ERR(g)) return g ? g : q_err(QE_OOM);
    g->len = n;
    int64_t* a = (int64_t*)ray_data(g);
    for (int64_t i = 0; i < n; i++) a[i] = i;
    if (n < 2) return g;
    ray_t* scratch = ray_vec_new(RAY_I64, n);
    if (!scratch || RAY_IS_ERR(scratch)) {
        ray_release(g);
        return scratch ? scratch : q_err(QE_OOM);
    }
    scratch->len = n;
    int64_t* b = (int64_t*)ray_data(scratch);
    for (int64_t w = 1; w < n; w *= 2) {
        for (int64_t lo = 0; lo < n; lo += 2 * w) {
            int64_t mid = lo + w < n ? lo + w : n;
            int64_t hi  = lo + 2 * w < n ? lo + 2 * w : n;
            int64_t i = lo, j = mid, k = lo;
            while (i < mid && j < hi) {
                int c = ord_cmp_at(x, a[j], a[i]);
                b[k++] = (desc ? -c : c) < 0 ? a[j++] : a[i++];
            }
            while (i < mid) b[k++] = a[i++];
            while (j < hi)  b[k++] = a[j++];
        }
        int64_t* t = a; a = b; b = t;
    }
    if (a != (int64_t*)ray_data(g))
        memcpy(ray_data(g), a, (size_t)n * sizeof(int64_t));
    ray_release(scratch);
    return g;
}

/* A column the radix kernel cannot key must not TIE — a tie leaves the running
 * order to win and hands the caller a plausible identity permutation, which
 * is how a missing ordering law became a wrong answer.  Order it by the law and
 * give the kernel the DENSE rank, which carries the order AND the ties. */
static ray_t* ord_dense_rank(ray_t* col) {
    int64_t n = q_count(col);
    ray_t* g = ord_grade(col, 0);
    if (!g || RAY_IS_ERR(g)) return g ? g : q_err(QE_OOM);
    ray_t* r = ray_vec_new(RAY_I64, n);
    if (!r || RAY_IS_ERR(r)) { ray_release(g); return r ? r : q_err(QE_OOM); }
    r->len = n;
    int64_t* rp = (int64_t*)ray_data(r);
    const int64_t* gp = (const int64_t*)ray_data(g);
    for (int64_t i = 0, rank = 0; i < n; i++) {
        if (i && ord_cmp_at(col, gp[i - 1], gp[i])) rank++;
        rp[gp[i]] = rank;
    }
    ray_release(g);
    return r;
}

/* One table column as a key the single-key grade can order: an enum by its resolved values (or position, for a
 * reference domain), a list of strings as a string column, any other general list by its dense rank — the one
 * type the kernel ignores.  Owned. */
static ray_t* grade_key(ray_t* col) {
    if (!col) return q_err(QE_TYPE);
    if (col->type == RAY_ENUM) return q_enum_val_image(col);
    if (col->type == RAY_LIST) {
        ray_t* s = q_str_col_of_charvs(col);
        return s ? s : ord_dense_rank(col);
    }
    ray_retain(col);
    return col;
}

/* q `iasc`/`idesc` on a TABLE — the lexicographic row grade, as an LSD composition of single-key grades: grade the
 * last column, then each column to its left in the running order, folding perm = perm[g].  Correct because each
 * grade is stable (ray_sort_indices is, for every key type): ties keep the running order, which is the minor
 * columns' order and, under it all, row position, so idesc keeps equal rows in input order too. */
static ray_t* grade_table(ray_t* t, int desc) {
    int64_t nc = ray_table_ncols(t);
    int64_t nr = q_count(t);
    if (nc <= 0) return q_err(QE_TYPE);
    if (nr == 0) {
        ray_t* g = ray_vec_new(RAY_I64, 0);
        if (g && !RAY_IS_ERR(g)) g->len = 0;
        return g;
    }
    uint8_t d = (uint8_t)desc;
    ray_t* perm = NULL;
    for (int64_t c = nc - 1; c >= 0; c--) {
        ray_t* key = grade_key(ray_table_get_col_idx(t, c));
        if (key && !RAY_IS_ERR(key) && perm) {
            ray_retain(perm);
            ray_t* k2 = reindex_collapse(key, perm);
            ray_release(key);
            key = k2;
        }
        ray_t* g = !key || RAY_IS_ERR(key) ? key : ray_sort_indices(&key, &d, NULL, 1, nr);
        if (key && !RAY_IS_ERR(key)) ray_release(key);
        if (g && !RAY_IS_ERR(g) && perm) g = reindex_collapse(perm, g);
        if (perm) ray_release(perm);
        if (!g || RAY_IS_ERR(g)) return g ? g : q_err(QE_OOM);
        perm = g;
    }
    return perm;
}

/* Grade a general (boxed) list.  Collapse first, so a list that IS one datatype
 * keeps the radix kernel's answer and its speed, and a list of strings sorts as a
 * string column, whose sort keys each item once where the comparison grade reads
 * two per comparison; only a genuinely mixed or nested list reaches the comparison
 * grade.  A run of like row-dicts collapses to a TABLE, which grades by its rows. */
static ray_t* grade_general(ray_t* x, int desc) {
    ray_t* c = q_list_collapse(x);
    if (!c) return ord_grade(x, desc);
    if (RAY_IS_ERR(c)) return c;
    ray_t* s = c->type == RAY_LIST ? q_str_col_of_charvs(c) : NULL;
    uint8_t d = (uint8_t)desc;
    ray_t* g;
    if (s)                        g = ray_sort_indices(&s, &d, NULL, 1, q_count(s));
    else if (c->type == RAY_LIST) g = ord_grade(x, desc);
    else if (q_type_is_table(c))  g = grade_table(c, desc);
    else                          g = desc ? ray_idesc_fn(c) : ray_iasc_fn(c);
    if (s) ray_release(s);
    ray_release(c);
    return g;
}

/* Grade a dict's VALUE vector.  An empty value list grades to an empty long
 * vector via ord_grade, so `asc 0#d` reindexes to an empty dict. */
static ray_t* dict_value_grade(ray_t* vals, int desc) {
    if (!vals) return q_err(QE_TYPE);
    /* A KEYED table's value is a table — grade its rows, not its columns (this is
     * what lets the dict law carry keyed tables: `asc kt` gathers key+value rows
     * by the grade of the value rows, per ref/asc.md's non-key-column rule). */
    if (q_type_is_table(vals))   return grade_table(vals, desc);
    if (vals->type == RAY_LIST)  return grade_general(vals, desc);
    return desc ? ray_idesc_fn(vals) : ray_iasc_fn(vals);
}

/* q `iasc`/`idesc` on a DICT — return the KEYS in ascending / descending VALUE
 * order (kdb ref/asc.md grade form: `iasc d` grades the values, indexes keys). */
static ray_t* grade_dict(ray_t* d, int desc) {
    ray_t* keys = ray_dict_keys(d);      /* borrowed */
    ray_t* vals = ray_dict_vals(d);      /* borrowed */
    if (!keys || !vals) return q_err(QE_TYPE);
    ray_t* grade = dict_value_grade(vals, desc);
    return reindex_collapse(keys, grade);             /* releases grade */
}

/* an enum grades by its symbols: anything matched by order resolves (q_enum_meet), as a table's enum key does */
static ray_t* grade_enum(ray_t* x, int desc) {
    ray_t* v = grade_key(x);
    if (!v || RAY_IS_ERR(v)) return v ? v : q_err(QE_TYPE);
    ray_t* g = desc ? q_idesc_wrap(v) : q_iasc_wrap(v);
    ray_release(v);
    return g;
}

ray_t* q_iasc_wrap(ray_t* x) {
    if (x && x->type < 0 && !q_type_is_str_atom(x)) return q_err(QE_RANK);
    if (q_type_is_dict(x))         return grade_dict(x, 0);
    if (q_type_is_table(x))        return grade_table(x, 0);
    if (x && x->type == RAY_LIST)  return grade_general(x, 0);
    if (x && x->type == RAY_ENUM)  return grade_enum(x, 0);
    return ray_iasc_fn(x);
}
ray_t* q_idesc_wrap(ray_t* x) {
    if (x && x->type < 0 && !q_type_is_str_atom(x)) return q_err(QE_RANK);
    if (q_type_is_dict(x))         return grade_dict(x, 1);
    if (q_type_is_table(x))        return grade_table(x, 1);
    if (x && x->type == RAY_LIST)  return grade_general(x, 1);
    if (x && x->type == RAY_ENUM)  return grade_enum(x, 1);
    return ray_idesc_fn(x);
}

/* `.Q.c.asc` / `.Q.c.desc` — q.q's asc and desc ask for a vector sorted by value; `::` hands it back to the grade. */
static ray_t* sort_by_value(ray_t* x, bool desc) {
    ray_t* r = x && ray_is_vec(x) ? ray_sort_values(x, desc) : NULL;
    return r ? r : RAY_NULL_OBJ;
}
ray_t* q_sort_asc_values(ray_t* x)  { return sort_by_value(x, false); }
ray_t* q_sort_desc_values(ray_t* x) { return sort_by_value(x, true); }

/* q `x xbar y` is `x*y div x`, a timespan bucket counting as its long: xbar.md:115-134 is the div.md grid composed
 * with multiply.md's, and its errors and nulls are theirs.  The family lift hands it atoms; q_vecop hands it a vector
 * pair, whose steps ride q_vecop's div and * lanes, and NULL means a lane declined it (the lift keeps the pair). */
ray_t* q_xbar_wrap(ray_t* bucket, ray_t* col) {
    int vec = ray_is_vec(bucket) || ray_is_vec(col);
    int span = bucket->type == -RAY_TIMESPAN || bucket->type == RAY_TIMESPAN;
    ray_t* b = span ? q_dollar_cast(RAY_I64, bucket) : (ray_retain(bucket), bucket);
    if (RAY_IS_ERR(b)) {
        if (!vec) return b;
        ray_error_free(b);
        return NULL;
    }
    ray_t* d = vec ? q_vecop_binary(ray_idiv_fn, col, b) : ray_idiv_fn(col, b);
    ray_t* r = !d || RAY_IS_ERR(d) ? d : vec ? q_vecop_binary(ray_mul_fn, b, d) : ray_mul_fn(b, d);
    if (r != d) ray_release(d);
    ray_release(b);
    return r;
}

