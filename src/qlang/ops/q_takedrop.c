// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* ops/q_takedrop.c — `#` and `_`: take, reshape, drop, cut, rotate.  One arm per
 * section of ref/take.md / ref/drop.md / ref/cut.md ("count x gives the number
 * of dimensions"); every arm GENERATES INDICES and lets q_index gather. */
#define _POSIX_C_SOURCE 200809L
#include "qlang/q_count.h"
#include "qlang/q_registry_internal.h" /* the split's shared surface — brings qlang/q_registry.h + qlang/q_ops.h */
#include "qlang/base/q_err.h"
#include "qlang/base/q_type.h"
#include "lang/eval.h"     /* ray_take_fn — see take_kernel */
#include "lang/internal.h" /* ray_enlist_fn — reshape's atom arm */
#include "qlang/ops/q_index.h"
#include "qlang/eval/q_funsql.h" /* the entries-axis selection home */
#include "qlang/eval/q_eval.h"   /* q_eval_apply_is_fn */
#include <stdint.h>
#include <stdlib.h>

static int64_t len_of(ray_t* x) {          /* -1 = atom or uncountable */
    return (x && !ray_is_atom(x)) ? q_count(x) : -1;
}

/* y[start .. start+w) through the index home; `recycle` wraps modulo total
 * (ref/take.md "circular").  An empty slice keeps y's element type. */
static ray_t* slice_at(ray_t* y, int64_t start, int64_t w, int64_t total,
                       int recycle) {
    if (w < 0) w = 0;
    ray_t* idx = ray_vec_new(RAY_I64, w > 0 ? w : 1);
    if (RAY_IS_ERR(idx)) return idx;
    idx->len = w;
    int64_t* p = (int64_t*)ray_data(idx);
    for (int64_t i = 0; i < w; i++)
        p[i] = recycle ? (start + i) % total : start + i;
    ray_t* r = q_typed_empty_like(q_index_at(y, &idx, 1), y);
    ray_release(idx);
    return r ? r : q_err(QE_TYPE);
}

/* `n#y` is a contiguous or CYCLIC run — a COPY, not a selection: gathering |n|
 * materialised indices would cost a million i64s for `1000000#v`, so the plain
 * shapes ride the engine kernel; only reference-carrying shapes (enum/link
 * columns, tables holding them) pay the index walk, via the enum home.  Also
 * the BOOLEAN count q_type_strict_i64 refuses (phrases). */
static ray_t* take_kernel(ray_t* y, ray_t* n) {
    if (q_type_is_dict(y)) {   /* (n#key y)!n#value y: an enum key or key column must reach the enum home on its own */
        ray_t* k = take_kernel(ray_dict_keys(y), n);
        if (RAY_IS_ERR(k)) return k;
        ray_t* v = take_kernel(ray_dict_vals(y), n);
        if (RAY_IS_ERR(v)) { ray_release(k); return v; }
        return ray_dict_new(k, v);
    }
    ray_t* ref = q_enum_take(y, n);   /* reference-carrying shapes (enum home) */
    if (ref) return ref;
    ray_t* r = ray_take_fn(y, n);
    return r ? r : q_err(QE_TYPE);
}

static ray_t* take_run(ray_t* y, int64_t n) {
    int64_t cnt = len_of(y);
    if (cnt >= 0 && (n == cnt || (n == -cnt && cnt > 0))) {
        ray_t* nil = NULL;        /* `y[::]` — all of y, no index materialised */
        return q_index_at(y, &nil, 1);
    }
    if (cnt == 0 && n != NULL_I64 && !q_type_is_keyed(y))   /* every index is out of range: y's own nulls (wp/iterators/index.md:457) */
        return slice_at(y, 0, n < 0 ? -n : n, 0, 0);
    ray_t* nv = ray_i64(n);
    if (RAY_IS_ERR(nv)) return nv;
    ray_t* r = take_kernel(y, nv);
    ray_release(nv);
    return r;
}

static ray_t* push(ray_t* out, ray_t* s) {   /* consumes both on failure */
    if (!s || RAY_IS_ERR(s)) { ray_release(out); return s ? s : q_err(QE_TYPE); }
    out = ray_list_append(out, s);
    ray_release(s);
    return out;
}

/* nested index of a RECYCLING reshape; `*k` = the running source position */
static ray_t* reshape_rec(ray_t* y, const int64_t* d, int64_t r, int64_t total,
                          int64_t* k) {
    if (r == 1) {
        ray_t* row = slice_at(y, *k, d[0], total, 1);
        *k += d[0];
        return row;
    }
    ray_t* out = ray_list_new(d[0] > 0 ? d[0] : 1);
    if (RAY_IS_ERR(out)) return out;
    for (int64_t i = 0; i < d[0] && !RAY_IS_ERR(out); i++)
        out = push(out, reshape_rec(y, d + 1, r - 1, total, k));
    return out;
}

/* rank-2 null dimensions (ref/take.md "Changes since V3.3"): `0N n` chunks by n
 * ragged; `n 0N` is BALANCED — the LAST (total mod n) rows one longer */
static ray_t* reshape_split(ray_t* y, int64_t rows, int64_t cols, int64_t total,
                            int balanced) {
    int64_t base = balanced ? (rows ? total / rows : 0) : cols;
    int64_t big  = balanced ? (rows ? total % rows : 0) : 0;
    ray_t* out = ray_list_new(rows > 0 ? rows : 1);
    if (RAY_IS_ERR(out)) return out;
    for (int64_t i = 0, k = 0; i < rows && !RAY_IS_ERR(out); i++) {
        int64_t w = base + (balanced && i >= rows - big ? 1 : 0);
        if (!balanced && k + w > total) w = total - k;
        out = push(out, slice_at(y, k, w, total, 0));
        k += w;
    }
    return out;
}

static ray_t* reshape_law(ray_t* y, const int64_t* d, int64_t r) {
    int64_t total = len_of(y);
    if (total < 0) return q_err(QE_TYPE);
    if (r > 2) {
        /* V3.4: above rank 2, no null, no negative, and a zero only in the
         * innermost dimension (ref/take.md) */
        for (int64_t i = 0; i < r; i++)
            if (d[i] == NULL_I64 || d[i] < 0 || (d[i] == 0 && i != r - 1))
                return q_err(QE_DOMAIN);
    } else {
        if (d[0] == NULL_I64 && d[1] == NULL_I64) return q_err(QE_DOMAIN);
        if (d[0] == NULL_I64) {
            if (d[1] <= 0) return q_err(QE_LENGTH);
            return reshape_split(y, (total + d[1] - 1) / d[1], d[1], total, 0);
        }
        if (d[1] == NULL_I64) {
            if (d[0] < 0) return q_err(QE_LENGTH);
            return reshape_split(y, d[0], 0, total, 1);
        }
        if (d[0] < 0 || d[1] < 0) return q_err(QE_LENGTH);
    }
    int64_t prod = 1;
    for (int64_t i = 0; i < r; i++) prod *= d[i];
    if (prod > 0 && total <= 0) {
        ray_t* proto = take_run(y, 1);   /* an empty fills with its prototype, as n#y does: `1 2#0#0` is ,0N 0N */
        if (!RAY_IS_ERR(proto) && len_of(proto) <= 0) { ray_release(proto); return q_err(QE_LENGTH); }
        ray_t* res = RAY_IS_ERR(proto) ? proto : reshape_law(proto, d, r);
        if (!RAY_IS_ERR(proto)) ray_release(proto);
        return res;
    }
    int64_t k = 0;
    return reshape_rec(y, d, r, total, &k);
}

static ray_t* reshape(ray_t* shape, ray_t* y) {
    int64_t r = q_count(shape);
    int64_t sbuf[8];
    int64_t* d = (r <= 8) ? sbuf : malloc((size_t)r * sizeof(int64_t));
    if (!d) return q_err(QE_WSFULL);
    for (int64_t i = 0; i < r; i++) d[i] = q_type_ivec_get(shape, i);
    ray_t* enl = (y && ray_is_atom(y)) ? q_enlist_wrap(&y, 1) : NULL;
    ray_t* res = (enl && RAY_IS_ERR(enl)) ? enl
                                          : reshape_law(enl ? enl : y, d, r);
    if (enl && !RAY_IS_ERR(enl)) ray_release(enl);
    if (d != sbuf) free(d);
    return res;
}

/* int-VECTOR x: y sliced at the cut positions — index ranges, so a TABLE cuts
 * like a list (ref/cut.md) */
static ray_t* cut_at(ray_t* pos, ray_t* y) {
    if (!y || (!ray_is_vec(y) && !q_type_is_iter(y)))
        return q_err(QE_TYPE);
    int64_t len = len_of(y), np = q_count(pos);
    if (len < 0) return q_err(QE_TYPE);
    ray_t* out = ray_list_new(np > 0 ? np : 1);
    if (RAY_IS_ERR(out)) return out;
    int64_t prev = 0;
    for (int64_t i = 0; i < np && !RAY_IS_ERR(out); i++) {
        int64_t p = q_type_ivec_get(pos, i);
        int64_t nxt = (i + 1 < np) ? q_type_ivec_get(pos, i + 1) : len;
        if (p < 0 || p > len || nxt < p || nxt > len || (i > 0 && p < prev)) {
            ray_release(out);
            return q_err(QE_DOMAIN);
        }
        prev = p;
        out = push(out, slice_at(y, p, nxt - p, len, 0));
    }
    return out;
}

/* kdb unifies a homogeneous take-of-mixed result to a typed vector (`~` is
 * type-strict per ref/match.md, yet misc/aoc/2016/day17.q's `3 3 in 2#'q`
 * terminates — so 2#(3;3;"s") must be 7h, not 0h); drop too (owner ruling 2026-09-14) */
static ray_t* take_unify(ray_t* r) {
    if (!r || RAY_IS_ERR(r) || r->type != RAY_LIST) return r;
    ray_t* c = q_list_collapse(r);
    ray_release(r);
    return c;
}

/* an int (or bool) atom counts; any other x is the kernel's to refuse */
static ray_t* count_take(ray_t* x, ray_t* y) {
    int64_t n;
    return take_unify(q_type_count_i64(x, &n) ? take_run(y, n) : take_kernel(y, x));
}

/* ref/take.md "Atom or list": an int atom counts, an int vector shapes */
static ray_t* list_take(ray_t* x, ray_t* y) {
    /* the parse tree of `update `g#c from t` carries the ENLISTED sym ((#;,`g;`c)),
     * and kx still applies the attribute when the target is a plain vector — the
     * functional-qsql attr idiom. */
    if (x->type == RAY_SYM && q_count(x) == 1 && (ray_is_vec(y) || y->type == RAY_ENUM || y->type == RAY_LIST)) {
        ray_t* nm = ray_sym_str(ray_vec_get_sym_id(x, 0));       /* borrowed */
        size_t nl = nm ? ray_str_len(nm) : (size_t)-1;
        if (nl == 0 || (nl == 1 && strchr("supg", ray_str_ptr(nm)[0]))) {
            ray_t* a = ray_sym(ray_vec_get_sym_id(x, 0));
            ray_t* r = q_attr_set_dispatch(a, y);
            ray_release(a);
            return r;
        }
    }
    /* enlisted before the gather: `::` and a function (`3#{x}`) have no element lane, an enum atom keeps its domain */
    if (RAY_IS_NULL(y) || q_eval_apply_is_fn(y) || y->type == -RAY_ENUM) {
        ray_t* e = q_enlist_wrap(&y, 1);
        if (!e || RAY_IS_ERR(e)) return e ? e : q_err(QE_TYPE);
        ray_t* r = q_take_wrap(x, e);
        ray_release(e);
        return r;
    }
    int64_t n;
    if (q_type_is_int_vec(x)) {               /* a shape is long or int; its count is the rank (IsItQ 90_enumerated) */
        if (x->type == RAY_I16) return q_err(QE_TYPE);
        if (q_count(x) >= 2) return reshape(x, y);
        if (q_count(x) == 0 && ray_is_atom(y)) { ray_retain(y); return y; }
        if (q_count(x) == 1) {                /* V3.4: a rank-1 shape is n#y */
            ray_t* n1 = q_index_elem_at(x, 0);
            ray_t* r = !n1 || RAY_IS_ERR(n1) ? n1 : q_take_wrap(n1, y);
            if (n1 && !RAY_IS_ERR(n1)) ray_release(n1);
            return r;
        }
    }
    if (!q_type_count_i64(x, &n))
        return ray_is_atom(x) ? q_err(QE_TYPE) : take_unify(take_kernel(y, x));
    /* take from an empty GENERAL list fills with its prototype — the empty
     * list itself: `flip (5#.Q.res)!(5#())` must be a 0-row table
     * (ref/dotq.md:1311); a typed empty list fills with its nulls (take_run). */
    if (y->type == RAY_LIST && q_count(y) == 0 && n != 0 && n != NULL_I64) {
        int64_t k = n < 0 ? -n : n;
        ray_t* out = ray_list_new(k);
        if (RAY_IS_ERR(out)) return out;
        for (int64_t i = 0; i < k && !RAY_IS_ERR(out); i++) {
            ray_t* e = ray_list_new(1);
            if (RAY_IS_ERR(e)) { ray_release(out); return e; }
            out = ray_list_append(out, e);
            ray_release(e);
        }
        return out;
    }
    return take_unify(take_run(y, n));
}

enum { COUNT_DROP, COUNT_TAKE, ITEM_INDEX };

/* the error a count-lane atom (bool or integer) earns: null or temporal is 'type, a ±0W take 'limit; an item index
 * is a long or an int, its null and 0W tolerated (IsItQ 90_enumerated); NULL lets the verb's arms dispatch */
static ray_t* count_error(ray_t* x, int role) {
    int64_t n;
    if (!q_type_count_i64(x, &n)) return NULL;
    if (role == ITEM_INDEX) return x->type == -RAY_I64 || x->type == -RAY_I32 ? NULL : q_err(QE_TYPE);
    if (RAY_ATOM_IS_NULL(x) || is_temporal(x)) return q_err(QE_TYPE);
    return role == COUNT_TAKE && (n == INT64_MAX || n == -INT64_MAX) ? q_err(QE_LIMIT) : NULL;
}

/* q `x # y` — Take (ref/take.md): the kind of y picks the section, then the kind of x; borrows both args */
ray_t* q_take_wrap(ray_t* x, ray_t* y) {
    int64_t n;
    if (q_attr_set_admits(x, y)) return q_attr_set_dispatch(x, y);   /* `s#v — set attribute */
    if (!x || !y) return q_err(QE_TYPE);
    ray_t* bad = count_error(x, COUNT_TAKE);
    if (bad) return bad;
    if (q_type_is_plain_dict(y))                                       /* any list names keys: x!y x */
        return q_type_strict_i64(x, &n) ? count_take(x, y) : q_funsql_entries_take(x, y);
    if (!q_type_is_keyed(y) && !q_type_is_table(y)) return list_take(x, y);
    if (ray_is_atom(x)) return count_take(x, y);                       /* rows */
    if (q_type_is_keyed(y)) return q_type_is_table(x) ? q_funsql_entries_take(x, y) : q_err(QE_TYPE);
    if (q_type_is_int_vec(x)) return list_take(x, y);                  /* a table is a list of rows: shape */
    return x->type == RAY_SYM ? q_funsql_entries_take(x, y) : q_err(QE_TYPE);   /* columns */
}

/* q `x _ y` — Drop (ref/drop.md); borrows both args */
ray_t* q_drop_wrap(ray_t* x, ray_t* y) {
    ray_t* bad = count_error(x, COUNT_DROP);
    if (bad) return bad;
    if (y && q_type_is_plain_dict(y)) {
        int64_t cnt;
        if (q_type_strict_i64(x, &cnt)) {     /* n _ d ≡ (n _ key d)!(n _ value d) */
            ray_t* nk = q_drop_wrap(x, ray_dict_keys(y));
            if (!nk || RAY_IS_ERR(nk)) return nk ? nk : q_err(QE_TYPE);
            ray_t* nv = q_drop_wrap(x, ray_dict_vals(y));
            if (!nv || RAY_IS_ERR(nv)) { ray_release(nk); return nv ? nv : q_err(QE_TYPE); }
            nv = q_typed_empty_like(nv, ray_dict_vals(y));   /* dropping every entry keeps the value type */
            return ray_dict_new(nk, nv);
        }
        return q_funsql_dict_drop_keys(x, y);
    }
    if (x && q_type_is_plain_dict(x)) {       /* dict LEFT drops an atom key only */
        if (!y || !ray_is_atom(y)) return q_err(QE_TYPE);
        return q_funsql_dict_drop_keys(y, x);
    }
    if (x && y && q_type_is_keyed(x))     /* kt _ k: the entries law, the key found by Find (ref/drop.md:54) */
        return q_funsql_entries_drop(y, x);
    if (x && y && !ray_is_atom(x) && (q_type_is_keyed(y) || (x->type == RAY_SYM && q_type_is_table(y))))
        return q_funsql_entries_drop(x, y);   /* keyed tables + table columns */
    int64_t i;                                /* an enum index is its position (ref/enumerate.md:32) */
    int at = y && y->type == -RAY_ENUM ? (i = y->i64, 1) : q_type_strict_i64(y, &i);
    if (x && (ray_is_vec(x) || q_type_is_iter(x)) && at) {   /* x _ i — delete item i; a table's are its rows */
        if ((bad = count_error(y, ITEM_INDEX))) return bad;
        int64_t len = q_count(x);
        if (i < 0 || i >= len) { ray_retain(x); return x; }   /* Drop is tolerant */
        ray_t* idx = ray_vec_new(RAY_I64, len > 1 ? len - 1 : 1);
        if (RAY_IS_ERR(idx)) return idx;
        idx->len = len - 1;
        int64_t* p = (int64_t*)ray_data(idx);
        for (int64_t j = 0, c = 0; j < len; j++)
            if (j != i) p[c++] = j;
        ray_t* r = q_typed_empty_like(q_index_at(x, &idx, 1), x);
        ray_release(idx);
        return r ? r : q_err(QE_TYPE);
    }
    if (q_type_is_int_vec(x)) return cut_at(x, y);
    int64_t k;
    if (!q_type_count_i64(x, &k)) return q_err(QE_TYPE);
    int64_t cnt = len_of(y);
    if (cnt < 0) return q_err(QE_TYPE);
    /* drop IS a take of what is left; the clamp is REQUIRED — drop is tolerant
     * past the ends where take wraps round (`5_0 1 2`) */
    int64_t keep = cnt - (k < 0 ? -k : k);
    if (keep < 0) keep = 0;
    return take_unify(take_run(y, k >= 0 ? -keep : keep));
}

/* q `n rotate x` — x read from item n, wrapping (ref/rotate.md) */
ray_t* q_rotate_wrap(ray_t* n, ray_t* x) {
    int64_t k, len = len_of(x);
    if (!q_type_strict_i64(n, &k) || len < 0) return q_err(QE_TYPE);
    if (RAY_ATOM_IS_NULL(n)) return q_err(QE_DOMAIN);
    if (len == 0) { ray_retain(x); return x; }
    return slice_at(x, ((k % len) + len) % len, len, len, 1);
}

ray_t* q_cut_wrap(ray_t* n, ray_t* x) {
    int64_t sz;
    if (!q_type_strict_i64(n, &sz)) return q_drop_wrap(n, x);
    if (sz <= 0) return q_err(QE_DOMAIN);
    int64_t total = len_of(x);
    if (total < 0) return q_err(QE_TYPE);
    int64_t rows = (total + sz - 1) / sz;
    ray_t* out = ray_list_new(rows > 0 ? rows : 1);
    if (RAY_IS_ERR(out)) return out;
    for (int64_t r = 0; r < rows && !RAY_IS_ERR(out); r++) {
        int64_t start = r * sz, w = (start + sz > total) ? total - start : sz;
        out = push(out, slice_at(x, start, w, total, 0));
    }
    return out;
}
