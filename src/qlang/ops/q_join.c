// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* ops/q_join.c — the q join family (feat/q-joins-rebuild): lj/ljf ij/ijf ej uj/ujf
 * pj aj-family asof wj/wj1 + keyed-table lookup
 *
 * Split from q_registry.c (2026-07-14) — pure function moves; the shared
 * internal surface lives in q_registry_internal.h.  See q_registry.h for
 * the registry contract. */
#define _POSIX_C_SOURCE 200809L
#include "qlang/q_count.h"
#include "qlang/q_registry_internal.h" /* the split's shared surface — brings qlang/q_registry.h + qlang/q_ops.h */
#include "qlang/base/q_err.h"
#include "qlang/ops/q_table.h" /* the shape law + append behind the row-append home */
#include "qlang/ops/q_bang.h"  /* q_bang_enkey — keyed-result construction; q_bang — a table reference read as a dict */
#include "qlang/ops/q_dollar.h" /* q_dollar_cast — Append's int/long pair cast to the vector's type */
#include "qlang/ops/q_index.h" /* q_index_grow* — a parked vector grows where it stands; q_index_rank — the `,:` rank rule */
#include "qlang/eval/q_eval.h" /* q_eval_apply_value — pj rides q's own `+`; q_eval_apply_call_name/_concrete — .Q.i.wj; _offers/_gives — x offered to Join */
#include "qlang/q_builtins.h"    /* q_builtins_type_num — the time columns' and an extreme's column's q types */
#include "lang/internal.h" /* ray_left_join_fn, ray_window_join*_fn, ray_asof_rows, ray_concat_fn, ray_vec_set_null */
#include "vec/vec.h"
#include "table/sym.h"     /* ray_sym_intern_runtime, RAY_SYM_W64 */
#include <stdio.h>         /* snprintf */
#include <string.h>        /* strlen, strcmp */
#include <stdlib.h>        /* malloc/free, qsort */

/* ===== q join family (feat/q-joins-rebuild) =================================
 * lj/ljf, ij/ijf, ej, uj/ujf, pj, aj/aj0/ajf/ajf0, asof, wj/wj1 — ported from
 * PR #56's q_join.c (algorithms twice-reviewed there; the parallel-file
 * placement was the failure mode).  THE core rule: the hash/asof MATCHING is
 * ALWAYS the engine's (ray_left_join_fn / ray_asof_rows / window-join,
 * src/ops/join.c machinery) or row Find's (qj_find_pairs: a nested key, which
 * that hash reads by its pointer, and the typed keys of qj_keys_find_lane);
 * this section only prepares key tables (rowid-augmented for the hash
 * joins), reorders the engine's match relation to kdb row order, and
 * assembles result columns by vector gather.  Keyed-table primitives are the
 * single-home helpers (q_type_is_keyed in ops/q_table.c, q_bang_enkey in q_bang.c,
 * q_table_flatten) — never redefined.  Refcounts: wrapper args BORROWED, results OWNED;
 * ray_list_append/ray_table_add_col RETAIN (release local after);
 * ray_table_get_col* return BORROWED columns. */

/* q-level null test for one atom cell: symbol null is the interned empty
 * symbol (id 0); strings are never null; else RAY_ATOM_IS_NULL. */
static int qj_atom_is_qnull(ray_t* a) {
    if (!a || !ray_is_atom(a)) return 0;
    if (a->type == -RAY_SYM) return a->i64 == 0;
    if (a->type == -RAY_STR) return ray_str_len(a) == 1 && ray_str_ptr(a)[0] == ' ';
    return RAY_ATOM_IS_NULL(a);
}

/* Same column-name schema, same order? */
static int qj_same_schema(ray_t* a, ray_t* b) {
    int64_t nc = ray_table_ncols(a);
    if (nc != ray_table_ncols(b)) return 0;
    for (int64_t c = 0; c < nc; c++)
        if (ray_table_col_name(a, c) != ray_table_col_name(b, c)) return 0;
    return 1;
}

/* The largest index of a gather map, INT64_MAX when it holds a miss (< 0): every index hits a column of len > it. */
static int64_t qj_idx_max(const int64_t* idx, int64_t n) {
    int64_t hi = -1;
    for (int64_t i = 0; i < n; i++) {
        if (idx[i] < 0) return INT64_MAX;
        hi = idx[i] > hi ? idx[i] : hi;
    }
    return hi;
}

/* Gather one column by an index map (idx[i] < 0 => null cell).  A char
 * column is a -RAY_STR atom (string model) — gathered char-by-char with a
 * blank for null; everything else goes through ray_at + collapse.  Owned. */
static ray_t* qj_col_gather_max(ray_t* col, const int64_t* idx, int64_t n, int64_t hi) {
    if (col && col->type == RAY_ENUM) {          /* strip -> gather -> stamp:
                                                  * the base paths are enum-blind
                                                  * and 20h must survive a
                                                  * group/distinct/merge gather */
        ray_t* p = q_enum_positions_view(col);
        if (!p || RAY_IS_ERR(p)) return p ? p : q_err(QE_OOM);
        ray_t* g = qj_col_gather_max(p, idx, n, hi);
        ray_release(p);
        return q_enum_stamp(g, q_enum_domain(col));
    }
    if (col && col->type == RAY_TABLE) return qj_table_gather_idx(col, idx, n);
    if (col && col->type == -RAY_STR) {
        const char* sp = ray_str_ptr(col);
        int64_t sl = (int64_t)ray_str_len(col);
        char stackb[1024];
        char* b = (n < (int64_t)sizeof stackb) ? stackb : malloc((size_t)n + 1);
        if (!b) return q_err(QE_WSFULL);
        if (hi < sl)
            for (int64_t i = 0; i < n; i++) b[i] = sp[idx[i]];
        else
            for (int64_t i = 0; i < n; i++) b[i] = (idx[i] < 0 || idx[i] >= sl) ? ' ' : sp[idx[i]];
        ray_t* r = ray_str(b, (size_t)n);
        if (b != stackb) free(b);
        return r;
    }
    /* Dense fast path for typed vectors: every index a hit -> ONE engine
     * gather (vectorized memcpy loops).  Any miss falls to the index home
     * below, whose null-fill is the miss law; LIST columns go there too
     * (a homogeneous result collapses after).
     * ray_gather_by_idx never mutates idx — the cast only drops the const
     * this wrapper adds. */
    if (col && ray_is_vec(col) && col->type != RAY_LIST && hi < q_count(col))
        return ray_gather_by_idx(col, (int64_t*)idx, n);
    ray_t* iv = ray_vec_new(RAY_I64, n > 0 ? n : 1);
    if (RAY_IS_ERR(iv)) return iv;
    iv->len = n;
    for (int64_t i = 0; i < n; i++) {
        ((int64_t*)ray_data(iv))[i] = (idx[i] < 0) ? 0 : idx[i];
        if (idx[i] < 0) ray_vec_set_null(iv, i, true);
    }
    /* a miss is q's: the vector's own null, a general list's shaped by its first item; base indexing answers a boxed 0N */
    int q_miss = col && (col->type == RAY_LIST || (ray_is_vec(col) && col->type != RAY_STR));
    ray_t* g = q_miss ? q_index_at(col, &iv, 1) : ray_at_fn(col, iv);
    ray_release(iv);
    if (!g || RAY_IS_ERR(g)) return g ? g : q_err(QE_TYPE);
    /* a selected general column stays general when its cells are dicts (TorQ pubsub.q:15,64,97 upserts a () after) */
    ray_t* cg = g->type == RAY_TABLE ? q_table_col_rows(g) : g->type == RAY_LIST ? q_list_collapse_atoms(g) : NULL;
    if (!cg) return g;
    ray_release(g);
    return cg;
}

static ray_t* qj_col_gather(ray_t* col, const int64_t* idx, int64_t n) {
    return qj_col_gather_max(col, idx, n, qj_idx_max(idx, n));
}

/* Gather rows of table `t` by index map (idx[i] < 0 => null row cells). */
ray_t* qj_table_gather_idx(ray_t* t, const int64_t* idx, int64_t n) {
    int64_t hi = qj_idx_max(idx, n);
    int64_t nc = ray_table_ncols(t);
    ray_t* out = ray_table_new(nc > 0 ? nc : 1);
    if (RAY_IS_ERR(out)) return out;
    for (int64_t c = 0; c < nc && !RAY_IS_ERR(out); c++) {
        ray_t* col = ray_table_get_col_idx(t, c);          /* borrowed */
        ray_t* cg = qj_col_gather_max(col, idx, n, hi);
        if (!cg || RAY_IS_ERR(cg)) { ray_release(out); return cg ? cg : q_err(QE_TYPE); }
        out = ray_table_add_col(out, ray_table_col_name(t, c), cg);
        ray_release(cg);
    }
    return out;
}

/* ---- pair-relation core (lj / ij / ej / uj / pj) ---------------------------
 * The MATCHING is the engine's hash left-join (ray_left_join_fn): both sides
 * are reduced to their key columns plus a fresh rowid column, joined, and the
 * two rowid columns read back as the match relation.  Pairs are then sorted
 * (left row asc, right row asc) because kdb pins left-row-major order with
 * right-table order within a key, while the engine's within-key order is
 * unspecified.  A miss is encoded r = -1 (engine null rowid). */

typedef struct { int64_t l, r; } qj_pair_t;

static int qj_pair_cmp(const void* a, const void* b) {
    const qj_pair_t* pa = (const qj_pair_t*)a;
    const qj_pair_t* pb = (const qj_pair_t*)b;
    if (pa->l != pb->l) return pa->l < pb->l ? -1 : 1;
    if (pa->r != pb->r) return pa->r < pb->r ? -1 : 1;
    return 0;
}

/* Collision-free temp column name: base + counter until the interned sym
 * names no column of either table. */
static int64_t qj_tmp_colname(const char* base, ray_t* t1, ray_t* t2) {
    char buf[32];
    for (int64_t k = 0;; k++) {
        snprintf(buf, sizeof buf, "%s%lld", base, (long long)k);
        int64_t id = ray_sym_intern_runtime(buf, strlen(buf));
        if (!ray_table_get_col(t1, id) && (!t2 || !ray_table_get_col(t2, id)))
            return id;
    }
}

/* 0..n-1 rowid column. */
static ray_t* qj_rowid_col(int64_t n) {
    ray_t* v = ray_vec_new(RAY_I64, n > 0 ? n : 1);
    if (RAY_IS_ERR(v)) return v;
    v->len = n;
    for (int64_t i = 0; i < n; i++) ((int64_t*)ray_data(v))[i] = i;
    return v;
}

static int qj_sym_in_list(ray_t* keys, int64_t sym_id);

/* Two symbol columns as their shared lexical ranks, `(rank u) u?/:(a;b)` over `u:distinct a,b`: the engine orders a
 * symbol by its intern id (basics/comparison.md orders it by its text).  Replaces m[]; NULL, or the owned error. */
static ray_t* qj_sym_ranks(ray_t* m[2]) {
    ray_t* j = q_join_wrap(m[0], m[1]);
    if (!j || RAY_IS_ERR(j)) return j ? j : q_err(QE_OOM);
    ray_t* u = q_distinct_wrap(j);
    ray_release(j);
    if (!u || RAY_IS_ERR(u)) return u ? u : q_err(QE_OOM);
    ray_t* g = q_iasc_wrap(u);
    ray_t* rank = g && !RAY_IS_ERR(g) ? q_iasc_wrap(g) : g;
    if (g && g != rank) ray_release(g);
    ray_t* bad = rank && !RAY_IS_ERR(rank) ? NULL : rank ? rank : q_err(QE_OOM);
    for (int i = 0; i < 2 && !bad; i++) {
        ray_t* at = q_search_find(u, m[i]);
        ray_t* r = at && !RAY_IS_ERR(at) ? q_index_at(rank, &at, 1) : at;
        if (at && at != r) ray_release(at);
        if (!r || RAY_IS_ERR(r)) { bad = r ? r : q_err(QE_OOM); break; }
        ray_release(m[i]);
        m[i] = r;
    }
    ray_release(u);
    if (rank && rank != bad) ray_release(rank);
    return bad;
}

/* The join's two inputs: the `keys` columns of x and y AS THEY MEET (q_enum_meet), re-added under the same names,
 * each with a rowid column named rid[side] (none when -1).  `ord` is the one key matched by ORDER, -1 when every
 * key is matched for equality.  keys = RAY_LIST of sym atoms (kept BOXED end-to-end: the engine unboxes itself and
 * the helpers here index ray_t** — never collapse to a sym vector).  out[] owned; NULL, or the owned error. */
static ray_t* qj_key_tables(ray_t* x, ray_t* y, ray_t* keys, int64_t ord, const int64_t rid[2], ray_t* out[2]) {
    int64_t nk = q_count(keys);
    ray_t** ke = (ray_t**)ray_data(keys);
    ray_t* t[2] = { x, y };
    ray_t* bad = NULL;
    for (int s = 0; s < 2; s++) out[s] = ray_table_new(nk + 1);
    for (int64_t i = 0; i < nk && !bad; i++) {
        ray_t* m[2] = { NULL, NULL };
        ray_t* xc = ray_table_get_col(x, ke[i]->i64);                      /* borrowed */
        ray_t* yc = ray_table_get_col(y, ke[i]->i64);
        ray_t* nm = !xc || !yc ? ray_sym_str(ke[i]->i64) : NULL;   /* borrowed */
        /* a key column a side lacks signals its name, as select does (IsItQ 08_joins.q:69 '`k*') */
        bad = nm ? q_err_name(ray_str_ptr(nm), ray_str_len(nm)) : !xc || !yc ? q_err(QE_TYPE) : q_enum_meet(xc, yc, i == ord, m);
        if (bad) break;
        /* x's key values are admitted against y's typed key column as Find admits a needle: a symbol key beside a
         * long is 'type (IsItQ 08_joins.q:111) */
        if (ray_is_vec(m[1]) && m[1]->type != RAY_STR && !q_search_admits(m[1], m[0])) bad = q_err(QE_TYPE);
        else if (i == ord && m[0]->type == RAY_SYM && m[1]->type == RAY_SYM) bad = qj_sym_ranks(m);
        for (int s = 0; s < 2; s++) {
            if (!bad && !RAY_IS_ERR(out[s])) out[s] = ray_table_add_col(out[s], ke[i]->i64, m[s]);
            ray_release(m[s]);
        }
    }
    for (int s = 0; s < 2 && !bad; s++) {
        if (RAY_IS_ERR(out[s])) { bad = out[s]; out[s] = NULL; break; }
        if (rid[s] < 0) continue;
        ray_t* r = qj_rowid_col(q_count(t[s]));
        if (RAY_IS_ERR(r)) { bad = r; break; }
        out[s] = ray_table_add_col(out[s], rid[s], r);
        ray_release(r);
        if (RAY_IS_ERR(out[s])) { bad = out[s]; out[s] = NULL; }
    }
    if (!bad) return NULL;
    for (int s = 0; s < 2; s++)
        if (out[s] && !RAY_IS_ERR(out[s])) ray_release(out[s]);
        else if (out[s]) ray_error_free(out[s]);
    return bad;
}

/* t with each `keys` column among its first `lead` read from `from` instead (both borrowed; owned), t itself where
 * none differs.  A later column of a key's name is not the key: wj appends an aggregate under its source name. */
static ray_t* qj_keys_from(ray_t* t, ray_t* from, ray_t* keys, int64_t lead) {
    int64_t nc = ray_table_ncols(t), differ = 0;
    for (int64_t c = 0; c < lead && !differ; c++) {
        int64_t nm = ray_table_col_name(t, c);
        differ = qj_sym_in_list(keys, nm) && ray_table_get_col(from, nm) != ray_table_get_col_idx(t, c);
    }
    if (!differ) { ray_retain(t); return t; }
    ray_t* out = ray_table_new(nc);
    for (int64_t c = 0; c < nc && !RAY_IS_ERR(out); c++) {
        int64_t nm = ray_table_col_name(t, c);
        ray_t* col = c < lead && qj_sym_in_list(keys, nm) ? ray_table_get_col(from, nm) : ray_table_get_col_idx(t, c);
        if (!col) { ray_release(out); return q_err(QE_TYPE); }
        out = ray_table_add_col(out, nm, col);
    }
    return out;
}

/* Typed keys row Find serves better than the hash join, each one lane on both sides: a first-match relation (one
 * probe pass, answered in row order; the two compare such cells alike, a null equal to a null only), and any
 * relation over a lane the hash join reads ONE BYTE of (join.c read_col_i64: real, datetime, guid). */
static int qj_keys_find_lane(ray_t* x, ray_t* y, ray_t* keys, int all) {
    ray_t** ke = (ray_t**)ray_data(keys);
    int narrow = 0;
    for (int64_t i = 0, nk = q_count(keys); i < nk; i++) {
        ray_t* xc = ray_table_get_col(x, ke[i]->i64);
        ray_t* yc = ray_table_get_col(y, ke[i]->i64);
        if (!xc || !yc || xc->type != yc->type) return 0;
        switch (xc->type) {
            case RAY_F32: case RAY_GUID: RAY_TEMPORALF_CASES: narrow = 1; break;
            case RAY_BOOL: RAY_BYTE_CASES: case RAY_I16: case RAY_I32: case RAY_I64: case RAY_F64: case RAY_SYM:
            RAY_TEMPORAL32_CASES: RAY_TEMPORAL64_CASES: break;
            default: return 0;
        }
    }
    return !all || narrow;
}

/* A key column that is not a typed vector: the hash join reads a nested cell by its pointer (join.c hash_row_keys). */
static int qj_keys_nested(ray_t* t, ray_t* keys) {
    ray_t** ke = (ray_t**)ray_data(keys);
    for (int64_t i = 0, nk = q_count(keys); i < nk; i++) {
        ray_t* c = ray_table_get_col(t, ke[i]->i64);
        if (c && (c->type == RAY_LIST || c->type == RAY_STR || c->type == RAY_TABLE)) return 1;
    }
    return 0;
}

/* The relation matched by row Find (`~` without tolerance): x row l's first y match is (yk?xk)[l], and `all` adds
 * the rest of its class, the y rows whose own first match (yk?yk) is the same row.  A stepped y key steps each miss
 * as a keyed table's index does (kb/temporal-data.md:62, ref/bin.md:72 "bin is the function used in aj and lj").
 * qj_join_pairs' contract. */
static int64_t qj_find_pairs(ray_t* x, ray_t* y, ray_t* keys, int all, int step, qj_pair_t** out, ray_t** err) {
    ray_t* o[4] = { NULL, NULL, NULL, NULL };                 /* xk, yk, yk?xk (its misses stepped), yk?yk */
    *err = qj_key_tables(x, y, keys, step ? q_count(keys) - 1 : -1, (int64_t[2]){ -1, -1 }, o);
    if (*err) return -1;
    o[2] = q_search_find(o[1], o[0]);
    if (step && o[2] && !RAY_IS_ERR(o[2])) o[2] = q_index_step_fill(o[1], o[2], o[0]);
    if (all && o[2] && !RAY_IS_ERR(o[2])) o[3] = q_search_find(o[1], o[1]);
    for (int i = 0; i < 4 && !*err; i++) if (o[i] && RAY_IS_ERR(o[i])) { *err = o[i]; o[i] = NULL; }
    int64_t nx = q_count(x), ny = q_count(y), np = 0;
    int64_t* lo = *err || !all ? NULL : (int64_t*)calloc((size_t)(2 * ny + 1), sizeof(int64_t));
    qj_pair_t* pairs = NULL;
    if (!*err && (!all || lo)) {
        const int64_t* fd = (const int64_t*)ray_data(o[2]);
        int64_t* mem = lo ? lo + ny + 1 : NULL;          /* each class's rows, in row order, at [lo[c], lo[c+1]) */
        if (lo) {
            const int64_t* gd = (const int64_t*)ray_data(o[3]);
            for (int64_t r = 0; r < ny; r++) lo[gd[r] + 1]++;
            for (int64_t r = 0; r < ny; r++) lo[r + 1] += lo[r];
            for (int64_t r = 0; r < ny; r++) mem[lo[gd[r]]++] = r;
            for (int64_t r = ny; r > 0; r--) lo[r] = lo[r - 1];
            lo[0] = 0;
        }
        for (int64_t l = 0; l < nx; l++) np += lo && fd[l] < ny ? lo[fd[l] + 1] - lo[fd[l]] : 1;
        pairs = (qj_pair_t*)malloc((size_t)(np > 0 ? np : 1) * sizeof(qj_pair_t));
        for (int64_t l = 0, w = 0; pairs && l < nx; l++) {
            if (!lo || fd[l] >= ny) pairs[w++] = (qj_pair_t){ l, fd[l] >= 0 && fd[l] < ny ? fd[l] : -1 };
            else for (int64_t i = lo[fd[l]]; i < lo[fd[l] + 1]; i++) pairs[w++] = (qj_pair_t){ l, mem[i] };
        }
    }
    if (!*err && !pairs) *err = q_err(QE_WSFULL);
    free(lo);
    for (int i = 0; i < 4; i++) if (o[i]) ray_release(o[i]);
    if (*err) return -1;
    *out = pairs;
    return np;
}

/* Full sorted match relation between x rows and y rows on `keys` (RAY_LIST of
 * sym atoms; columns of both); without `all` only each x row's FIRST y match is
 * promised.  Returns pair count (>=0) with *out malloc'd (caller frees), or -1
 * with *err set. */
static int64_t qj_join_pairs(ray_t* x, ray_t* y, ray_t* keys, int all,
                             qj_pair_t** out, ray_t** err) {
    *out = NULL; *err = NULL;
    if (qj_keys_nested(x, keys) || qj_keys_nested(y, keys) || qj_keys_find_lane(x, y, keys, all))
        return qj_find_pairs(x, y, keys, all, 0, out, err);
    int64_t lrid = qj_tmp_colname("qjl", x, y);
    int64_t rrid = qj_tmp_colname("qjr", x, y);
    ray_t* kt[2];
    *err = qj_key_tables(x, y, keys, -1, (int64_t[2]){ lrid, rrid }, kt);
    if (*err) return -1;
    ray_t* args[3] = { keys, kt[0], kt[1] };
    ray_t* res = ray_left_join_fn(args, 3);
    ray_release(kt[0]);
    ray_release(kt[1]);
    if (!res || RAY_IS_ERR(res)) { *err = res ? res : q_err(QE_TYPE); return -1; }
    ray_t* lc = ray_table_get_col(res, lrid);              /* borrowed */
    ray_t* rc = ray_table_get_col(res, rrid);              /* borrowed */
    if (!lc || !rc || lc->type != RAY_I64 || rc->type != RAY_I64) {
        ray_release(res);
        *err = q_err(QE_TYPE);
        return -1;
    }
    int64_t np = q_count(lc);
    qj_pair_t* pairs = (qj_pair_t*)malloc((size_t)(np > 0 ? np : 1) * sizeof(qj_pair_t));
    if (!pairs) { ray_release(res); *err = q_err(QE_WSFULL); return -1; }
    const int64_t* lv = (const int64_t*)ray_data(lc);
    const int64_t* rv = (const int64_t*)ray_data(rc);
    for (int64_t i = 0; i < np; i++) {
        pairs[i].l = lv[i];
        pairs[i].r = (rv[i] == NULL_I64) ? -1 : rv[i];
    }
    ray_release(res);
    qsort(pairs, (size_t)np, sizeof(qj_pair_t), qj_pair_cmp);
    *out = pairs;
    return np;
}

/* First-match map over sorted pairs: fmap[i] = first rrid for left row i or
 * -1.  Owned malloc'd array of nx entries (caller frees), NULL on OOM. */
static int64_t* qj_first_map(const qj_pair_t* pairs, int64_t np, int64_t nx) {
    int64_t* fmap = (int64_t*)malloc((size_t)(nx > 0 ? nx : 1) * sizeof(int64_t));
    if (!fmap) return NULL;
    for (int64_t i = 0; i < nx; i++) fmap[i] = -1;
    for (int64_t p = 0; p < np; p++)
        if (pairs[p].r >= 0 && pairs[p].l >= 0 && pairs[p].l < nx &&
            fmap[pairs[p].l] < 0)
            fmap[pairs[p].l] = pairs[p].r;
    return fmap;
}

/* TYPE-PRESERVING column fill (codex plan-review F2): result[i] = gy[i]
 * unless row i missed (map[i] < 0) or gy[i] is a q-null, else xc[i].  A pure
 * gather over concat(xc, gy) keeps the column type exact (no I64/F64
 * widening); the per-cell null test reads boxed items. */
static ray_t* qj_fill_col(ray_t* xc, ray_t* gy, const int64_t* map, int64_t nx) {
    ray_t* cat = ray_concat_fn(xc, gy);
    if (!cat || RAY_IS_ERR(cat)) return cat ? cat : q_err(QE_TYPE);
    int64_t* idx2 = (int64_t*)malloc((size_t)(nx > 0 ? nx : 1) * sizeof(int64_t));
    if (!idx2) { ray_release(cat); return q_err(QE_WSFULL); }
    for (int64_t i = 0; i < nx; i++) {
        ray_t* yi = q_join_gen_item(gy, i);
        if (!yi || RAY_IS_ERR(yi)) { free(idx2); ray_release(cat); return yi ? yi : q_err(QE_TYPE); }
        idx2[i] = map[i] < 0 || qj_atom_is_qnull(yi) ? i : nx + i;
        ray_release(yi);
    }
    ray_t* r = qj_col_gather(cat, idx2, nx);
    free(idx2);
    ray_release(cat);
    return r;
}

/* Merge one shared value column (x's cell vs the matched y cell):
 *   mode 0 (lj/ij, q3.0): matched -> y cell, nulls included; miss -> x cell
 *   mode 1 (ljf/ijf/coalesce): matched && y cell non-null -> y cell, else x
 *   mode 2 (pj): x cell + (matched ? y cell : 0)
 * Mode 0 is a single gather over concat(xc,yc); mode 1 gathers then
 * type-preserving-fills; mode 2 zero-fills then adds through env `+`. */
static ray_t* qj_merge_col(ray_t* xc, ray_t* yc, const int64_t* fmap,
                           int64_t nx, int mode) {
    if (mode == 0) {
        /* an enum x-column rides strip->gather->stamp: the payload coerces
         * into its domain first ('cast — the FK upsert law, training §2) */
        int en = xc && xc->type == RAY_ENUM;
        ray_t* cat = en ? q_enum_col_concat(xc, yc) : ray_concat_fn(xc, yc);
        if (!cat || RAY_IS_ERR(cat)) return cat ? cat : q_err(QE_TYPE);
        int64_t* idx2 = (int64_t*)malloc((size_t)(nx > 0 ? nx : 1) * sizeof(int64_t));
        if (!idx2) { ray_release(cat); return q_err(QE_WSFULL); }
        for (int64_t i = 0; i < nx; i++)
            idx2[i] = (fmap[i] >= 0) ? nx + fmap[i] : i;
        ray_t* r = qj_col_gather(cat, idx2, nx);
        free(idx2);
        ray_release(cat);
        return en ? q_enum_stamp(r, q_enum_domain(xc)) : r;
    }
    ray_t* gy = qj_col_gather(yc, fmap, nx);       /* miss -> null cell */
    if (!gy || RAY_IS_ERR(gy)) return gy ? gy : q_err(QE_TYPE);
    ray_t* r;
    if (mode == 1) {
        r = qj_fill_col(xc, gy, fmap, nx);         /* y nulls keep x, type-safe */
    } else {
        ray_t* zero = ray_i64(0);
        ray_t* zf = q_fill_wrap(zero, gy);         /* 0^gathered (pj is numeric) */
        ray_release(zero);
        if (!zf || RAY_IS_ERR(zf)) { ray_release(gy); return zf ? zf : q_err(QE_TYPE); }
        /* xc + 0^gathered through q's own `+` (registry dyad + family lift
         * owns the container broadcast — no base-eval detour) */
        ray_t* plus = q_registry_lookup_name("+", 1, Q_DYADIC);   /* borrowed */
        if (!plus) { ray_release(zf); ray_release(gy); return q_err(QE_TYPE); }
        ray_t* av[2] = { xc, zf };
        r = q_eval_apply_value(plus, av, 2);
        ray_release(zf);
    }
    ray_release(gy);
    return r;
}

/* keys of a keyed table's key-side as an owned RAY_LIST of sym atoms. */
static ray_t* qj_key_syms(ray_t* ykeys_tbl) {
    int64_t nk = ray_table_ncols(ykeys_tbl);
    ray_t* keys = ray_list_new(nk > 0 ? nk : 1);
    if (RAY_IS_ERR(keys)) return keys;
    for (int64_t i = 0; i < nk; i++) {
        ray_t* s = ray_sym(ray_table_col_name(ykeys_tbl, i));
        if (!s || RAY_IS_ERR(s)) { ray_release(keys); return s ? s : q_err(QE_TYPE); }
        keys = ray_list_append(keys, s);
        ray_release(s);
        if (RAY_IS_ERR(keys)) return keys;
    }
    return keys;
}

/* True iff sym id is one of the keys RAY_LIST. */
static int qj_sym_in_list(ray_t* keys, int64_t sym_id) {
    int64_t n = q_count(keys);
    ray_t** e = (ray_t**)ray_data(keys);
    for (int64_t i = 0; i < n; i++)
        if (e[i] && e[i]->type == -RAY_SYM && e[i]->i64 == sym_id) return 1;
    return 0;
}

/* normalize a column spec (sym atom / sym vector / list of sym atoms) to an
 * owned RAY_LIST of sym atoms; NULL on bad input. */
static ray_t* qj_norm_keys(ray_t* c) {
    if (!c) return NULL;
    if (c->type == -RAY_SYM) {
        ray_t* l = ray_list_new(1);
        if (RAY_IS_ERR(l)) return NULL;
        l = ray_list_append(l, c);
        return RAY_IS_ERR(l) ? NULL : l;
    }
    if (c->type == RAY_SYM || c->type == RAY_LIST) {
        int64_t n = q_count(c);
        ray_t* l = ray_list_new(n > 0 ? n : 1);
        if (RAY_IS_ERR(l)) return NULL;
        for (int64_t i = 0; i < n; i++) {
            ray_t* e = q_join_item(c, i);
            if (!e || RAY_IS_ERR(e) || e->type != -RAY_SYM) {
                if (e && !RAY_IS_ERR(e)) ray_release(e);
                else if (e) ray_release(e);
                ray_release(l);
                return NULL;
            }
            l = ray_list_append(l, e);
            ray_release(e);
            if (RAY_IS_ERR(l)) return NULL;
        }
        return l;
    }
    return NULL;
}

/* ---- lj / ljf / ij / ijf / pj ----------------------------------------------
 * ref/lj.md: keyed rhs lookup, one result row per x row; matched rows take
 * y's value columns wholesale (q3.0 — nulls included); ljf keeps x where the
 * y cell is null; unmatched rows keep x and null-fill new columns.  V4.0:
 * unkeyed rhs is 'type; rhs `()` returns x.  inner=1 keeps matched rows only
 * (ref/ij.md); mode 2 is pj (ref/pj.md — adds numeric columns, zero-fill). */
static ray_t* qj_lj_core(ray_t* x, ray_t* y, int mode, int inner) {
    if (y && y->type == RAY_LIST && q_count(y) == 0) {     /* x lj () -> x */
        if (x) ray_retain(x);
        return x ? x : q_err(QE_TYPE);
    }
    if (q_type_is_keyed(x)) {             /* keyed lhs: unkey, join, re-key */
        ray_t* xk = ray_dict_keys(x);                      /* borrowed */
        int64_t nkeys = ray_table_ncols(xk);
        ray_t* xp = q_table_flatten(x);
        if (!xp || RAY_IS_ERR(xp)) return xp;
        ray_t* r = qj_lj_core(xp, y, mode, inner);
        ray_release(xp);
        if (!r || RAY_IS_ERR(r)) return r;
        ray_t* kr = q_bang_enkey(nkeys, r);
        ray_release(r);
        return kr;
    }
    if (!x || x->type != RAY_TABLE)
        return q_err(QE_TYPE);
    if (!q_type_is_keyed(y))
        return q_err(QE_TYPE);
    ray_t* yk = ray_dict_keys(y);                          /* borrowed */
    ray_t* yv = ray_dict_vals(y);                          /* borrowed */
    ray_t* keys = qj_key_syms(yk);
    if (!keys || RAY_IS_ERR(keys)) return keys ? keys : q_err(QE_TYPE);
    ray_t* yflat = q_table_flatten(y);
    if (!yflat || RAY_IS_ERR(yflat)) { ray_release(keys); return yflat; }
    qj_pair_t* pairs; ray_t* err;
    /* lj and pj index y (lj.md:55, pj.md:55), so a stepped key steps them; ij publishes no index form */
    int64_t np = !inner && q_index_is_step(y) ? qj_find_pairs(x, yflat, keys, 0, 1, &pairs, &err)
                                              : qj_join_pairs(x, yflat, keys, 0, &pairs, &err);
    if (np < 0) { ray_release(keys); ray_release(yflat); return err; }
    int64_t nx = q_count(x);
    int64_t* fmap = qj_first_map(pairs, np, nx);
    free(pairs);
    if (!fmap) { ray_release(keys); ray_release(yflat); return q_err(QE_WSFULL); }
    int64_t nxc = ray_table_ncols(x);
    int64_t nyv = ray_table_ncols(yv);
    ray_t* out = ray_table_new(nxc + nyv);
    if (RAY_IS_ERR(out)) { free(fmap); ray_release(keys); ray_release(yflat); return out; }
    /* x columns; shared value columns merge from y */
    for (int64_t c = 0; c < nxc && !RAY_IS_ERR(out); c++) {
        int64_t nm = ray_table_col_name(x, c);
        ray_t* xc = ray_table_get_col_idx(x, c);           /* borrowed */
        ray_t* yc = qj_sym_in_list(keys, nm) ? NULL
                                             : ray_table_get_col(yv, nm);  /* borrowed */
        if (yc) {
            ray_t* m = qj_merge_col(xc, ray_table_get_col(yflat, nm), fmap, nx,
                                    mode);
            if (!m || RAY_IS_ERR(m)) { ray_release(out); out = m ? m : q_err(QE_TYPE); break; }
            out = ray_table_add_col(out, nm, m);
            ray_release(m);
        } else {
            out = ray_table_add_col(out, nm, xc);
        }
    }
    /* y value columns not in x: gather by first-match (miss -> null; pj
     * zero-fills — ref/pj.md "new columns are zero") */
    for (int64_t c = 0; c < nyv && !RAY_IS_ERR(out); c++) {
        int64_t nm = ray_table_col_name(yv, c);
        if (ray_table_get_col(x, nm)) continue;            /* shared: merged above */
        ray_t* g = qj_col_gather(ray_table_get_col(yflat, nm), fmap, nx);
        if (!g || RAY_IS_ERR(g)) { ray_release(out); out = g ? g : q_err(QE_TYPE); break; }
        if (mode == 2) {
            ray_t* zero = ray_i64(0);
            ray_t* zf = q_fill_wrap(zero, g);
            ray_release(zero);
            ray_release(g);
            if (!zf || RAY_IS_ERR(zf)) { ray_release(out); out = zf ? zf : q_err(QE_TYPE); break; }
            g = zf;
        }
        out = ray_table_add_col(out, nm, g);
        ray_release(g);
    }
    /* inner join: keep only matched x rows (ref/ij.md — one combined record
     * for each row in x that matches) */
    if (inner && !RAY_IS_ERR(out)) {
        int64_t m = 0;
        for (int64_t i = 0; i < nx; i++) if (fmap[i] >= 0) m++;
        int64_t* idx = (int64_t*)malloc((size_t)(m > 0 ? m : 1) * sizeof(int64_t));
        if (!idx) { ray_release(out); out = q_err(QE_WSFULL); }
        else {
            int64_t w = 0;
            for (int64_t i = 0; i < nx; i++) if (fmap[i] >= 0) idx[w++] = i;
            ray_t* g = qj_table_gather_idx(out, idx, m);
            free(idx);
            ray_release(out);
            out = g;
        }
    }
    free(fmap);
    ray_release(keys);
    ray_release(yflat);
    return out;
}

/* lj, pj, aj and wj take their left table by value or by name; a named table is updated in place (ref/lj.md) */
static ray_t* qj_lj_named(ray_t* x, ray_t* y, int mode) {
    int64_t sym;
    ray_t* t = q_table_operand(x, &sym);
    return q_table_operand_set(x, sym, qj_lj_core(t ? t : x, y, mode, 0));
}

ray_t* q_lj_wrap(ray_t* x, ray_t* y)  { return qj_lj_named(x, y, 0); }
ray_t* q_ljf_wrap(ray_t* x, ray_t* y) { return qj_lj_named(x, y, 1); }
ray_t* q_ij_wrap(ray_t* x, ray_t* y)  { return qj_lj_core(x, y, 0, 1); }
ray_t* q_ijf_wrap(ray_t* x, ray_t* y) { return qj_lj_core(x, y, 1, 1); }
ray_t* q_pj_wrap(ray_t* x, ray_t* y)  { return qj_lj_named(x, y, 2); }

/* ---- ej ---------------------------------------------------------------------
 * ref/ej.md: `ej[c;t1;t2]` — one combined record for EACH matching pair
 * (duplicates kept, t1-row major / t2 order within a key); duplicate column
 * values fill from t2.  Both tables plain. */
static ray_t* qj_ej_impl(ray_t* c, ray_t* t1, ray_t* t2) {
    if (!t1 || t1->type != RAY_TABLE || !t2 || t2->type != RAY_TABLE)
        return q_err(QE_TYPE);
    ray_t* keys = qj_norm_keys(c);
    if (!keys) return q_err(QE_TYPE);
    qj_pair_t* pairs; ray_t* err;
    int64_t np = qj_join_pairs(t1, t2, keys, 1, &pairs, &err);
    if (np < 0) { ray_release(keys); return err; }
    /* matched pairs only, already (l, r)-sorted */
    int64_t m = 0;
    for (int64_t p = 0; p < np; p++) if (pairs[p].r >= 0) m++;
    int64_t* li = (int64_t*)malloc((size_t)(m > 0 ? m : 1) * sizeof(int64_t));
    int64_t* ri = (int64_t*)malloc((size_t)(m > 0 ? m : 1) * sizeof(int64_t));
    if (!li || !ri) {
        free(li); free(ri); free(pairs); ray_release(keys);
        return q_err(QE_WSFULL);
    }
    int64_t w = 0;
    for (int64_t p = 0; p < np; p++)
        if (pairs[p].r >= 0) { li[w] = pairs[p].l; ri[w] = pairs[p].r; w++; }
    free(pairs);
    int64_t n1 = ray_table_ncols(t1), n2 = ray_table_ncols(t2);
    ray_t* out = ray_table_new(n1 + n2);
    if (RAY_IS_ERR(out)) { free(li); free(ri); ray_release(keys); return out; }
    for (int64_t col = 0; col < n1 && !RAY_IS_ERR(out); col++) {
        int64_t nm = ray_table_col_name(t1, col);
        /* duplicate value columns fill from t2 */
        ray_t* t2c = qj_sym_in_list(keys, nm) ? NULL : ray_table_get_col(t2, nm);
        ray_t* src = t2c ? t2c : ray_table_get_col_idx(t1, col);   /* borrowed */
        const int64_t* map = t2c ? ri : li;
        ray_t* g = qj_col_gather(src, map, m);
        if (!g || RAY_IS_ERR(g)) { ray_release(out); out = g ? g : q_err(QE_TYPE); break; }
        out = ray_table_add_col(out, nm, g);
        ray_release(g);
    }
    for (int64_t col = 0; col < n2 && !RAY_IS_ERR(out); col++) {
        int64_t nm = ray_table_col_name(t2, col);
        if (ray_table_get_col(t1, nm)) continue;           /* shared: above */
        ray_t* g = qj_col_gather(ray_table_get_col_idx(t2, col), ri, m);
        if (!g || RAY_IS_ERR(g)) { ray_release(out); out = g ? g : q_err(QE_TYPE); break; }
        out = ray_table_add_col(out, nm, g);
        ray_release(g);
    }
    free(li); free(ri);
    ray_release(keys);
    return out;
}

ray_t* q_ej_wrap(ray_t** args, int64_t n) {
    if (n != 3) return q_err(QE_RANK);
    return qj_ej_impl(args[0], args[1], args[2]);
}

/* ---- uj / ujf + the keyed merge core ---------------------------------------
 * ref/uj.md: column union.  Unkeyed: x rows then y rows, absent columns
 * null-filled.  Keyed: y records UPDATE matching x records (q3.0 wholesale,
 * ujf = fill) and unmatched y records are appended. */

/* a's columns then b's others over t's rows: t's own column, else nulls typed like the side that has it (ref/uj.md:
 * "the union of the columns, filled with nulls where necessary"); t itself when it already has them in that order. */
static ray_t* qj_union_cols(ray_t* t, ray_t* a, ray_t* b) {
    int64_t na = ray_table_ncols(a), nb = ray_table_ncols(b), w = 0, same = 1;
    ray_t* out = ray_table_new(na + nb);
    ray_t* miss = NULL;   /* count t indices past every column's end: each reads its column's null */
    for (int64_t c = 0; c < na + nb && !RAY_IS_ERR(out); c++) {
        ray_t* s = c < na ? a : b;
        int64_t nm = ray_table_col_name(s, c < na ? c : c - na);
        if (c >= na && ray_table_get_col(a, nm)) continue;
        same = same && w < ray_table_ncols(t) && ray_table_col_name(t, w) == nm;
        w++;
        ray_t* own = ray_table_get_col(t, nm);
        if (!own && !miss) {
            ray_t* past = ray_i64(-1), *cnt = ray_i64(q_count(t));
            miss = ray_take_fn(past, cnt);
            ray_release(past);
            ray_release(cnt);
        }
        ray_t* col = own ? (ray_retain(own), own) : RAY_IS_ERR(miss) ? miss : q_index_at(ray_table_get_col(s, nm), &miss, 1);
        if (!col || RAY_IS_ERR(col)) { ray_release(out); if (col != miss && miss) ray_release(miss); return col ? col : q_err(QE_TYPE); }
        out = ray_table_add_col(out, nm, col);
        ray_release(col);
    }
    if (miss) ray_release(miss);
    if (RAY_IS_ERR(out) || !same || w != ray_table_ncols(t)) return out;
    ray_release(out);
    ray_retain(t);
    return t;
}

/* x's rows less those whose key an earlier row holds: a repeated key's first row stands for it, as a keyed table's
 * lookup finds it (IsItQ 08_joins.q:64 on q 5: (1!t) uj 1!s is 4 rows, price 10.5 for a).  The keys lead xf.  Owned. */
static ray_t* qj_first_rows(ray_t* xf, int64_t nkeys) {
    int64_t n = q_count(xf);
    ray_t* gid = ray_vec_new(RAY_I64, n > 0 ? n : 1);
    ray_t* rep = ray_vec_new(RAY_I64, n > 0 ? n : 1);
    int64_t ng = RAY_IS_ERR(gid) || RAY_IS_ERR(rep) ? -1 : q_table_row_groups(xf, nkeys, ray_data(gid), ray_data(rep));
    if (RAY_IS_ERR(gid)) ray_error_free(gid);
    else ray_release(gid);
    ray_t* r;
    if (ng < 0) r = q_err(QE_WSFULL);
    else if (ng == n) { ray_retain(xf); r = xf; }
    else { rep->len = ng; r = q_index_at(xf, &rep, 1); }
    if (RAY_IS_ERR(rep)) ray_error_free(rep);
    else ray_release(rep);
    return r;
}

/* keyed merge: x updated by y (mode 0 wholesale / 1 fill), unmatched y rows
 * appended: ujf, and the keyed uj cases keyed `,` answers otherwise (qj_uj_is_join). */
static ray_t* qj_ktbl_merge(ray_t* x, ray_t* y, int mode) {
    ray_t* xk = ray_dict_keys(x);                          /* borrowed */
    ray_t* yk = ray_dict_keys(y);                          /* borrowed */
    if (!qj_same_schema(xk, yk))
        return q_err(QE_TYPE);
    int64_t nkeys = ray_table_ncols(xk);
    ray_t* keys = qj_key_syms(yk);
    if (!keys || RAY_IS_ERR(keys)) return keys ? keys : q_err(QE_TYPE);
    ray_t* xa = q_table_flatten(x);
    ray_t* xf = !xa || RAY_IS_ERR(xa) ? xa : qj_first_rows(xa, nkeys);
    if (xa && !RAY_IS_ERR(xa)) ray_release(xa);
    if (!xf || RAY_IS_ERR(xf)) { ray_release(keys); return xf; }
    /* part 1: x rows merged/extended with y's columns (full lj shape) */
    ray_t* part1 = qj_lj_core(xf, y, mode, 0);
    if (!part1 || RAY_IS_ERR(part1)) { ray_release(keys); ray_release(xf); return part1 ? part1 : q_err(QE_TYPE); }
    /* part 2: y rows with no x key match, aligned to part1's schema */
    ray_t* yf = q_table_flatten(y);
    if (!yf || RAY_IS_ERR(yf)) { ray_release(keys); ray_release(xf); ray_release(part1); return yf; }
    qj_pair_t* pairs; ray_t* err;
    int64_t np = qj_join_pairs(yf, xf, keys, 0, &pairs, &err);
    ray_release(keys);
    ray_release(xf);
    if (np < 0) { ray_release(part1); ray_release(yf); return err; }
    int64_t ny = q_count(yf);
    int64_t* rmap = qj_first_map(pairs, np, ny);
    free(pairs);
    if (!rmap) { ray_release(part1); ray_release(yf); return q_err(QE_WSFULL); }
    int64_t nu = 0;
    for (int64_t i = 0; i < ny; i++) if (rmap[i] < 0) nu++;
    ray_t* out = part1;
    if (nu > 0) {
        int64_t* uidx = (int64_t*)malloc((size_t)nu * sizeof(int64_t));
        if (!uidx) { free(rmap); ray_release(part1); ray_release(yf); return q_err(QE_WSFULL); }
        int64_t w = 0;
        for (int64_t i = 0; i < ny; i++) if (rmap[i] < 0) uidx[w++] = i;
        ray_t* yu = qj_table_gather_idx(yf, uidx, nu);
        ray_t* part2 = !yu || RAY_IS_ERR(yu) ? yu : qj_union_cols(yu, part1, part1);
        if (yu && !RAY_IS_ERR(yu)) ray_release(yu);
        free(uidx);
        if (!part2 || RAY_IS_ERR(part2)) { free(rmap); ray_release(part1); ray_release(yf); return part2 ? part2 : q_err(QE_TYPE); }
        /* THE row-append home, not base table-concat: an untyped general
         * column constrains nothing, so a typed payload must be accepted
         * (base's table concat demands column types be equal). */
        out = q_table_append(part1, part2, 0, 1);
        ray_release(part1);
        ray_release(part2);
    }
    free(rmap);
    ray_release(yf);
    if (!out || RAY_IS_ERR(out)) return out ? out : q_err(QE_TYPE);
    ray_t* kr = q_bang_enkey(nkeys, out);
    ray_release(out);
    return kr;
}

/* ---- the row-append home: upsert IS a spelling of Join ---------------------
 * wp/permissions/index.md:387 defines upsert as .[;();,;]; ref/amend.md:66
 * gives .[d;();v;y] <=> v[d;y].  So the VALUE work of upsert / `,:` /
 * .[x;();,;y] / `x,y` on a table left is ONE operation — `strict` 0 for plain
 * `,` on an unkeyed table alone, whose columns join as lists (ref/join.md:33);
 * upsert keeps the type law (ref/upsert.md:28 outranks wp/permissions'
 * .[;();,;]) like `,:` and keyed Join (:140,:156): normalize the payload
 * through the shape law, then compose — per-column append on a plain table,
 * THE keyed write (q_index_keyed_put: one row Find, the hits stored and the
 * misses grown per column) on a keyed one.  The keyed⊕keyed pair is the ONE
 * corner where the spellings differ: upsert normalizes to the full schema
 * (course/keyed-tables pins the omitted columns BLANKED on a hit) where `,:`
 * stores only y's OWN columns (ref/join.md:274; list/join.qcmd pins them
 * KEPT) — `merge` below, under `,` and `,:` alike (ref/join.md:140: keyed Join
 * is strict on the data columns too); the keyed JOIN home qj_ktbl_merge serves
 * uj/ujf alone. */
static ray_t* table_upsert(ray_t* x, ray_t* y, int exclusive, int merge, int strict) {
    int keyed = q_type_is_keyed(x);
    int64_t nkey = keyed ? ray_table_ncols(ray_dict_keys(x)) : 0;
    ray_t* hit = NULL;
    if (keyed && y && (y->type == RAY_TABLE || q_type_is_keyed(y))) {
        /* ref/join.md:140 keyed strictness: a TABLE payload must carry every
         * key column — a missing VALUE column null-fills, but a missing KEY
         * column cannot name a row (course/keyed-tables pins 'mismatch). */
        ray_t* kt = ray_dict_keys(x);                      /* borrowed */
        ray_t* yf = q_table_flatten(y);
        if (!yf || RAY_IS_ERR(yf)) return yf;
        for (int64_t c = 0; c < nkey; c++)
            if (q_table_col_index(yf, ray_table_col_name(kt, c)) < 0) {
                ray_release(yf);
                return q_err(QE_MISMATCH);
            }
        if (merge && q_type_is_keyed(y)) {
            ray_t* vt = ray_dict_vals(x);
            int64_t nc = ray_table_ncols(vt);
            if (!qj_same_schema(kt, ray_dict_keys(y))) { ray_release(yf); return q_err(QE_TYPE); }
            hit = ray_vec_new(RAY_BOOL, nc > 0 ? nc : 1);
            if (!hit || RAY_IS_ERR(hit)) { ray_release(yf); return hit ? hit : q_err(QE_OOM); }
            hit->len = nc;
            for (int64_t c = 0; c < nc; c++)
                ((bool*)ray_data(hit))[c] = q_table_col_index(yf, ray_table_col_name(vt, c)) >= 0;
        }
        ray_release(yf);
    }
    /* a plain x is its own flat and stays BORROWED: the retain q_table_flatten
     * takes would be the second ref the exclusive append refuses */
    ray_t* flat = keyed ? q_table_flatten(x) : x;
    if (!flat || RAY_IS_ERR(flat)) { if (hit) ray_release(hit); return flat; }
    ray_t* rows = q_table_rows_normalize(flat, y, Q_ROWS_JOIN);
    if (!keyed) {
        if (!rows || RAY_IS_ERR(rows)) return rows ? rows : q_err(QE_OOM);
        ray_t* nf = q_table_append(flat, rows, exclusive, strict);
        ray_release(rows);
        return nf;
    }
    ray_release(flat);
    ray_t* ky = rows && !RAY_IS_ERR(rows) ? q_bang_enkey(nkey, rows) : rows ? rows : q_err(QE_OOM);
    if (rows && !RAY_IS_ERR(rows)) ray_release(rows);
    ray_t* r = ky && !RAY_IS_ERR(ky) ? q_index_keyed_put(x, ky, hit, Q_KEYED_UPSERT, exclusive) : ky ? ky : q_err(QE_OOM);
    if (ky && !RAY_IS_ERR(ky)) ray_release(ky);
    if (hit) ray_release(hit);
    return r;
}

ray_t* q_join_table_upsert(ray_t* x, ray_t* y, int exclusive) { return table_upsert(x, y, exclusive, 0, 1); }

/* kt less the rows whose key an earlier row holds (qj_first_rows), kt itself when it has none; a u# key holds none
 * (ref/set-attribute.md).  Owned. */
static ray_t* qj_first_keyed(ray_t* kt) {
    int64_t nkeys = ray_table_ncols(ray_dict_keys(kt));
    if (nkeys == 1 && q_attr_letter(ray_table_get_col_idx(ray_dict_keys(kt), 0)) == 'u') { ray_retain(kt); return kt; }
    ray_t* f = q_table_flatten(kt);
    if (!f || RAY_IS_ERR(f)) return f ? f : q_err(QE_TYPE);
    ray_t* u = qj_first_rows(f, nkeys);
    ray_t* r = u == f ? (ray_retain(kt), kt) : !u || RAY_IS_ERR(u) ? u : q_bang_enkey(nkeys, u);
    if (u && !RAY_IS_ERR(u)) ray_release(u);
    ray_release(f);
    return r;
}

/* Keyed uj is keyed `,` once x's repeated keys are dropped and x gains y's columns, except where `,` answers
 * otherwise: a column typed unlike x's (`,` casts or refuses it; a general column's padding collapses), a key y
 * repeats (`,` stores its last row), and a stepped y (lj's lookup steps, ref/lj.md:55; `,` finds exactly). */
static int qj_uj_is_join(ray_t* x, ray_t* y) {
    if (q_index_is_step(y)) return 0;
    for (int s = 0; s < 2; s++) {
        ray_t* xs = s ? ray_dict_vals(x) : ray_dict_keys(x);
        ray_t* ys = s ? ray_dict_vals(y) : ray_dict_keys(y);
        for (int64_t c = 0; c < ray_table_ncols(ys); c++) {
            ray_t* xc = ray_table_get_col(xs, ray_table_col_name(ys, c));
            int8_t yt = ray_table_get_col_idx(ys, c)->type;
            if (xc ? xc->type != yt : yt == RAY_LIST) return 0;
        }
    }
    ray_t* yu = qj_first_keyed(y);
    if (yu && RAY_IS_ERR(yu)) { ray_error_free(yu); return 0; }
    if (yu) ray_release(yu);
    return yu == y;
}

static ray_t* qj_uj_keyed(ray_t* x, ray_t* y) {
    ray_t* xu = qj_first_keyed(x);
    if (!xu || RAY_IS_ERR(xu)) return xu ? xu : q_err(QE_TYPE);
    ray_t* xv = qj_union_cols(ray_dict_vals(xu), ray_dict_vals(xu), ray_dict_vals(y));
    if (xv && !RAY_IS_ERR(xv)) ray_retain(ray_dict_keys(xu));
    ray_t* kx = xv && !RAY_IS_ERR(xv) ? ray_dict_new(ray_dict_keys(xu), xv) : xv;
    ray_release(xu);
    if (!kx || RAY_IS_ERR(kx)) return kx ? kx : q_err(QE_OOM);
    ray_t* r = table_upsert(kx, y, 0, 1, 1);
    ray_release(kx);
    return r;
}

static ray_t* join_wrap(ray_t* x, ray_t* y, void* fn);

/* `x uj y` is `,` after each side gains the columns it lacks (ref/uj.md: "uj generalizes the , Join operator").
 * Keyed ujf fills from x, which `,` cannot say. */
static ray_t* qj_uj_core(ray_t* x, ray_t* y, int mode) {
    if (!x || !y) return q_err(QE_TYPE);
    if (q_type_is_keyed(x) && q_type_is_keyed(y))
        return !mode && qj_same_schema(ray_dict_keys(x), ray_dict_keys(y)) && qj_uj_is_join(x, y)
             ? qj_uj_keyed(x, y) : qj_ktbl_merge(x, y, mode);
    if (x->type != RAY_TABLE || y->type != RAY_TABLE) return q_err(QE_TYPE);
    ray_t* xp = qj_union_cols(x, x, y);
    if (!xp || RAY_IS_ERR(xp)) return xp ? xp : q_err(QE_TYPE);
    ray_t* yp = qj_union_cols(y, x, y);
    if (!yp || RAY_IS_ERR(yp)) { ray_release(xp); return yp ? yp : q_err(QE_TYPE); }
    int same = xp == x;                                    /* x gains no column: offered to uj, it is `,`'s to grow */
    if (same) ray_release(xp);
    void* self = mode ? (void*)(uintptr_t)q_ujf_wrap : (void*)(uintptr_t)q_uj_wrap;
    ray_t* r = join_wrap(xp, yp, same ? self : NULL);
    ray_release(yp);
    if (!same) ray_release(xp);
    return r;
}

ray_t* q_uj_wrap(ray_t* x, ray_t* y)  { return qj_uj_core(x, y, 0); }
ray_t* q_ujf_wrap(ray_t* x, ray_t* y) { return qj_uj_core(x, y, 1); }

/* ---- aj / aj0 / ajf / ajf0 + asof -------------------------------------------
 * The asof MATCHING is the engine's (ray_asof_rows: equality on c0..cn-1,
 * then on cn the row `bin` lands on among those rows in row order).  Both
 * sides are reduced to their key columns as they meet, the engine returns a
 * per-t1-row match INDEX into t2 (-1=miss) and all column assembly is the
 * same gather/merge machinery as lj. */

/* The time column's q type for the matching-type rule; 0 = left unchecked.  An enum reads as its sym domain, a native
 * string as a char vector; a general list or physical string storage is not ruled on (owner 2026-11-08: storage
 * alone is never a mismatch). */
static int8_t qj_time_type(ray_t* col) {
    int8_t t = q_builtins_type_num(col);
    if (t == RAY_ENUM) return RAY_SYM;
    if (t == -RAY_STR) return RAY_CHARV;
    return t == RAY_LIST || t == RAY_STR ? 0 : t;
}

/* per-t1-row match index into t2 (or -1), via the engine's asof match: an owned
 * I64 vector of n1 entries, or NULL with *err set.  fwd: binr's row, not bin's. */
static ray_t* qj_aj_map(ray_t* keys, ray_t* t1, ray_t* t2, int fwd, ray_t** err) {
    *err = NULL;
    int64_t nk = q_count(keys);
    if (nk > 0) {
        int64_t time_sym = ((ray_t**)ray_data(keys))[nk - 1]->i64;
        ray_t* lt = ray_table_get_col(t1, time_sym);       /* borrowed */
        ray_t* rt = ray_table_get_col(t2, time_sym);       /* borrowed */
        /* owner ruling 2026-11-08 + ref/aj.md:21 "of matching type": the time columns' q types must agree */
        if (lt && rt) {
            int8_t lq = qj_time_type(lt), rq = qj_time_type(rt);
            if (lq && rq && lq != rq) { *err = q_err(QE_TYPE); return NULL; }
        }
    }
    if (nk < 1 || nk > 256) { *err = q_err(QE_TYPE); return NULL; }
    ray_t* kt[2];
    *err = qj_key_tables(t1, t2, keys, nk - 1, (int64_t[2]){ -1, -1 }, kt);
    if (*err) return NULL;
    int64_t syms[256];
    for (int64_t i = 0; i < nk; i++) syms[i] = ((ray_t**)ray_data(keys))[i]->i64;
    ray_t* res = ray_asof_rows(kt[0], kt[1], syms, (uint8_t)(nk - 1), syms[nk - 1], fwd);
    ray_release(kt[0]);
    ray_release(kt[1]);
    if (!res || RAY_IS_ERR(res)) { *err = res ? res : q_err(QE_TYPE); return NULL; }
    return res;
}

ray_t* q_join_asof_rows(ray_t* x, ray_t* const* pc, int fwd) {
    int64_t k = ray_table_ncols(x);
    ray_t* names = q_cols_fn(x), *err = NULL;
    if (RAY_IS_ERR(names)) return names;
    ray_t* keys = qj_norm_keys(names), *p = ray_table_new(k);
    ray_release(names);
    for (int64_t j = 0; j < k && !RAY_IS_ERR(p); j++) p = ray_table_add_col(p, ray_table_col_name(x, j), pc[j]);
    ray_t* r = RAY_IS_ERR(p) ? p : keys ? qj_aj_map(keys, p, x, fwd, &err) : q_err(QE_WSFULL);
    if (keys) ray_release(keys);
    if (r != p) ray_release(p);
    return r ? r : err;
}

/* aj family core.  t0mode: result time column (the LAST key) is t2's actual
 * matched time (aj0/ajf0) instead of t1's boundary time.  fill: t2 nulls /
 * misses keep t1's value on SHARED columns (ajf/ajf0). */
static ray_t* qj_aj_core(ray_t* c, ray_t* t1, ray_t* t2, int t0mode, int fill) {
    if (!t1 || t1->type != RAY_TABLE || !t2 || t2->type != RAY_TABLE)
        return q_err(QE_TYPE);
    ray_t* keys = qj_norm_keys(c);
    if (!keys || q_count(keys) < 1) {
        if (keys) ray_release(keys);
        return q_err(QE_TYPE);
    }
    ray_t** ke = (ray_t**)ray_data(keys);
    int64_t time_sym = ke[q_count(keys) - 1]->i64;
    ray_t* err;
    ray_t* mv = qj_aj_map(keys, t1, t2, 0, &err);
    if (!mv) { ray_release(keys); return err; }
    const int64_t* map = (const int64_t*)ray_data(mv);
    int64_t n1 = q_count(t1);
    /* the matched t2 rows (sel, nh of them) and each t1 row's place among them (hit, -1 for a miss) */
    int64_t* hit = (int64_t*)malloc((size_t)(n1 > 0 ? 2 * n1 : 1) * sizeof(int64_t));
    if (!hit) { ray_release(mv); ray_release(keys); return q_err(QE_WSFULL); }
    int64_t* sel = hit + n1;
    int64_t nh = 0;
    for (int64_t i = 0; i < n1; i++) {
        hit[i] = map[i] >= 0 ? nh : -1;
        if (map[i] >= 0) sel[nh++] = map[i];
    }
    int64_t nc1 = ray_table_ncols(t1), nc2 = ray_table_ncols(t2);
    ray_t* out = ray_table_new(nc1 + nc2);
    if (RAY_IS_ERR(out)) { free(hit); ray_release(mv); ray_release(keys); return out; }
    for (int64_t col = 0; col < nc1 && !RAY_IS_ERR(out); col++) {
        int64_t nm = ray_table_col_name(t1, col);
        ray_t* xc = ray_table_get_col_idx(t1, col);        /* borrowed */
        ray_t* g = NULL;
        if (qj_sym_in_list(keys, nm)) {
            if (t0mode && nm == time_sym) {
                /* aj0: actual t2 time; ajf0 fills the misses from t1 */
                ray_t* tt = ray_table_get_col(t2, nm);     /* borrowed */
                ray_t* gt = tt ? qj_col_gather(tt, map, n1)
                               : q_err(QE_TYPE);
                if (gt && !RAY_IS_ERR(gt) && fill) {
                    ray_t* f = qj_fill_col(xc, gt, map, n1);
                    ray_release(gt);
                    gt = f;
                }
                g = gt;
            } else {
                ray_retain(xc);
                g = xc;
            }
        } else {
            ray_t* yc = ray_table_get_col(t2, nm);         /* borrowed or NULL */
            if (yc) {
                /* shared value column: the left join at the as-of row (ref/aj.md:24-29, lj.md:28) — a match
                 * takes t2's value, nulls included, a miss keeps t1's; ajf keeps t1 where t2 is null.  Only
                 * the matched t2 rows are gathered, so the merge never reads or coerces the rest of t2. */
                ray_t* gy = qj_col_gather(yc, sel, nh);
                g = gy && !RAY_IS_ERR(gy) ? qj_merge_col(xc, gy, hit, n1, fill) : gy;
                if (gy && !RAY_IS_ERR(gy)) ray_release(gy);
            } else {
                ray_retain(xc);
                g = xc;
            }
        }
        if (!g || RAY_IS_ERR(g)) { ray_release(out); out = g ? g : q_err(QE_TYPE); break; }
        out = ray_table_add_col(out, nm, g);
        ray_release(g);
    }
    for (int64_t col = 0; col < nc2 && !RAY_IS_ERR(out); col++) {
        int64_t nm = ray_table_col_name(t2, col);
        if (qj_sym_in_list(keys, nm) || ray_table_get_col(t1, nm)) continue;
        ray_t* g = qj_col_gather(ray_table_get_col_idx(t2, col), map, n1);
        if (!g || RAY_IS_ERR(g)) { ray_release(out); out = g ? g : q_err(QE_TYPE); break; }
        out = ray_table_add_col(out, nm, g);
        ray_release(g);
    }
    free(hit);
    ray_release(mv);
    ray_release(keys);
    return out;
}

static ray_t* qj_aj_named(ray_t** args, int64_t n, int use_t2_time, int fill) {
    if (n != 3) return q_err(QE_RANK);
    int64_t sym;
    ray_t* t1 = q_table_operand(args[1], &sym);
    return q_table_operand_set(args[1], sym, qj_aj_core(args[0], t1 ? t1 : args[1], args[2], use_t2_time, fill));
}

ray_t* q_aj_wrap(ray_t** args, int64_t n)   { return qj_aj_named(args, n, 0, 0); }
ray_t* q_aj0_wrap(ray_t** args, int64_t n)  { return qj_aj_named(args, n, 1, 0); }
ray_t* q_ajf_wrap(ray_t** args, int64_t n)  { return qj_aj_named(args, n, 0, 1); }
ray_t* q_ajf0_wrap(ray_t** args, int64_t n) { return qj_aj_named(args, n, 1, 1); }

/* ---- asof -------------------------------------------------------------------
 * ref/asof.md: `t asof d` — d is a dict (one lookup -> dict result) or table
 * (per-row lookups -> table result) whose LAST key/column is the time; the
 * result carries t's remaining columns, a null row where nothing matches.
 * Direction: LEFT = d, RIGHT = t under the same engine asof matching. */
ray_t* q_asof_wrap(ray_t* t, ray_t* d) {
    if (!t || t->type != RAY_TABLE)
        return q_err(QE_TYPE);
    if (d && d->type == RAY_DICT && !q_type_is_keyed(d)) {
        /* dict -> 1-row table, then unwrap the single result row to a dict */
        ray_t* dk = ray_dict_keys(d);                      /* borrowed */
        ray_t* dv = ray_dict_vals(d);                      /* borrowed */
        if (!dk || !dv || (dk->type != RAY_SYM && dk->type != RAY_LIST))
            return q_err(QE_TYPE);
        int64_t nk = q_count(dk);
        ray_t* dt = ray_table_new(nk > 0 ? nk : 1);
        if (RAY_IS_ERR(dt)) return dt;
        for (int64_t i = 0; i < nk; i++) {
            ray_t* ks = q_join_item(dk, i);
            if (!ks || RAY_IS_ERR(ks) || ks->type != -RAY_SYM) {
                if (ks) ray_release(ks);
                ray_release(dt);
                return q_err(QE_TYPE);
            }
            ray_t* val = q_join_item(dv, i);
            if (!val || RAY_IS_ERR(val)) { ray_release(ks); ray_release(dt); return val ? val : q_err(QE_TYPE); }
            ray_t* l = ray_list_new(1);
            if (RAY_IS_ERR(l)) { ray_release(val); ray_release(ks); ray_release(dt); return l; }
            l = ray_list_append(l, val);
            ray_release(val);
            if (RAY_IS_ERR(l)) { ray_release(ks); ray_release(dt); return l; }
            ray_t* colv = q_list_collapse(l);
            ray_release(l);
            if (!colv || RAY_IS_ERR(colv)) { ray_release(ks); ray_release(dt); return colv ? colv : q_err(QE_TYPE); }
            dt = ray_table_add_col(dt, ks->i64, colv);
            ray_release(ks);
            ray_release(colv);
            if (RAY_IS_ERR(dt)) return dt;
        }
        ray_t* rows = q_asof_wrap(t, dt);
        ray_release(dt);
        if (!rows || RAY_IS_ERR(rows) || rows->type != RAY_TABLE) return rows;
        /* the single row as its row dict, values collapsed (IsItQ 08_joins.q:53: a float vector) */
        ray_t* r = q_table_row_at(rows, 0);
        ray_release(rows);
        return r;
    }
    if (!d || d->type != RAY_TABLE)
        return q_err(QE_TYPE);
    ray_t* keys = qj_key_syms(d);
    if (!keys || RAY_IS_ERR(keys)) return keys ? keys : q_err(QE_TYPE);
    ray_t* err;
    ray_t* mv = qj_aj_map(keys, d, t, 0, &err);            /* LEFT = d, RIGHT = t */
    if (!mv) { ray_release(keys); return err; }
    const int64_t* map = (const int64_t*)ray_data(mv);
    int64_t nd = q_count(d);
    int64_t nct = ray_table_ncols(t);
    ray_t* out = ray_table_new(nct > 0 ? nct : 1);
    if (RAY_IS_ERR(out)) { ray_release(mv); ray_release(keys); return out; }
    for (int64_t col = 0; col < nct && !RAY_IS_ERR(out); col++) {
        int64_t nm = ray_table_col_name(t, col);
        if (qj_sym_in_list(keys, nm)) continue;            /* remaining cols only */
        ray_t* g = qj_col_gather(ray_table_get_col_idx(t, col), map, nd);
        if (!g || RAY_IS_ERR(g)) { ray_release(out); out = g ? g : q_err(QE_TYPE); break; }
        out = ray_table_add_col(out, nm, g);
        ray_release(g);
    }
    ray_release(mv);
    ray_release(keys);
    return out;
}

/* ---- wj / wj1 ---------------------------------------------------------------
 * ref/wj.md: `wj[w;f;t;(q;(f0;c0);(f1;c1)...)]` — per-t-row time windows
 * w = (lo-vec;hi-vec), aggregating q's columns over each window (wj seeds
 * the window with the prevailing quote; wj1 is strict).  The engine special
 * form IS this join — (window-join [keys] intervals L R {aggdict}) — so for the
 * aggregates it answers as q does the wrapper only reshapes the q spec:
 *   - aggdict: keys = output col names (= source col names), vals =
 *     (opname-sym; col-sym) lists; op names recovered from the embedded fn
 *     VALUES via registry provenance.
 *   - the intervals arg reaches the special form UNevaluated-shaped: a bare
 *     RAY_LIST would be APPLIED by its arg-eval, so it is wrapped as a
 *     (list-constructor; lo; hi) application (the paren-literal head).
 * Any other aggregate, the identity included, takes the general path (ref/wj.md: f0, f1 are aggregation functions). */
static ray_t* qj_wj_run(ray_t* kv, ray_t* w, ray_t* t, ray_t* qt, ray_t* spec, int mode);

typedef struct { ray_t* qt; ray_t* spec; ray_t* keys; int64_t c; } qj_wj_read_t;

/* q's next column as the engine reads it: an enum equality key that an aggregate reads goes as its values (the engine
 * aggregates what it is handed, and a position is not a symbol). */
static ray_t* qj_wj_read_col(void* ctx, ray_t* col) {
    qj_wj_read_t* r = (qj_wj_read_t*)ctx;
    int64_t nm = ray_table_col_name(r->qt, r->c++);
    ray_t** se = (ray_t**)ray_data(r->spec);
    int read = 0;
    for (int64_t a = 1, na = q_count(r->spec); a < na && !read; a++) {
        ray_t** pe = se[a] && se[a]->type == RAY_LIST && q_count(se[a]) == 2 ? (ray_t**)ray_data(se[a]) : NULL;
        read = pe && pe[1] && pe[1]->type == -RAY_SYM && pe[1]->i64 == nm;
    }
    if (read && q_enum_is(col) && qj_sym_in_list(r->keys, nm)) return q_enum_val_image(col);
    ray_retain(col);
    return col;
}

static ray_t* qj_wj_core(ray_t* w, ray_t* f, ray_t* t, ray_t* spec, int mode) {
    if (!w || w->type != RAY_LIST || q_count(w) != 2)
        return q_err(QE_TYPE);
    if (!t || t->type != RAY_TABLE)
        return q_err(QE_TYPE);
    if (!spec || spec->type != RAY_LIST || q_count(spec) < 2)
        return q_err(QE_TYPE);
    ray_t* keys = qj_norm_keys(f);
    if (!keys || q_count(keys) < 2) {
        if (keys) ray_release(keys);
        return q_err(QE_TYPE);
    }
    ray_t** se = (ray_t**)ray_data(spec);
    ray_t* qt = se[0];
    if (!qt || qt->type != RAY_TABLE) {
        ray_release(keys);
        return q_err(QE_TYPE);
    }
    /* keys as a plain SYM vector (engine reads cells by width helpers) */
    int64_t nk = q_count(keys);
    ray_t** ke = (ray_t**)ray_data(keys);
    ray_t* kv = ray_sym_vec_new(RAY_SYM_W64, nk);
    if (!kv || RAY_IS_ERR(kv)) { ray_release(keys); return kv ? kv : q_err(QE_OOM); }
    for (int64_t i = 0; i < nk; i++) {
        int64_t id = ke[i]->i64;
        kv = ray_vec_append(kv, &id);
        if (!kv || RAY_IS_ERR(kv)) { ray_release(keys); return kv ? kv : q_err(QE_OOM); }
    }
    /* the engine reads t and q whole: each takes its EQUALITY keys as the two sides meet on them (the last key is
     * windowed against w, never matched), and the result takes t's own back */
    ray_release(ke[--keys->len]);
    qj_wj_read_t rd = { qt, spec, keys, 0 };
    qt = q_table_map_cols(qj_wj_read_col, &rd, qt);
    if (RAY_IS_ERR(qt)) { ray_release(kv); ray_release(keys); return qt; }
    ray_t* kt[2];
    ray_t* o[4] = { qj_key_tables(t, qt, keys, -1, (int64_t[2]){ -1, -1 }, kt), NULL, NULL, NULL };   /* fault; t, q met; answer */
    if (!o[0]) {
        o[1] = qj_keys_from(t, kt[0], keys, ray_table_ncols(t));
        o[2] = qj_keys_from(qt, kt[1], keys, ray_table_ncols(qt));
        ray_release(kt[0]);
        ray_release(kt[1]);
    }
    int ok = !o[0] && !RAY_IS_ERR(o[1]) && !RAY_IS_ERR(o[2]);
    if (ok) o[3] = qj_wj_run(kv, w, o[1], o[2], spec, mode);
    else ray_release(kv);
    ray_t* r = NULL;
    if (ok && !RAY_IS_ERR(o[3]) && o[3]->type == RAY_TABLE) r = qj_keys_from(o[3], t, keys, ray_table_ncols(t));
    for (int i = 3; i >= 0; i--) {                         /* else the answer as it is, or the first fault */
        if (!o[i]) continue;
        if (!r && (i == 3 || RAY_IS_ERR(o[i]))) r = o[i];
        else if (RAY_IS_ERR(o[i])) ray_error_free(o[i]);
        else ray_release(o[i]);
    }
    ray_release(qt);
    ray_release(keys);
    return r ? r : q_err(QE_OOM);
}

/* Is every (f;`c) of spec an aggregate the engine kernel computes into a new column of t?  It applies the base
 * aggregate q's f binds (its routing name) to each window, so where it answers it answers as q does, an empty window
 * the aggregate of an empty list (IsItQ 08_joins.q:99); where it declines, .Q.i.wj answers.  min and max keep to long
 * and float columns, the lanes ray_reduce_range folds. */
static int qj_wj_kernel_answers(ray_t* t, ray_t* qt, ray_t* spec) {
    static const char* const known[] = { "avg", "count", "dev", "first", "last", "max", "min", "stddev", "sum", "var",
                                         "var_pop" };
    ray_t** se = (ray_t**)ray_data(spec);
    for (int64_t a = 1; a < q_count(spec); a++) {
        ray_t** pe = se[a] && se[a]->type == RAY_LIST && q_count(se[a]) == 2 ? (ray_t**)ray_data(se[a]) : NULL;
        q_provenance_t p;
        if (!pe || !pe[1] || pe[1]->type != -RAY_SYM || !q_registry_provenance(pe[0], &p) || p.valence != Q_MONADIC ||
            !p.lower_name || ray_table_get_col(t, pe[1]->i64))
            return 0;
        int8_t ct = q_builtins_type_num(ray_table_get_col(qt, pe[1]->i64));
        if ((!strcmp(p.lower_name, "max") || !strcmp(p.lower_name, "min")) && ct != 7 && ct != 9) return 0;
        size_t k = 0;
        while (k < sizeof known / sizeof *known && strcmp(p.lower_name, known[k])) k++;
        if (k == sizeof known / sizeof *known) return 0;
    }
    return 1;
}

/* The engine call over prepared tables: the agg dict, the intervals, the special form. */
static ray_t* qj_wj_kernel(ray_t* kv, ray_t* w, ray_t* t, ray_t* qt, ray_t* spec, int mode) {
    ray_t** se = (ray_t**)ray_data(spec);
    /* agg dict from the (fnvalue; `col) pairs */
    int64_t na = q_count(spec) - 1;
    ray_t* dk = ray_sym_vec_new(RAY_SYM_W64, na > 0 ? na : 1);
    if (!dk || RAY_IS_ERR(dk)) return dk ? dk : q_err(QE_OOM);
    ray_t* dv = ray_list_new(na > 0 ? na : 1);
    if (RAY_IS_ERR(dv)) { ray_release(dk); return dv; }
    for (int64_t a = 0; a < na; a++) {
        ray_t** pe = (ray_t**)ray_data(se[a + 1]);
        q_provenance_t p;
        q_registry_provenance(pe[0], &p);
        int64_t col_id = pe[1]->i64;
        dk = ray_vec_append(dk, &col_id);
        if (!dk || RAY_IS_ERR(dk)) { ray_release(dv); return dk ? dk : q_err(QE_OOM); }
        ray_t* op = ray_sym(ray_sym_intern_runtime(p.lower_name, strlen(p.lower_name)));
        if (!op || RAY_IS_ERR(op)) { ray_release(dk); ray_release(dv); return op ? op : q_err(QE_OOM); }
        ray_t* cs = ray_sym(col_id);
        if (!cs || RAY_IS_ERR(cs)) { ray_release(op); ray_release(dk); ray_release(dv); return cs ? cs : q_err(QE_OOM); }
        ray_t* pair = ray_list_new(2);
        if (RAY_IS_ERR(pair)) { ray_release(op); ray_release(cs); ray_release(dk); ray_release(dv); return pair; }
        pair = ray_list_append(pair, op);
        if (!RAY_IS_ERR(pair)) pair = ray_list_append(pair, cs);
        ray_release(op);
        ray_release(cs);
        if (RAY_IS_ERR(pair)) { ray_release(dk); ray_release(dv); return pair; }
        dv = ray_list_append(dv, pair);
        ray_release(pair);
        if (RAY_IS_ERR(dv)) { ray_release(dk); return dv; }
    }
    ray_t* aggd = ray_dict_new(dk, dv);                    /* consumes both */
    if (!aggd || RAY_IS_ERR(aggd)) return aggd ? aggd : q_err(QE_TYPE);
    /* intervals: wrap (lo;hi) as a list-constructor application so the
     * special form's arg-eval rebuilds (not applies) it */
    ray_t** we = (ray_t**)ray_data(w);
    ray_t* lv = q_registry_list_value();                   /* borrowed */
    ray_t* iv = ray_list_new(3);
    if (RAY_IS_ERR(iv)) { ray_release(aggd); return iv; }
    iv = ray_list_append(iv, lv);
    if (!RAY_IS_ERR(iv)) iv = ray_list_append(iv, we[0]);
    if (!RAY_IS_ERR(iv)) iv = ray_list_append(iv, we[1]);
    if (RAY_IS_ERR(iv)) { ray_release(aggd); return iv; }
    ray_t* wargs[5] = { kv, iv, t, qt, aggd };
    ray_t* r = mode ? ray_window_join1_fn(wargs, 5)
                    : ray_window_join_fn(wargs, 5);
    ray_release(iv);
    ray_release(aggd);
    return r;
}

/* The window join over prepared tables: the engine kernel where it answers, else each window through .Q.i.wj.
 * Consumes kv. */
static ray_t* qj_wj_run(ray_t* kv, ray_t* w, ray_t* t, ray_t* qt, ray_t* spec, int mode) {
    ray_t* r = qj_wj_kernel_answers(t, qt, spec) ? qj_wj_kernel(kv, w, t, qt, spec, mode) : NULL;
    if (r && RAY_IS_ERR(r) && !strcmp(ray_err_code(r), "oom")) {
        ray_release(kv);
        return r;
    }
    if (r && RAY_IS_ERR(r)) {                              /* the kernel declined: a column or count it refuses */
        ray_error_free(r);
        r = NULL;
    }
    if (!r) {
        ray_t* m = ray_i64(mode);
        ray_t* args[6] = { m, kv, w, t, qt, spec };
        r = q_eval_apply_concrete(q_eval_apply_call_name(".Q.i.wj", 7, args, 6));
        ray_release(m);
    }
    ray_release(kv);
    return r;
}

static ray_t* qj_wj_named(ray_t** args, int64_t n, int mode) {
    if (n != 4) return q_err(QE_RANK);
    int64_t sym;
    ray_t* t = q_table_operand(args[2], &sym);
    return q_table_operand_set(args[2], sym, qj_wj_core(args[0], args[1], t ? t : args[2], args[3], mode));
}

ray_t* q_wj_wrap(ray_t** args, int64_t n)  { return qj_wj_named(args, n, 0); }
ray_t* q_wj1_wrap(ray_t** args, int64_t n) { return qj_wj_named(args, n, 1); }

/* ---- generic item access (joins wave) -------------------------------------
 * One boxed item of any sequence: strings iterate CHARS (1-char -RAY_STR
 * cells, string-model shim), atoms behave as 1-item lists.  Owned result. */
ray_t* q_join_item(ray_t* x, int64_t i) {
    if (x && (x->type == RAY_TABLE || x->type == RAY_ENUM)) return q_index_elem_at(x, i);   /* base at reads neither */
    ray_t* ia = ray_i64(i);
    ray_t* e = ray_at_fn(x, ia);
    ray_release(ia);
    return e;
}

ray_t* q_join_gen_item(ray_t* x, int64_t i) {
    if (x->type == -RAY_STR) return ray_str(ray_str_ptr(x) + i, 1);
    if (ray_is_atom(x)) { ray_retain(x); return x; }
    return q_join_item(x, i);
}

/* generic item count matching q_join_gen_item: q_count, except a dict is not a sequence (-1) */
int64_t q_join_gen_len(ray_t* x) {
    return x && x->type != RAY_DICT ? q_count(x) : -1;
}

static ray_t* join_core(ray_t* x, ray_t* y, int exclusive, int append);

/* `x,y` with the plain table on the left (`table_left`) or right read as what basics/glossary.md:769 calls it, the
 * list of its row dicts — q_list_uncollapse reads them off q_table_row_at, which keeps an enum column's domain. */
static ray_t* join_as_rows(ray_t* x, ray_t* y, int table_left) {
    ray_t* rows = q_list_uncollapse(table_left ? x : y);
    if (!rows || RAY_IS_ERR(rows)) return rows ? rows : q_err(QE_OOM);
    ray_t* out = table_left ? join_core(rows, y, 0, 0) : join_core(x, rows, 0, 0);
    ray_release(rows);
    return out;
}

/* `d,t` is `(enlist d),t` (basics/glossary.md:769), so the dict is the first row; a dict naming any column t lacks,
 * or lacking one t has, is 'mismatch (owner ruling 2026-10-04), never a null-filled row. */
static ray_t* join_dict_row(ray_t* x, ray_t* y) {
    ray_t* row = q_enlist_wrap(&x, 1);
    if (!row || RAY_IS_ERR(row)) return row ? row : q_err(QE_OOM);
    ray_t* out = q_type_is_table(row) && ray_table_ncols(row) == ray_table_ncols(y) ? join_core(row, y, 0, 0)
                                                                                    : q_err(QE_MISMATCH);
    ray_release(row);
    return out;
}

/* q `x,y` join — table , record-dict appends the record (ref/join.md +
 * ref/upsert.md: a simple table's Join of a matching record is the same
 * append upsert performs).  Joins wave: non-conforming table,table is
 * 'mismatch (ref/uj.md pins `s,t` -> 'mismatch; uj is the column-union
 * generalization); keyed,keyed is the uj upsert merge (ref/coalesce.md
 * `kt1,kt3`); dict,dict is the one dict write (q_index_dict_join, Join's
 * boxing law) on a copy; and a base-concat 'type on list-joinable operands
 * falls back to a GENERIC boxed list (kdb `,` never type-errors on a list
 * join — ref/join.md `1 2,"a"`); a plain table beside a non-row payload or
 * a non-dict list joins as its row dicts (join_as_rows).  Every other operand
 * pair delegates to base concat (register_binary("concat") == ray_concat_fn)
 * byte-identically.
 * `exclusive` is q_join_amend's word (below) that x may grow in place, `append` its word that this is `,:`. */
static ray_t* join_core(ray_t* x, ray_t* y, int exclusive, int append) {
    /* `()` is Join's IDENTITY (the seed the `,` accumulator starts from,
     * ref/accumulators.md:264) for EVERY container, not just the ones base
     * concat happens to accept: a table is a list of records and a dict a list
     * of entries, so joining zero of them leaves either unchanged.  Without it
     * `c:(); c,:t` (`.qunit.runNsTests`) and `c,:d` are 'type — the
     * dict pair reaching the bare-dict guard below.  An empty vector keeps its type the same way: `(),""` is "". */
    if (x && y) {
        ray_t* t = (x->type == RAY_LIST && q_count(x) == 0)   ? y
                 : (y->type == RAY_LIST && q_count(y) == 0)   ? x : NULL;
        /* boxing it through base concat cost ~40ns an item */
        int plain_vec = t && (ray_is_vec(t) || t->type == RAY_ENUM) && t->type != RAY_STR &&
                        !(t->attrs & RAY_ATTR_HAS_INDEX) && !q_attr_letter(t);
        if (plain_vec || q_type_is_table(t) || q_type_is_dict(t) || (q_type_is_iter(t) && q_count(t) == 0)) {
            ray_retain(t);
            return t;
        }
    }
    if (q_type_is_keyed(x) && q_type_is_keyed(y))
        return table_upsert(x, y, exclusive, 1, 1);   /* strict, y's OWN columns update (ref/join.md:140,274) */
    if (q_type_is_table(x) && y && !append && !q_type_is_table(y) && !q_type_is_dict(y)) {
        /* Plain `,` on a payload the row law will not read falls back to basics/glossary.md:769's other reading of
         * x, the list of its row dicts (owner ruling 2026-09-23); a bare ATOM is never a row even where the
         * 1-column upsert would take it.  `,:` is Append, which DOES read records off a list (ref/join.md:280). */
        if (!ray_is_atom(y)) {
            ray_t* r = q_join_table_upsert(x, y, exclusive);
            if (!q_err_is(r, QE_TYPE) && !q_err_is(r, QE_LENGTH) && !q_err_is(r, QE_MISMATCH)) return r;
            q_err_drop();                                 /* the rejection is ours to discard, payload and block */
            ray_error_free(r);
        }
        return join_as_rows(x, y, 1);
    }
    if (q_type_is_table(y) && x && !q_type_is_table(x) && !q_type_is_dict(x))
        return join_as_rows(x, y, 0);                 /* the same reading on the right: `(1;2),([]a:1 2)` is 4 items */
    if ((q_type_is_table(x) || q_type_is_keyed(x)) && y)
        return table_upsert(x, y, exclusive, 0, append);   /* plain `,` joins columns as lists: ref/join.md:33,107 */
    if (q_type_is_plain_dict(x) && q_type_is_table(y))
        return join_dict_row(x, y);
    /* A bare dict joins ONLY with a dict (ref/join.md: `10,d` -> 'type; base
     * concat would wrongly DISTRIBUTE the scalar over the dict's values). */
    if (q_type_is_plain_dict(x) != q_type_is_plain_dict(y)) return q_err(QE_TYPE);
    if (q_type_is_plain_dict(x)) {
        ray_retain(x);                                /* the value form: the write lands on a copy */
        ray_t* r = q_index_dict_join(x, y, 0);
        if (RAY_IS_ERR(r)) ray_release(x);
        return r;
    }
    ray_t* r = ray_concat_fn(x, y);
    if (r && !RAY_IS_ERR(r)) {
        /* `()` is Join's IDENTITY and identity must not retype: base concat
         * boxes the untyped empty into the result, so `(),2` came back 0h
         * where kdb says 7h.  That is the seed the `,` accumulator starts from
         * (ref/accumulators.md:264), so every partial inherited the boxing.
         * The collapse home already leaves mixed lists (`1 2,"a"`) alone. */
        ray_t* c = q_list_collapse(r);
        ray_release(r);
        if (!x || (!ray_is_vec(x) && x->type != RAY_LIST)) return c;
        return q_attr_append_keep(q_attr_letter(x), q_count(x),
                                  q_attr_index_clone(x), c);   /* the retention law; consumes c */
    }
    if (!x || !y) return r;
    /* boxed-list fallback (ref/join.md:33 "The result is a vector if both
     * arguments are vectors or atoms of the same type; otherwise a mixed
     * list").  Only 'type boxes — an enum-domain 'cast stays an error.  `,:`
     * Append onto a typed vector is type-strict instead: q_join_amend (below)
     * refuses before it gets here. */
    int64_t nx = q_join_gen_len(x), ny = q_join_gen_len(y);
    const char* cls = r ? q_err_class(r) : NULL;  /* base errors carry no q_err stamp */
    if (nx < 0 || ny < 0 || !cls || strcmp(cls, "type") ||
        q_type_is_dict(x) || q_type_is_dict(y) ||
        q_type_is_table(x) || q_type_is_table(y))
        return r;                          /* keep the base error */
    /* r is the 'type that chose the boxed list: ray_release never frees an error */
    ray_t* out = ray_list_new(nx + ny > 0 ? nx + ny : 1);
    if (RAY_IS_ERR(out)) { ray_error_free(r); return out; }
    for (int64_t i = 0; i < nx + ny; i++) {
        ray_t* e = (i < nx) ? q_join_gen_item(x, i) : q_join_gen_item(y, i - nx);
        if (!e || RAY_IS_ERR(e)) {
            ray_release(out);
            if (e) { ray_error_free(r); return e; }
            return r;
        }
        out = ray_list_append(out, e);
        ray_release(e);
        if (RAY_IS_ERR(out)) { ray_error_free(r); return out; }
    }
    ray_error_free(r);
    return out;
}

/* Plain `,` ONLY: a 0-row table, keyed or not, beside a table is Join's identity — the other side AS-IS, before any
 * column-name or type comparison (owner ruling 2026-09-13).  `,:` is the insert law (ref/join.md:154 "major
 * differences … must match the types of the columns in x"), so it, insert and upsert CAST instead. */
static ray_t* join_grows(ray_t* x, ray_t* y);
static ray_t* join_grow_run(ray_t** px, ray_t* pv);

/* fn is the kernel x may have been offered to (q_eval_apply_gives), NULL for none.  x is asked for only where it is
 * known to grow as it stands — a vector or general list Join would not collapse, a plain table — and never beside
 * an enum, whose domain is read by a name the park would hide. */
static ray_t* join_wrap(ray_t* x, ray_t* y, void* fn) {
    if ((q_type_is_table(x) || q_type_is_keyed(x)) && (q_type_is_table(y) || q_type_is_keyed(y))) {
        ray_t* t = q_count(x) == 0 ? y : q_count(y) == 0 ? x : NULL;
        if (t) { ray_retain(t); return t; }
    }
    if (!q_enum_is(x) && !q_enum_is(y)) {
        int offered = q_eval_apply_offered && fn && x && q_eval_apply_offers(x, fn);
        ray_t* pv = offered && !q_list_collapses(x) ? join_grows(x, y) : NULL;
        if (pv && RAY_IS_ERR(pv)) return pv;
        ray_t** own = pv || (offered && x->type == RAY_TABLE) ? q_eval_apply_gives(x, fn) : NULL;
        if (!pv || !own) {
            if (pv) ray_release(pv);
            return join_core(x, y, own != NULL, 0);
        }
        ray_t* r = join_grow_run(own, pv);
        if (!RAY_IS_ERR(r)) *own = NULL;
        return r;
    }
    /* `()` is Join's identity, so (),e is e (owner 2026-12-08); else ref/join.md:58-86: one domain joins as its
     * positions and stays enumerated, two atoms of different kinds are a general list, a list beside anything else
     * de-enumerates */
    ray_t* e = q_enum_is(x) ? x : y;
    if (q_type_is_empty_list(e == x ? y : x)) return ray_is_atom(e) ? q_enlist_wrap(&e, 1) : (ray_retain(e), e);
    int same = q_enum_is(x) && q_enum_is(y) && q_enum_domain(x) == q_enum_domain(y);
    if (!same && ray_is_atom(x) && ray_is_atom(y)) return join_core(x, y, 0, 0);
    ray_t* m[2];
    ray_t* r = q_enum_meet(x, y, 0, m);
    if (r) return r;
    r = join_core(m[0], m[1], 0, 0);
    ray_release(m[0]);
    ray_release(m[1]);
    return same ? q_enum_stamp(r, q_enum_domain(x)) : r;
}

ray_t* q_join_wrap(ray_t* x, ray_t* y) { return join_wrap(x, y, (void*)(uintptr_t)q_join_wrap); }

/* A vector or general list at rc 1 takes y in the slack its buddy block already holds, through the index home.
 * What is Join's own stays here: an atom is one item, and `()` is Join's identity (`x:(); x,:1` is 7h).  A STR
 * vector is storage for a general list of strings, never grown here.  NULL = not growable here; on error *px is x
 * at its old length. */
ray_t* q_join_grow_inplace(ray_t** px, ray_t* y) {
    ray_t* pv = *px && (*px)->rc == 1 ? join_grows(*px, y) : NULL;
    return !pv || RAY_IS_ERR(pv) ? pv : join_grow_run(px, pv);
}

/* What x takes of y where it stands: y as a run of x's own kind (an atom is one item), owned.  NULL: not growable
 * here. */
static ray_t* join_grows(ray_t* x, ray_t* y) {
    if (!x || !y || (x->type == RAY_LIST && q_count(x) == 0)) return NULL;
    ray_t* pv = y;
    if (x->type == RAY_LIST && ray_is_atom(y) && !q_type_is_str_atom(y)) pv = ray_list_append(ray_list_new(1), y);
    else if ((ray_is_vec(x) || x->type == RAY_ENUM) && y->type == -x->type) pv = q_enlist_wrap(&y, 1);
    else ray_retain(y);
    if (!pv || RAY_IS_ERR(pv) || q_index_growable(x, pv)) return pv;
    ray_release(pv);
    return NULL;
}

/* x, held alone, takes the run pv (join_grows; consumed) through the index home: x, which may have moved, or the
 * error with *px x at its old length. */
static ray_t* join_grow_run(ray_t** px, ray_t* pv) {
    ray_t* x = *px;
    int64_t nx = q_count(x);
    uint8_t was = x->attrs;
    ray_t* r = q_index_grow(&x, pv);
    if (r) q_index_ungrow(x, nx, was);
    else r = x;
    *px = x;
    ray_release(pv);
    return r;
}

/* Plain `,` on a value the caller owns outright — `x[i],:y` is `x[i]: x[i],y` (ref/assign.md:113), the base form,
 * so no Append law here: a vector or general list grows where it stands, everything else is q_join_wrap's answer.
 * Consumes *px on success; on error *px is the caller's, unchanged in length. */
ray_t* q_join_grow(ray_t** px, ray_t* y) {
    ray_t* r = q_join_grow_inplace(px, y);
    if (r) return r;
    r = q_join_wrap(*px, y);
    if (r && !RAY_IS_ERR(r)) ray_release(*px);
    return r;
}

/* One step acc,e of Join Over, consuming acc.  It grows in place, except that an enum takes Join's enum law.  A
 * hole is an item here, never an elision (`raze 10#enlist mv`, function/projection). */
static ray_t* raze_step(ray_t* acc, ray_t* e) {
    ray_t* r;
    if ((q_enum_is(acc) || q_enum_is(e)) && !Q_IS_HOLE(e)) {
        r = q_join_wrap(acc, e);
    } else {
        r = q_join_grow(&acc, e);
        if (r && !RAY_IS_ERR(r)) return r;
    }
    ray_release(acc);
    return r ? r : q_err(QE_TYPE);
}

/* q `raze x` IS `,/` (ref/over.md:91): `,/` applied as a unary monomorphizes here for every shape, so this one
 * body answers both, and answers as the fold (),x[0],x[1],... (accumulators.md Unary application). */
ray_t* q_raze_wrap(ray_t* x) {
    if (x->type == RAY_DICT) return q_raze_wrap(ray_dict_vals(x));
    int simple = q_type_is_iter(x) && x->type != RAY_LIST && x->type != RAY_TABLE;
    if (q_type_is_iter(x) && q_count(x) == 0 && (!simple || x->type == RAY_STR)) return ray_list_new(0);
    /* a simple vector, empty included, is its own fold (owner 2026-10-04: `raze ""` is `""`); keeping its
     * attribute is the one liberty, and `~` cannot see it */
    if (simple) {
        ray_retain(x);
        return x;
    }
    /* one fixed-width type throughout: the fold is the plain concatenation, which the kernel presizes; an enum
     * item instead takes q_join_wrap's enum law through raze_step */
    ray_t* fast = x->type == RAY_LIST && !q_enum_is(((ray_t**)ray_data(x))[0]) ? ray_raze_presized(x) : NULL;
    if (fast) return fast;
    ray_t* acc = ray_list_new(0);
    if (RAY_IS_ERR(acc)) return acc;
    if (!q_type_is_iter(x)) return raze_step(acc, x);
    int64_t n = q_count(x);
    for (int64_t i = 0; i < n && !RAY_IS_ERR(acc); i++) {
        ray_t* e = q_index_elem_at(x, i);
        if (!e || RAY_IS_ERR(e)) { ray_release(acc); return e ? e : q_err(QE_TYPE); }
        acc = raze_step(acc, e);
        ray_release(e);
    }
    return acc;
}

/* `x,:y` on a name — the Append law (ref/join.md `,:`: `s,:5f` is 'type where `s,5f` boxes; an EMPTY payload is
 * the identity whatever its type, as plain `,` answers it; a STR vector is a list of strings, exempt), checked
 * BEFORE any write so *px is untouched for the caller's unpark; then the rank rule (ref/join.md:192), decided for
 * EVERY general list, shared or exclusive, so both agree: x one rank above y enlists y.  Exclusive (the caller
 * parked x's name and so holds its only ref) lets a vector, a general list or a plain table grow in the slack its
 * buddy block already holds, consuming *px.  Exclusivity is the CALLER'S assertion, never inferred from a
 * refcount: a borrowed arg at rc 1 may be the sole element of a list that owns it. */
ray_t* q_join_amend(ray_t** px, ray_t* y, int exclusive) {
    ray_t* x = *px;
    if (q_type_is_plain_dict(x) && q_type_is_plain_dict(y)) {   /* 1: Append's strict law */
        ray_t* yk = ray_dict_keys(y);
        ray_t* yv = ray_dict_vals(y);
        ray_t* yd = y;
        /* `cols!`sym` appends as every key mapped to the symbol; only this door reads it so (owner 2026-10-03) */
        if (yk && yv && yk->type == RAY_SYM && yv->type == -RAY_SYM) {
            ray_t* n = ray_i64(q_count(yk));
            ray_t* filled = q_take_wrap(n, yv);
            ray_release(n);
            if (RAY_IS_ERR(filled)) return filled;
            yd = q_bang(yk, filled);
            ray_release(filled);
            if (RAY_IS_ERR(yd)) return yd;
        }
        if (!exclusive) ray_retain(x);
        ray_t* r = q_index_dict_join(x, yd, 1);
        if (!exclusive && RAY_IS_ERR(r)) ray_release(x);
        if (yd != y) ray_release(yd);
        return r;
    }
    int pair = x && y && ray_is_vec(x) && q_type_widens(x->type, y->type);
    if (x && y && ray_is_vec(x) && x->type != RAY_STR && y->type != x->type && y->type != -x->type && !pair &&
        !((y->type == RAY_LIST || ray_is_vec(y)) && q_count(y) == 0))
        return q_err(QE_TYPE);
    ray_t* py = pair ? q_dollar_cast(x->type, y) : y;
    if (pair && (!py || RAY_IS_ERR(py))) return py ? py : q_err(QE_OOM);
    /* `()` has no first element to rank, so it appends nothing (uqf dag.q:256 `lines,:f each ext` on an empty ext) */
    int none = y && y->type == RAY_LIST && q_count(y) == 0;
    if (x && y && !none && (x->type == RAY_LIST || x->type == RAY_STR) && q_count(x) > 0 &&
        q_index_rank(x) == q_index_rank(y) + 1) {
        py = ray_enlist_fn(&y, 1);
        if (!py || RAY_IS_ERR(py)) return py ? py : q_err(QE_OOM);
    }
    ray_t* r = exclusive ? q_join_grow_inplace(px, py) : NULL;
    if (!r) {
        r = join_core(*px, py, exclusive, 1);
        if (exclusive && r && !RAY_IS_ERR(r)) ray_release(*px);
    }
    if (py != y) ray_release(py);
    return r;
}
