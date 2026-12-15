// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* ops/q_setops.c — q `distinct` `union` `inter` `except` `cross`.  `except`/`inter` are `x where [not] x in y`
 * (ref/except.md:30, ref/inter.md:18) and `union` is `distinct x,y`, so the set ops own no membership law: the type,
 * rank, null and index laws arrive from Find and the group core.  Table arms compose the family's row primitives;
 * dict/keyed operands stay 'nyi — an error beats a wrong answer. */
#define _POSIX_C_SOURCE 200809L
#include "qlang/q_count.h"
#include "qlang/q_registry_internal.h"
#include "qlang/base/q_err.h"
#include "qlang/base/q_type.h"
#include "qlang/ops/q_table.h"
#include "qlang/ops/q_index.h" /* q_index_at — the gather */
#include "qlang/eval/q_eval.h"  /* q_eval_apply_value — `not` through the registry */
#include "ops/ops.h"         /* agg_group_keys_direct — distinct of a small range */
#include "ops/idxop.h"       /* the key-set fronts: distinct/group read the attribute index */
#include "table/sym.h"       /* ray_read_sym */
#include <stdlib.h>
#include <string.h>

/* q `distinct t` — FIRST-OCCURRENCE row dedup.  The base DAG table-distinct
 * (ray_table_distinct_fn) sorts, so it is NOT reused — the same reason the q
 * vector distinct is a wrapper. */
static ray_t* table_distinct(ray_t* t) {
    int64_t nr = q_count(t);
    int64_t* gid = malloc(sizeof(int64_t) * (size_t)(nr > 0 ? nr : 1));
    int64_t* rep = malloc(sizeof(int64_t) * (size_t)(nr > 0 ? nr : 1));
    if (!gid || !rep) { free(gid); free(rep); return q_err(QE_WSFULL); }
    int64_t ng = q_table_row_groups(t, ray_table_ncols(t), gid, rep);
    ray_t* out = ng < 0 ? q_err(QE_WSFULL) : qj_table_gather_idx(t, rep, ng);
    free(gid); free(rep);
    return out;
}

/* `x where [not] x in y` (ref/except.md:30, ref/inter.md:18), a table's rows included.  `in` and `not` go through
 * the registry door so an enum operand meets the same arm the q expression does.  Borrowed in, owned out. */
static ray_t* setop_compose(ray_t* x, ray_t* y, int negate) {
    ray_t* av[2] = { x, y };
    ray_t* f = q_registry_lookup_name("in", 2, Q_DYADIC);  /* borrowed */
    ray_t* m = f ? q_eval_apply_value(f, av, 2) : NULL;
    if (!m || RAY_IS_ERR(m)) return m ? m : q_err(QE_TYPE);
    if (negate) {
        f = q_registry_lookup_name("not", 3, Q_MONADIC);
        ray_t* nm = f ? q_eval_apply_value(f, &m, 1) : NULL;
        ray_release(m);
        if (!nm || RAY_IS_ERR(nm)) return nm ? nm : q_err(QE_TYPE);
        m = nm;
    }
    ray_t* w = q_where_wrap(m);
    ray_release(m);
    if (!w || RAY_IS_ERR(w)) return w ? w : q_err(QE_TYPE);
    ray_t* r = q_typed_empty_like(q_index_at(x, &w, 1), x);
    ray_release(w);
    return r ? r : q_err(QE_TYPE);
}

/* q `x except y` (ref/except.md); a dict, or a table against a non-table, is a deferred cell. */
ray_t* q_except_wrap(ray_t* x, ray_t* y) {
    if (!x || !y) return q_err(QE_TYPE);
    if (q_type_is_dict(x) || q_type_is_dict(y) || q_type_is_table(x) != q_type_is_table(y))
        return q_err(QE_NYI);
    return setop_compose(x, y, 1);
}

/* Item i equals item i-1 under the group kernel's key: one null bucket, -0 is 0, a non-null NaN equals nothing.
 * -1 = the pass does not apply: an uncovered type, or items out of EXACT order — an append keeps a float `s` on a
 * tolerant check, so `(`s#1 1+1e-14),1f` is marked sorted with its two 1s apart. */
static int sorted_same(ray_t* x, int64_t i) {
    int na = ray_vec_is_null(x, i - 1), nb = ray_vec_is_null(x, i);
    if (na || nb) return nb ? (na ? 1 : -1) : 0;
    const void* d = ray_data(x);
    switch (x->type) {
        case RAY_SYM: return ray_read_sym(d, i - 1, x->type, x->attrs) == ray_read_sym(d, i, x->type, x->attrs);
        case RAY_I64: RAY_TEMPORAL64_CASES: return ((const int64_t*)d)[i - 1] == ((const int64_t*)d)[i];
        case RAY_I32: RAY_TEMPORAL32_CASES: return ((const int32_t*)d)[i - 1] == ((const int32_t*)d)[i];
        case RAY_I16: return ((const int16_t*)d)[i - 1] == ((const int16_t*)d)[i];
        case RAY_F64: RAY_TEMPORALF_CASES: {
            double a = ((const double*)d)[i - 1], b = ((const double*)d)[i];
            return a == b ? 1 : (b < a ? -1 : 0);
        }
        case RAY_F32: {
            float a = ((const float*)d)[i - 1], b = ((const float*)d)[i];
            return a == b ? 1 : (b < a ? -1 : 0);
        }
        case RAY_GUID: return memcmp((const uint8_t*)d + (i - 1) * 16, (const uint8_t*)d + i * 16, 16) == 0;
        case RAY_BOOL: RAY_BYTE_CASES: return ((const uint8_t*)d)[i - 1] == ((const uint8_t*)d)[i];
        default: return -1;
    }
}

/* The items of x at its first-occurrence rows ix (consumed), written as ray_group_fn writes its keys: null slots
 * hold the width's sentinel and a float -0 is 0, by bits since -fno-signed-zeros folds `f==0`. */
static ray_t* uniques_at(ray_t* x, ray_t* ix) {
    int64_t m = q_count(ix);
    ray_t* r = q_typed_empty_like(q_index_at(x, &ix, 1), x);
    ray_release(ix);
    if (!r || RAY_IS_ERR(r)) return r ? r : q_err(QE_TYPE);
    void* d = ray_data(r);
    bool nulls = (r->attrs & RAY_ATTR_HAS_NULLS) != 0;
    for (int64_t g = 0; g < m; g++) {
        int nul = nulls && ray_vec_is_null(r, g);
        switch (r->type) {
            case RAY_I64: RAY_TEMPORAL64_CASES: if (nul) ((int64_t*)d)[g] = NULL_I64; break;
            case RAY_I32: RAY_TEMPORAL32_CASES: if (nul) ((int32_t*)d)[g] = NULL_I32; break;
            case RAY_I16: if (nul) ((int16_t*)d)[g] = NULL_I16; break;
            case RAY_F64: RAY_TEMPORALF_CASES:
                if (nul) ((double*)d)[g] = NULL_F64;
                else if (((uint64_t*)d)[g] == UINT64_C(0x8000000000000000)) ((uint64_t*)d)[g] = 0;
                break;
            case RAY_F32:
                if (nul) ((float*)d)[g] = (float)NULL_F64;
                else if (((uint32_t*)d)[g] == UINT32_C(0x80000000)) ((uint32_t*)d)[g] = 0;
                break;
            default: break;
        }
    }
    return r;
}

/* An exactly sorted vector keeps each value in one run, so its uniques are each run's first item, still sorted (owner
 * ruling 2026-11-06).  NULL = the pass does not apply. */
static ray_t* sorted_distinct(ray_t* x) {
    int64_t n = q_count(x), m = 0;
    ray_t* ix = ray_vec_new(RAY_I64, n > 0 ? n : 1);
    if (RAY_IS_ERR(ix)) return ix;
    int64_t* p = (int64_t*)ray_data(ix);
    for (int64_t i = 0; i < n; i++) {
        int same = i == 0 ? 0 : sorted_same(x, i);
        if (same < 0) { ray_release(ix); return NULL; }
        if (!same) p[m++] = i;
    }
    ix->len = m;
    ray_t* r = uniques_at(x, ix);
    return RAY_IS_ERR(r) ? r : q_attr_stamp_trusted(r, 's');
}

/* A typed vector's uniques are its groups' first rows: the group core's direct index where it takes the list, else
 * the rows the hash build opens a key at (ray_distinct_rows_fn), which are the items self-Find answers with their
 * own row.  A non-null NaN misses itself (Find's count) and is kept. */
static ray_t* vec_distinct(ray_t* x) {
    agg_groups_t groups = { 0 };
    int direct = agg_group_keys_direct(&x, 1, q_count(x), &groups);
    if (direct < 0) return q_err(QE_WSFULL);
    if (direct) {
        ray_t* ix = ray_vec_from_raw(RAY_I64, groups.first_row, groups.ngroups);
        agg_groups_free(&groups);
        if (!ix || RAY_IS_ERR(ix)) return ix ? ix : q_err(QE_WSFULL);
        return uniques_at(x, ix);
    }
    if (ray_is_vec(x) && x->type != RAY_SYM) {
        ray_t* ix = ray_distinct_rows_fn(x);
        return RAY_IS_ERR(ix) ? ix : uniques_at(x, ix);
    }
    /* Find meets an enumeration with its symbols, and reads a symbol list's first rows off its ids */
    ray_t* f = q_search_find(x, x);
    if (!f || RAY_IS_ERR(f)) return f ? f : q_err(QE_TYPE);
    f = ray_cow(f);
    if (!f || RAY_IS_ERR(f)) return f ? f : q_err(QE_WSFULL);
    int64_t n = q_count(x), m = 0;
    int64_t* p = (int64_t*)ray_data(f);
    for (int64_t i = 0; i < n; i++)
        if (p[i] >= i) p[m++] = i;
    f->len = m;
    return uniques_at(x, f);
}

/* The uniques are the items a self-Find answers with their own index, one hashed pass, under q_match_item, whose
 * exact floats make it an equivalence; a short list scans its uniques so far. */
ray_t* q_setops_uniques(ray_t* x, int64_t* gid) {
    int64_t n = q_count(x);
    ray_t* f = n > FIND_SCAN_NEEDLES && !q_list_has_hole(x) ? ray_find_rows_fn(&x, &x, 1, n, q_match_item) : NULL;
    if (f && RAY_IS_ERR(f)) return f;
    const int64_t* fd = f ? (const int64_t*)ray_data(f) : NULL;
    ray_t* out = ray_list_new(n > 0 ? n : 1);
    for (int64_t i = 0; i < n && !RAY_IS_ERR(out); i++) {
        int64_t m = q_count(out), j = 0;
        if (fd && fd[i] != i) { gid[i] = gid[fd[i]]; continue; }
        ray_t* e = q_join_item(x, i);
        if (!e || RAY_IS_ERR(e)) { ray_release(out); out = e ? e : q_err(QE_TYPE); break; }
        ray_t** oe = (ray_t**)ray_data(out);
        while (!fd && j < m && !q_match_item(oe[j], e)) j++;
        gid[i] = fd ? m : j;
        if (fd || j == m) out = ray_list_append(out, e);
        ray_release(e);
    }
    if (f) ray_release(f);
    return out;
}

/* q `distinct x` / monadic `?` — unique items in FIRST-OCCURRENCE order
 * (kdb), item equality being `~` without its tolerance (distinct.md:32): type-strict, nulls equal.
 * A TYPED VECTOR's items share one type, so `~` and Find's atom equality
 * cannot disagree: its uniques are vec_distinct's, the keys of its grouping.
 * A LIST is not safe there — the base kernel equates `1` with `1f`,
 * `0n` with `0N`; `~` does not — so its uniques are q_setops_uniques'.  rayfall's own
 * ray_distinct_fn is no use either: it SORTS.  String operands are a deferred
 * cell (string model); atoms are kdb 'type.
 * An ATTRIBUTED vector reads its index (set-attribute.md:128): `u#` is a copy
 * without the marker (distinct.md:15 — the result carries no attribute), `g#`/`p#`
 * gather the key set, `s#` takes one adjacent pass and keeps `s`; a null-bearing column keeps the scan. */
ray_t* q_distinct_wrap(ray_t* x) {
    if (!x) return q_err(QE_TYPE);
    if (x->type == RAY_TABLE) return table_distinct(x);   /* row dedup */
    if (x->type == -RAY_STR)
        return q_err(QE_NYI);
    if (ray_is_vec(x) || x->type == RAY_ENUM) {
        if (ray_index_has(x) && q_attr_letter(x) == 'u' && !(x->attrs & RAY_ATTR_HAS_NULLS) &&
            ray_index_payload(x->index)->built_for_len == q_count(x))
            return ray_attr_drop_fn(x);
        int sorted = q_attr_letter(x) == 's';
        if (sorted) {
            ray_t* sd = sorted_distinct(x);
            if (sd) return sd;
        }
        ray_t* ik = q_attr_index_keys(x, NULL);
        if (ik) return ik;
        /* sorted_distinct declined, so the s may have outlived an inexact order (a float append's tolerance),
         * which a sorted search would trust: Find reads the list without the letter */
        ray_t* plain = sorted ? ray_attr_drop_fn(x) : x;
        if (!plain || RAY_IS_ERR(plain)) return plain ? plain : q_err(QE_WSFULL);
        ray_t* k = vec_distinct(plain);
        if (sorted) ray_release(plain);
        return sorted && !RAY_IS_ERR(k) ? q_attr_stamp_trusted(k, 's') : k;   /* first occurrences of an `s` list keep its order */
    }
    if (x->type != RAY_LIST)
        return q_err(QE_TYPE);
    ray_t* ik = q_attr_index_keys(x, NULL);
    if (ik) return ik;
    int64_t n = q_count(x);
    int64_t* gid = malloc(sizeof(int64_t) * (size_t)(n > 0 ? n : 1));
    if (!gid) return q_err(QE_WSFULL);
    ray_t* out = q_setops_uniques(x, gid);
    free(gid);
    if (RAY_IS_ERR(out)) return out;
    ray_t* c = q_list_collapse(out);
    ray_release(out);
    return c;
}

/* q `x union y` — literally `distinct x,y` (ref/union.md), composed from THE two
 * q wrappers so it owns no set logic: join carries the mixed-list law
 * (ref/join.md:33), distinct the first-occurrence order rayfall's ray_union_fn
 * lacks (it keeps x-duplicates).  Whatever either wrapper defers, union defers. */
ray_t* q_union_wrap(ray_t* x, ray_t* y) {
    if (!x || !y) return q_err(QE_TYPE);
    /* keyed tables / dicts are deferred cells (mirror of the inter guard). */
    if (x->type == RAY_DICT || y->type == RAY_DICT)
        return q_err(QE_NYI);
    ray_t* j = q_join_wrap(x, y);
    if (!j || RAY_IS_ERR(j)) return j;
    ray_t* r = q_distinct_wrap(j);
    ray_release(j);
    return r;
}

/* q `x inter y` (ref/inter.md); two dicts answer their common VALUES as a list, so the dict arm recurses on them. */
ray_t* q_inter_wrap(ray_t* x, ray_t* y) {
    if (!x || !y) return q_err(QE_TYPE);
    if (q_type_is_plain_dict(x) && q_type_is_plain_dict(y))
        return q_inter_wrap(ray_dict_vals(x), ray_dict_vals(y));
    if (q_type_is_dict(x) || q_type_is_dict(y) || q_type_is_table(x) != q_type_is_table(y))
        return q_err(QE_NYI);
    return setop_compose(x, y, 0);
}

/* q `x cross y` — Cartesian product, `{raze x,/:\:y}` (ref/cross.md): for
 * each item a of x (in order), for each item b of y, the JOIN `a,b`.
 * Composes existing primitives (ray_at_fn item access + q join == rayfall
 * concat) — rayfall has no cartesian primitive.  Atom operands behave as
 * one-item lists (each-left/right over an atom).  Deferred cells ('nyi,
 * never a wrong answer): string operands (kdb iterates a string's CHARS;
 * peachq strings are -RAY_STR atoms — string model) and dict/table cross
 * (kdb cross-joins tables). */
ray_t* q_cross_wrap(ray_t* x, ray_t* y) {
    if (!x || !y) return q_err(QE_TYPE);
    if (x->type == RAY_DICT || y->type == RAY_DICT)
        return q_err(QE_NYI);
    /* table cross table: the cartesian-product table (ref/cross.md) */
    if (x->type == RAY_TABLE && y->type == RAY_TABLE) {
        for (int64_t c = 0; c < ray_table_ncols(y); c++)
            if (ray_table_get_col(x, ray_table_col_name(y, c)))
                return q_err(QE_TYPE);
        int64_t nxr = q_count(x), nyr = q_count(y);
        int64_t n = nxr * nyr;
        int64_t* xi = (int64_t*)malloc((size_t)(n > 0 ? n : 1) * sizeof(int64_t));
        int64_t* yi = (int64_t*)malloc((size_t)(n > 0 ? n : 1) * sizeof(int64_t));
        if (!xi || !yi) { free(xi); free(yi); return q_err(QE_WSFULL); }
        for (int64_t i = 0; i < n; i++) { xi[i] = i / nyr; yi[i] = i % nyr; }
        ray_t* xt = qj_table_gather_idx(x, xi, n);
        free(xi);
        if (!xt || RAY_IS_ERR(xt)) { free(yi); return xt ? xt : q_err(QE_TYPE); }
        ray_t* yt = qj_table_gather_idx(y, yi, n);
        free(yi);
        if (!yt || RAY_IS_ERR(yt)) { ray_release(xt); return yt ? yt : q_err(QE_TYPE); }
        for (int64_t c = 0; c < ray_table_ncols(yt); c++) {
            ray_t* col = ray_table_get_col_idx(yt, c);     /* borrowed */
            xt = ray_table_add_col(xt, ray_table_col_name(yt, c), col);
            if (RAY_IS_ERR(xt)) { ray_release(yt); return xt; }
        }
        ray_release(yt);
        return xt;
    }
    if (x->type == RAY_TABLE || y->type == RAY_TABLE)
        return q_err(QE_TYPE);
    /* strings iterate their CHARS; atoms act as 1-item lists (q_join_gen_*) */
    int64_t nx = q_join_gen_len(x), ny = q_join_gen_len(y);
    if (nx < 0 || ny < 0)
        return q_err(QE_TYPE);
    ray_t* out = ray_list_new(nx * ny > 0 ? nx * ny : 1);
    if (RAY_IS_ERR(out)) return out;
    for (int64_t i = 0; i < nx; i++) {
        ray_t* a = q_join_gen_item(x, i);
        if (!a || RAY_IS_ERR(a)) { ray_release(out); return a ? a : q_err(QE_TYPE); }
        for (int64_t j = 0; j < ny; j++) {
            ray_t* b = q_join_gen_item(y, j);
            if (!b || RAY_IS_ERR(b)) { ray_release(a); ray_release(out); return b ? b : q_err(QE_TYPE); }
            /* pair items joined with q `,` (boxed fallback for mixed types) */
            ray_t* p = q_join_wrap(a, b);
            ray_release(b);
            if (!p || RAY_IS_ERR(p)) { ray_release(a); ray_release(out); return p ? p : q_err(QE_TYPE); }
            out = ray_list_append(out, p);
            ray_release(p);
            if (RAY_IS_ERR(out)) { ray_release(a); return out; }
        }
        ray_release(a);
    }
    ray_t* c = q_list_collapse(out);
    ray_release(out);
    return c;
}
