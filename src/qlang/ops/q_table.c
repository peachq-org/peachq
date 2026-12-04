/* ops/q_table.c — the table primitives (flatten / row-at / map-cols / the
 * q_table.h family seam) and the shape verbs built on them:
 * flip, keys, xkey, xgroup, group, ungroup, cols, meta, fkeys.
 *
 * The rest of the family lives alongside: q_insert.c (insert/upsert),
 * q_setops.c (distinct/union/inter/except/cross), q_join.c (`,`), and the
 * name-facing `key`/`set` in q_env.c.
 *
 * Keyed tables are built over the keyed primitives (q_type_is_keyed,
 * q_table_flatten, q_bang_enkey) — NEVER duplicated (the #56 failure mode).
 * Row equality is boxed q-match compare: O(n^2) at test scale by design
 * (single-home principle; SIMD paths belong to the engine). */
#define _POSIX_C_SOURCE 200809L
#include "qlang/q_count.h"
#include "qlang/q_registry_internal.h"
#include "qlang/base/q_err.h"
#include "qlang/base/q_classic.h"
#include "qlang/base/q_type.h"       /* q_type_is_keyed / q_type_is_dense_group_col / q_type_is_iter */
#include "qlang/q_builtins.h"   /* q_ty_char — meta column letters */
#include "qlang/q_env.h"
#include "qlang/ops/q_table.h"
#include "qlang/ops/q_bang.h"   /* q_bang_enkey — xkey's keying primitive; q_bang — the dicts flip's K!T arm builds */
#include "qlang/ops/q_dollar.h" /* q_dollar_cast — the row-append home's int<->long leniency */
#include "qlang/ops/q_index.h"  /* q_index_at / q_index_elem_at — group's key gathers */
#include "qlang/eval/q_eval.h"  /* q_eval_apply_value — plain `,` joins a column with q's own `,` */
#include "qlang/io/q_splay.h"   /* q_splay_table_path / q_splay_flip — the flip law's two directions */
#include "qlang/io/q_provider.h" /* the flip pair; carrier cols from the snapshot, meta via hooks */
#include "qlang/io/q_io.h"      /* q_io_is_fsym / q_io_resource_table — cols and meta of a decoded resource */
#include "lang/internal.h"      /* ray_group_fn */
#include "vec/vec.h"
#include "ops/idxop.h"          /* ray_index_group_rows — group's per-key rows off the attribute index */
#include "ops/ops.h"            /* agg_group_keys — the one dense group core */
#include "table/sym.h"          /* ray_sym_intern_runtime, ray_sym_vec_cell, RAY_SYM_W64 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

/* THE per-column table walk: apply `colfn` to each column (borrowed), add the
 * owned result under the same name; first error aborts + propagates.  rc-careful
 * (colfn result released after add); colfn owns any lazy-materialization. */
ray_t* q_table_map_cols(ray_t* (*colfn)(void* ctx, ray_t* col), void* ctx, ray_t* t) {
    int64_t nc = ray_table_ncols(t);
    ray_t* out = ray_table_new(nc);
    for (int64_t c = 0; c < nc; c++) {
        ray_t* col = ray_table_get_col_idx(t, c);          /* borrowed */
        ray_t* r = colfn(ctx, col);
        if (!r || RAY_IS_ERR(r)) {
            ray_release(out);
            return r ? r : q_err(QE_TYPE);
        }
        out = ray_table_add_col(out, ray_table_col_name(t, c), r);
        ray_release(r);
    }
    return out;
}

/* Flatten a plain-or-keyed table to a single plain table (key cols then value
 * cols).  Returns owned.  A deferred splay a verb reached by NAME (meta`t) is mapped here, for that verb. */
ray_t* q_table_flatten(ray_t* y) {
    if (y->type == RAY_TABLE) {
        ray_t* m = q_splay_deferred_map(y, NULL);
        if (m) return m;
        ray_retain(y);
        return y;
    }
    ray_t* kt = ray_dict_keys(y);          /* borrowed */
    ray_t* vt = ray_dict_vals(y);          /* borrowed */
    int64_t knc = ray_table_ncols(kt), vnc = ray_table_ncols(vt);
    ray_t* out = ray_table_new(knc + vnc > 0 ? knc + vnc : 1);
    for (int64_t c = 0; c < knc && !RAY_IS_ERR(out); c++)
        out = ray_table_add_col(out, ray_table_col_name(kt, c), ray_table_get_col_idx(kt, c));
    for (int64_t c = 0; c < vnc && !RAY_IS_ERR(out); c++)
        out = ray_table_add_col(out, ray_table_col_name(vt, c), ray_table_get_col_idx(vt, c));
    return out;
}

/* Borrow-or-collapse a dict's VALUES for a kernel call: a typed vector passes
 * through BORROWED (*owned=0); a boxed list collapses (q_list_collapse, owned
 * result, *owned=1) so homogeneous literal dicts hit the typed kernels.
 * Caller releases iff *owned.  NULL on a malformed dict. */
ray_t* q_table_dict_vals(ray_t* d, int* owned) {
    *owned = 0;
    ray_t* vals = ray_dict_vals(d);              /* borrowed accessor */
    if (!vals) return NULL;
    if (vals->type == RAY_LIST) {
        ray_t* c = q_list_collapse(vals);        /* owned */
        if (c && !RAY_IS_ERR(c)) { *owned = 1; return c; }
        if (c) ray_release(c);
        return vals;                             /* uncollapsible: borrowed */
    }
    return vals;
}

/* Extract symbol ids from a -RAY_SYM atom / RAY_SYM vector / LIST of sym
 * atoms.  Returns count, or -1 on a non-symbol operand.  cap-bounded. */
static int64_t sym_ids(ray_t* x, int64_t* out, int64_t cap) {
    if (!x) return -1;
    if (x->type == -RAY_SYM) { if (cap < 1) return -1; out[0] = x->i64; return 1; }
    if (x->type == RAY_SYM) {
        int64_t n = q_count(x);
        if (n > cap) return -1;
        for (int64_t i = 0; i < n; i++) {
            /* borrowed domain atom — never released (table/sym.h) */
            ray_t* s = ray_sym_vec_cell(x, i);
            out[i] = s ? ray_sym_intern_runtime(ray_str_ptr(s), ray_str_len(s)) : 0;
        }
        return n;
    }
    if (x->type == RAY_LIST) {
        int64_t n = q_count(x);
        if (n > cap) return -1;
        ray_t** e = (ray_t**)ray_data(x);
        for (int64_t i = 0; i < n; i++) {
            if (!e[i] || e[i]->type != -RAY_SYM) return -1;
            out[i] = e[i]->i64;
        }
        return n;
    }
    return -1;
}

/* Column index of name id in table t, or -1. */
int64_t q_table_col_index(ray_t* t, int64_t nm) {
    int64_t nc = ray_table_ncols(t);
    for (int64_t c = 0; c < nc; c++)
        if (ray_table_col_name(t, c) == nm) return c;
    return -1;
}

/* Reorder a plain table: the named columns first (in given order), the rest
 * in original order.  'length when a name is missing.  Returns owned. */
static ray_t* table_reorder(ray_t* t, const int64_t* names, int64_t n) {
    int64_t nc = ray_table_ncols(t);
    ray_t* out = ray_table_new(nc > 0 ? nc : 1);
    for (int64_t i = 0; i < n && !RAY_IS_ERR(out); i++) {
        int64_t c = q_table_col_index(t, names[i]);
        if (c < 0) { ray_release(out); return q_err(QE_LENGTH); }
        out = ray_table_add_col(out, names[i], ray_table_get_col_idx(t, c));
    }
    for (int64_t c = 0; c < nc && !RAY_IS_ERR(out); c++) {
        int64_t nm = ray_table_col_name(t, c);
        int used = 0;
        for (int64_t i = 0; i < n; i++) if (names[i] == nm) { used = 1; break; }
        if (!used) out = ray_table_add_col(out, nm, ray_table_get_col_idx(t, c));
    }
    return out;
}

/* ===== universal table row indexing (uniform-structure-dispatch stage 0) ===
 * THE row-access primitive behind t[i] / t[indexvector] / each-over-rows /
 * count-drop and sublist row slices.  Base ray_at's table arms error on char
 * columns ('type) and out-of-range rows ('domain); the q law
 * (basics/application.md "Indexing out of bounds") is null-fill: a miss
 * yields the typed null of each column (char -> the blank " "; LIST -> the
 * null of the first item's type).  The vector arm is qj_table_gather_idx
 * (ops/q_join.c) — ONE gather home for joins, funsql scatters and row
 * indexing alike. */

/* t[row] -> the ROW DICT.  An out-of-range/negative/null row (miss) yields
 * the typed all-null row.  Values collapse like kdb row dicts do (a uniform
 * table's row has a typed vector value, not a boxed list). */
ray_t* q_table_row_at(ray_t* t, int64_t row) {
    int64_t nc = ray_table_ncols(t);
    int64_t nr = q_count(t);
    int hit = row >= 0 && row < nr;
    ray_t* names = ray_vec_new(RAY_SYM, nc > 0 ? nc : 1);
    if (!names || RAY_IS_ERR(names)) return names ? names : q_err(QE_OOM);
    names->len = nc;
    int64_t* nd = (int64_t*)ray_data(names);
    ray_t* vals = ray_list_new(nc > 0 ? nc : 1);
    if (!vals || RAY_IS_ERR(vals)) { ray_release(names); return vals ? vals : q_err(QE_OOM); }
    for (int64_t c = 0; c < nc; c++) {
        nd[c] = ray_table_col_name(t, c);
        ray_t* col = ray_table_get_col_idx(t, c);            /* borrowed */
        ray_t* cell;
        if (col && col->type == -RAY_STR) {                  /* char column: one byte = one row */
            cell = (hit && row < (int64_t)ray_str_len(col))
                 ? ray_str(ray_str_ptr(col) + row, 1)
                 : ray_str(" ", 1);                          /* the char null is the blank */
        } else if (col && col->type == RAY_LIST) {
            if (hit && row < q_count(col)) {
                cell = ((ray_t**)ray_data(col))[row];
                ray_retain(cell);
            } else {
                /* miss: the index miss law, which builds no null for a STR-atom item (a string): that is the empty
                 * string; a () column has no item type, so its row reads as atoms (::), the join-rank convention */
                ray_t** e = (ray_t**)ray_data(col);
                if (q_count(col) == 0) {
                    ray_retain(RAY_NULL_OBJ);
                    cell = RAY_NULL_OBJ;
                } else if (e[0] && e[0]->type == -RAY_STR) {
                    cell = ray_str("", 0);
                } else {
                    ray_t* ix = ray_i64(nr);
                    cell = q_index_at(col, &ix, 1);
                    ray_release(ix);
                }
            }
        } else if (col) {                                    /* typed vector: ray_at null-fills a miss */
            cell = q_join_item(col, row);
        } else {
            ray_release(names); ray_release(vals);
            return q_err(QE_TYPE);
        }
        if (!cell || RAY_IS_ERR(cell)) { ray_release(names); ray_release(vals); return cell ? cell : q_err(QE_TYPE); }
        vals = ray_list_append(vals, cell);
        ray_release(cell);
        if (RAY_IS_ERR(vals)) { ray_release(names); return vals; }
    }
    ray_t* cv = q_list_collapse(vals);
    ray_release(vals);
    if (!cv || RAY_IS_ERR(cv)) { ray_release(names); return cv ? cv : q_err(QE_TYPE); }
    return ray_dict_new(names, cv);                          /* consumes both */
}

/* t[idx] dispatcher over the single-home gather: an integer ATOM is the row
 * dict, an integer VECTOR is a row gather (misses null-filled).  Returns
 * NULL to DECLINE any other index shape — the caller keeps its historic
 * path (sym -> column access, boxed lists, errors); a sym naming a column of rows re-collapses. */
ray_t* q_table_at(ray_t* t, ray_t* idx) {
    if (!t || t->type != RAY_TABLE || !idx) return NULL;
    if (idx->type == -RAY_SYM) {   /* a column stored as its rows reads back as their table (kx: t`m 98h, exec 0h) */
        ray_t* col = ray_table_get_col(t, idx->i64);
        return q_type_is_row_list(col) ? q_list_collapse(col) : NULL;
    }
    if (ray_is_atom(idx)) {
        if (!q_type_int_index_width((int8_t)-idx->type)) return NULL;
        return q_table_row_at(t, as_i64(idx));               /* int/temporal nulls land <0 -> miss */
    }
    int w = ray_is_vec(idx) ? q_type_int_index_width(idx->type) : 0;
    if (!w) return NULL;
    int64_t n = q_count(idx);
    int64_t nr = q_count(t);
    if (w == 8) {               /* an 8-byte null is NULL_I64 < 0: an all-in-range vector is its own gather map */
        const int64_t* lp = (const int64_t*)ray_data(idx);
        int64_t i = 0;
        while (i < n && lp[i] >= 0 && lp[i] < nr) i++;
        if (i == n) return qj_table_gather_idx(t, lp, n);
    }
    int64_t* ids = (int64_t*)malloc((size_t)(n > 0 ? n : 1) * sizeof(int64_t));
    if (!ids) return q_err(QE_WSFULL);
    for (int64_t i = 0; i < n; i++) {
        int64_t v;
        switch (w) {                                         /* width, never tag (spec §2.2) */
        case 8: v = ((int64_t*)ray_data(idx))[i]; break;
        case 4: v = ((int32_t*)ray_data(idx))[i]; break;
        case 2: v = ((int16_t*)ray_data(idx))[i]; break;
        default: v = ((uint8_t*)ray_data(idx))[i]; break;
        }
        /* normalize EVERY miss (bitmap null, sentinel null <0, out-of-range)
         * to the gather's documented miss encoding idx[i] < 0 — never lean
         * on the boxed path's incidental out-of-range handling */
        if (v < 0 || v >= nr || ray_vec_is_null(idx, i)) v = -1;
        ids[i] = v;
    }
    ray_t* r = qj_table_gather_idx(t, ids, n);
    free(ids);
    return r;
}

/* The row-append's column from a run of record cells: an atom run types the column (`meta u` after the first
 * insert into `()`), but a run of DICTS stays the general list it is — the list->table collapse belongs to
 * enlist/literal construction, never to insert/upsert (owner ruling 2026-09-18; TorQ stpmeta.q:38 upserts a
 * differently-keyed dict per row into `schema:()`) — and a table column is stored as rows anyway (q_table_col_rows).
 * q_list_collapse's contract: borrows, owned result. */
static ray_t* rows_col(ray_t* cells) {
    if (q_type_is_row_list(cells)) { ray_retain(cells); return cells; }
    return q_list_collapse(cells);
}

ray_t* q_table_col_rows(ray_t* col) {
    if (col && col->type == RAY_TABLE && q_count(col) > 0) return q_list_uncollapse(col);
    if (col) ray_retain(col);
    return col;
}

/* Per-column boxed accumulators into a table named by the sym ids `names`, each run
 * through `collapse` (q_list_collapse, or the row-append's rows_col).  CONSUMES
 * every accs[c] — an entry that IS an error propagates as the result — so a
 * caller never unwinds them by hand.  Owned. */
ray_t* q_table_cols_from_accs(const int64_t* names, ray_t** accs, int64_t nc, ray_t* (*collapse)(ray_t*)) {
    ray_t* out = ray_table_new(nc > 0 ? nc : 1);
    for (int64_t c = 0; c < nc; c++) {
        ray_t* a = accs[c];
        ray_t* cc;
        if (!a) cc = q_err(QE_OOM);
        else if (RAY_IS_ERR(a)) cc = a;
        else { cc = collapse(a); ray_release(a); }
        if (RAY_IS_ERR(out)) {
            if (cc && cc != out) ray_release(cc);
        } else if (!cc || RAY_IS_ERR(cc)) {
            ray_release(out);
            out = cc ? cc : q_err(QE_OOM);
        } else {
            out = ray_table_add_col(out, names[c], cc);
            ray_release(cc);
        }
    }
    return out;
}

/* First-occurrence row grouping over the FIRST ncmp columns: fills gid[nr] with
 * each row's group id, rep[ng] with each group's first row; returns the group
 * count, -1 on failure.  Dense-hashed through the one group core
 * (agg_group_keys) when every compared column qualifies, else each row's group is
 * its first occurrence, the key columns' self-Find — THE grouping home for `group`,
 * `xgroup` and row dedup alike. */
/* A boxed key column as each row's first equal row, under the cell law the self-Find below applies to it, so the
 * dense core groups it as that Find would.  NULL (the Find answers) for a hole, or a cell that misses itself. */
static ray_t* boxed_first_rows(ray_t* col) {
    int64_t n = q_count(col);
    if (q_list_has_hole(col)) return NULL;
    ray_t* f = ray_find_rows_fn(&col, &col, 1, n, q_match_exact);
    if (f && !RAY_IS_ERR(f) && !(f->attrs & RAY_ATTR_HAS_NULLS)) return f;
    if (f && RAY_IS_ERR(f)) ray_error_free(f);
    else if (f) ray_release(f);
    return NULL;
}

int64_t q_table_row_groups(ray_t* t, int64_t ncmp, int64_t* gid, int64_t* rep) {
    int64_t nr = q_count(t);
    int64_t ng = 0;
    int dense = ncmp >= 1 && ncmp <= 16 && nr > 0;
    /* an ENUM key column groups by its POSITIONS (owner amendment 2026-08-22:
     * no decay through the domain) — the i64 lane the dense core already
     * hashes; a boxed one by its first equal rows; sub[] holds those columns to release. */
    ray_t* sub[16] = { 0 };
    int64_t nsub = ncmp <= 16 ? ncmp : 0;   /* sub[] never fills past dense's cap */
    for (int64_t c = 0; c < ncmp && dense; c++) {        /* a lone boxed key: the self-Find below IS its answer */
        ray_t* col = ray_table_get_col_idx(t, c);
        dense = col && (col->type == RAY_ENUM || (col->type == RAY_LIST && ncmp > 1) || q_type_is_dense_group_col(col));
    }
    for (int64_t c = 0; c < ncmp && dense; c++) {
        ray_t* col = ray_table_get_col_idx(t, c);
        if (col && col->type == RAY_ENUM) {
            sub[c] = q_enum_positions(col);
            if (!sub[c] || RAY_IS_ERR(sub[c])) {
                if (sub[c]) ray_error_free(sub[c]);
                sub[c] = NULL;
                dense = 0;
                break;
            }
            col = sub[c];
        } else if (col && col->type == RAY_LIST) {
            sub[c] = boxed_first_rows(col);
            col = sub[c];
        }
        dense = q_type_is_dense_group_col(col);
    }
    if (dense) {
        ray_t* kcols[16];
        for (int64_t c = 0; c < ncmp; c++)
            kcols[c] = sub[c] ? sub[c] : ray_table_get_col_idx(t, c);
        agg_groups_t g;
        int bad = agg_group_keys(kcols, (uint8_t)ncmp, nr, &g) != 0;
        for (int64_t c = 0; c < nsub; c++)
            if (sub[c]) ray_release(sub[c]);
        if (bad) return -1;
        for (int64_t r = 0; r < nr; r++) gid[r] = (int64_t)g.gids[r];
        ng = g.ngroups;
        for (int64_t j = 0; j < ng; j++) rep[j] = g.first_row[j];
        agg_groups_free(&g);
        return ng;
    }
    for (int64_t c = 0; c < nsub; c++)
        if (sub[c]) ray_release(sub[c]);
    if (nr == 0) return 0;
    ray_t* keys = ray_table_new(ncmp > 0 ? ncmp : 1);
    for (int64_t c = 0; c < ncmp && !RAY_IS_ERR(keys); c++) {
        char nm[24];                                   /* Find pairs columns by name: a duplicate name must not alias */
        int len = snprintf(nm, sizeof nm, "c%lld", (long long)c);
        keys = ray_table_add_col(keys, ray_sym_intern_runtime(nm, (size_t)len), ray_table_get_col_idx(t, c));
    }
    ray_t* f = RAY_IS_ERR(keys) || ncmp < 1 ? NULL : q_search_find(keys, keys);
    if (!RAY_IS_ERR(keys)) ray_release(keys);
    if (!f || RAY_IS_ERR(f) || f->type != RAY_I64 || q_count(f) != nr) { if (f) ray_release(f); return -1; }
    const int64_t* fi = (const int64_t*)ray_data(f);
    for (int64_t r = 0; r < nr; r++) {
        if (fi[r] >= 0 && fi[r] < r) gid[r] = gid[fi[r]];
        else { rep[ng] = r; gid[r] = ng++; }
    }
    ray_release(f);
    return ng;
}

/* n copies of `a` as a column (broadcast helper). */
ray_t* q_table_bcast_col(ray_t* a, int64_t n) {
    if (n == 0 && a && a->type < 0 && a->type != -RAY_ENUM && a->type != -RAY_STR)
        return q_type_empty((int8_t)-a->type);       /* no cell to collapse: 0#atom keeps the atom's type */
    ray_t* l = ray_list_new(n > 0 ? n : 1);
    if (RAY_IS_ERR(l)) return l;
    for (int64_t i = 0; i < n; i++) {
        l = ray_list_append(l, a);
        if (RAY_IS_ERR(l)) return l;
    }
    ray_t* c = rows_col(l);
    ray_release(l);
    return c;
}

/* Typed null cell matching a column's element type (missing-column fill). */
static ray_t* null_cell_like(ray_t* col) {
    if (!col) { ray_retain(RAY_NULL_OBJ); return RAY_NULL_OBJ; }
    int8_t t = col->type;
    if (t == RAY_ENUM || t == -RAY_ENUM) return q_enum_null_atom(q_enum_domain(col));
    if (t == RAY_SYM || t == -RAY_SYM) return ray_sym(ray_sym_intern_runtime("", 0));
    if (t == -RAY_STR || t == RAY_STR) return ray_str("", 0);
    if (ray_is_vec(col)) return ray_typed_null((int8_t)-t);
    if (ray_is_atom(col)) return ray_typed_null(t);
    /* A NESTED column's null cell is its OUT-OF-RANGE read — `("ab";"c")[5]`
     * is `""`, so a filled string cell still counts 0 and casts to a null. */
    ray_t* past = ray_i64(q_count(col));
    ray_t* cell = q_index_at(col, &past, 1);
    ray_release(past);
    return cell;
}

int q_table_is_cell(ray_t* col, ray_t* v) {
    if (ray_is_atom(v) && !q_type_is_str_atom(v)) return 1;
    if (col->type == RAY_TABLE) return q_type_is_plain_dict(v);
    if (col->type != RAY_LIST && col->type != RAY_STR) return 0;
    if (q_count(col) == 0) return -1;
    ray_t* e = q_index_elem_at(col, 0);
    int r = e && !RAY_IS_ERR(e) && q_index_rank(v) <= q_index_rank(e);
    if (e) ray_release(e);
    return r;
}

/* Normalize an insert/upsert/Join payload y against the FLAT target schema.
 * Returns an OWNED plain table with the target's column names holding the
 * new rows.  Forms (ref/insert.md, ref/upsert.md, ref/join.md):
 *   - TABLE (plain/keyed): columns matched BY NAME.  Payload columns unknown
 *     to the target -> 'mismatch (silent drop is never OK).  Target columns
 *     absent from the payload: null-filled under Q_ROWS_JOIN, else
 *     'mismatch (insert).
 *   - Both list laws read y as ONE record when its first item that can tell
 *     is one ITEM of its column (q_table_is_cell): an atom, a string in a
 *     string column, a dict in a column of dicts.  An empty general column
 *     cannot tell, so `(`f`g;0Np;0i)` is one row of `([]f:();p:`timestamp$();n:`int$())`.
 *   - LIST, insert law: such a y is ONE record (owner ruling 2026-09-16:
 *     `(1i;`x`y)` is a row, TorQ checkmonitor.q:45); otherwise
 *     count == ncols with the list items of one count is the columns-form
 *     (ref/insert.md:63 `(`s`t;40 50)`), an atom item broadcast to that count.
 *   - LIST/vector, Join law: row-major under the ref/join.md:192 rank rule —
 *     such a y is rank 1, one below the table's 2, so it is implicitly
 *     enlisted as a single record; otherwise every item is a
 *     record.  NEVER column-major: `a,:(`a`b;1 2)` is two ROWS (peachq#26).
 *   - other LIST: records-form — every item a list/vector of ncols cells.
 *   - DICT: one row, name-matched: a key naming no column is 'mismatch
 *     (owner ruling 2026-10-04); a missing column is 'mismatch under insert,
 *     null-filled under Join.
 *   - 1-column target: an ATOM is its one record; a bare vector is a record
 *     of the wrong width -> 'length, never N rows (owner ruling 2026-09-13:
 *     `t insert 7 8` signals, `t insert enlist 7 8` is the two-row form). */
ray_t* q_table_rows_normalize(ray_t* flat, ray_t* y, int law) {
    int partial = law == Q_ROWS_JOIN;
    if (!y) return q_err(QE_TYPE);
    int64_t nc = ray_table_ncols(flat);
    if (nc <= 0) return q_err(QE_TYPE);

    if (y->type == RAY_TABLE || q_type_is_keyed(y)) {
        ray_t* src = q_table_flatten(y);
        if (!src || RAY_IS_ERR(src)) return src;
        int64_t snc = ray_table_ncols(src);
        for (int64_t c = 0; c < snc; c++) {
            if (q_table_col_index(flat, ray_table_col_name(src, c)) < 0) {
                ray_release(src);
                return q_err(QE_MISMATCH);
            }
        }
        int64_t nr = q_count(src);
        ray_t* out = ray_table_new(nc);
        for (int64_t c = 0; c < nc && !RAY_IS_ERR(out); c++) {
            int64_t nm = ray_table_col_name(flat, c);
            int64_t sc = q_table_col_index(src, nm);
            if (sc >= 0) {
                out = ray_table_add_col(out, nm, ray_table_get_col_idx(src, sc));
                continue;
            }
            if (!partial) { ray_release(out); ray_release(src); return q_err(QE_MISMATCH); }
            ray_t* acc = ray_list_new(nr > 0 ? nr : 1);
            for (int64_t r = 0; r < nr && !RAY_IS_ERR(acc); r++) {
                ray_t* nl = null_cell_like(ray_table_get_col_idx(flat, c));
                if (RAY_IS_ERR(nl)) { ray_release(acc); acc = nl; break; }
                acc = ray_list_append(acc, nl);
                ray_release(nl);
            }
            if (RAY_IS_ERR(acc)) { ray_release(out); ray_release(src); return acc; }
            ray_t* cc = q_list_collapse(acc);
            ray_release(acc);
            if (!cc || RAY_IS_ERR(cc)) { ray_release(out); ray_release(src); return cc ? cc : q_err(QE_OOM); }
            out = ray_table_add_col(out, nm, cc);
            ray_release(cc);
        }
        ray_release(src);
        return out;
    }

    if (y->type == RAY_DICT) {
        ray_t* dk = ray_dict_keys(y);                     /* borrowed */
        if (!dk || dk->type != RAY_SYM)
            return q_err(QE_TYPE);
        for (int64_t i = 0, dn = q_count(dk); i < dn; i++) {
            /* borrowed domain atom — never released (table/sym.h) */
            ray_t* s = ray_sym_vec_cell(dk, i);
            int64_t id = s ? ray_sym_intern_runtime(ray_str_ptr(s), ray_str_len(s)) : 0;
            if (q_table_col_index(flat, id) < 0) return q_err(QE_MISMATCH);
        }
        ray_t* out = ray_table_new(nc);
        for (int64_t c = 0; c < nc && !RAY_IS_ERR(out); c++) {
            int64_t nm = ray_table_col_name(flat, c);
            ray_t* ka = ray_sym(nm);
            ray_t* cellv = ray_dict_get(y, ka);           /* owned or NULL */
            ray_release(ka);
            if (!cellv) {
                if (!partial) { ray_release(out); return q_err(QE_MISMATCH); }
                cellv = null_cell_like(ray_table_get_col_idx(flat, c));
            }
            if (RAY_IS_ERR(cellv)) { ray_release(out); return cellv; }
            ray_t* col = q_table_bcast_col(cellv, 1);
            ray_release(cellv);
            if (!col || RAY_IS_ERR(col)) { ray_release(out); return col ? col : q_err(QE_OOM); }
            out = ray_table_add_col(out, nm, col);
            ray_release(col);
        }
        return out;
    }

    if (nc == 1 && ray_is_atom(y)) {
        ray_t* col = q_table_bcast_col(y, 1);
        if (!col || RAY_IS_ERR(col)) return col ? col : q_err(QE_OOM);
        ray_t* out = ray_table_new(1);
        if (!RAY_IS_ERR(out)) out = ray_table_add_col(out, ray_table_col_name(flat, 0), col);
        ray_release(col);
        return out;
    }

    if (y->type != RAY_LIST && !ray_is_vec(y))
        return q_err(QE_TYPE);

    int64_t ny = q_count(y);
    /* the rank rule read at the first column that decides it: an empty general column has no item rank */
    int single = -1;
    for (int64_t c = 0; c < ny && c < nc && single < 0; c++) {
        ray_t* f = q_join_item(y, c);
        if (!f || RAY_IS_ERR(f)) return f ? f : q_err(QE_OOM);
        single = q_table_is_cell(ray_table_get_col_idx(flat, c), f);
        ray_release(f);
    }
    single = single > 0;

    /* columns-form; an atom item broadcasts because TorQ's updtab stamps a .u.upd atom row as a 1-vector time
     * followed by atoms and stplog.q:73 inserts it (owner ruling 2026-09-18) */
    if (law == Q_ROWS_INSERT && !single && ny == nc) {
        int64_t L = -1;
        for (int64_t c = 0; c < nc; c++) {
            ray_t* it = q_join_item(y, c);
            if (!it || RAY_IS_ERR(it)) return it ? it : q_err(QE_OOM);
            int atom = ray_is_atom(it);
            int64_t l = (it->type == RAY_LIST || ray_is_vec(it)) ? q_count(it) : -1;
            ray_release(it);
            if (atom) continue;
            if (l < 0) { L = -1; break; }
            if (L < 0) L = l;
            else if (l != L) return q_err(QE_LENGTH);
        }
        if (L >= 0) {
            ray_t* n = ray_i64(L);
            ray_t* out = ray_table_new(nc);
            for (int64_t c = 0; c < nc && !RAY_IS_ERR(out); c++) {
                ray_t* col = q_join_item(y, c);
                if (col && !RAY_IS_ERR(col) && ray_is_atom(col)) {
                    ray_t* b = q_take_wrap(n, col);
                    ray_release(col);
                    col = b;
                }
                if (!col || RAY_IS_ERR(col)) { ray_release(out); ray_release(n); return col ? col : q_err(QE_OOM); }
                out = ray_table_add_col(out, ray_table_col_name(flat, c), col);
                ray_release(col);
            }
            ray_release(n);
            return out;
        }
    }

    /* records-form (single: y itself is the one implicitly-enlisted record) */
    {
        int64_t nrec = single ? 1 : ny;
        ray_t** accs = (ray_t**)malloc((size_t)nc * sizeof(ray_t*));
        if (!accs) return q_err(QE_WSFULL);
        for (int64_t c = 0; c < nc; c++) {
            accs[c] = ray_list_new(nrec > 0 ? nrec : 1);
            if (RAY_IS_ERR(accs[c])) {
                ray_t* e = accs[c];
                for (int64_t j = 0; j < c; j++) ray_release(accs[j]);
                free(accs);
                return e;
            }
        }
        ray_t* err = NULL;
        for (int64_t r = 0; r < nrec && !err; r++) {
            ray_t* rec = single ? (ray_retain(y), y) : q_join_item(y, r);
            if (!rec || RAY_IS_ERR(rec) ||
                !(ray_is_vec(rec) || rec->type == RAY_LIST) || q_count(rec) != nc) {
                if (rec && RAY_IS_ERR(rec)) err = rec;
                else { if (rec) ray_release(rec); err = q_err(QE_LENGTH); }
                break;
            }
            for (int64_t c = 0; c < nc && !err; c++) {
                ray_t* cell = q_join_item(rec, c);
                if (!cell || RAY_IS_ERR(cell)) { err = cell ? cell : q_err(QE_OOM); break; }
                accs[c] = ray_list_append(accs[c], cell);
                ray_release(cell);
                if (RAY_IS_ERR(accs[c])) { err = accs[c]; accs[c] = NULL; }
            }
            ray_release(rec);
        }
        if (err) {
            for (int64_t c = 0; c < nc; c++)
                if (accs[c] && !RAY_IS_ERR(accs[c])) ray_release(accs[c]);
            free(accs);
            return err;
        }
        ray_t* out = q_table_cols_from_accs((const int64_t*)ray_data(ray_table_schema(flat)), accs, nc, rows_col);
        free(accs);
        return out;
    }
}

/* The in-place arm of q_table_append.  A table is NOT its data: after `t2:t`
 * the table is shared at rc 2 while its columns sit at rc 1, so exclusivity is
 * checked at BOTH levels, and each column is lifted out of its slot (the
 * slot's ref becomes ours) before the first write — a shared column list
 * would surface there as rc 2.  Per column, the amend home's q_index_grow*
 * (one home with `v,:x`); every cell is checked before the first write. */
static ray_t* table_append_inplace(ray_t* flat, ray_t* rows) {
    int64_t nc = ray_table_ncols(flat), nr = q_count(rows), nx = q_count(flat);
    if (flat->rc != 1 || (flat->attrs & RAY_ATTR_ARENA) || nr <= 0) return NULL;
    for (int64_t c = 0; c < nc; c++) {
        ray_t* oc = ray_table_get_col_idx(flat, c);
        ray_t* pc = ray_table_get_col_idx(rows, c);
        if (!oc || !pc || oc->rc != 1 || q_count(pc) != nr || !q_index_growable(oc, pc)) return NULL;
    }
    ray_t** col = (ray_t**)malloc((size_t)nc * (sizeof(ray_t*) + 1));
    if (!col) return NULL;
    uint8_t* was = (uint8_t*)(col + nc);
    for (int64_t c = 0; c < nc; c++) {
        col[c] = ray_table_get_col_idx(flat, c);
        ray_retain(col[c]);
        ray_table_set_col_idx(flat, c, RAY_NULL_OBJ);
        if (col[c]->rc != 1) {
            for (; c >= 0; c--) { ray_table_set_col_idx(flat, c, col[c]); ray_release(col[c]); }
            free(col);
            return NULL;
        }
    }
    ray_t* err = NULL;
    int64_t touched = 0;
    for (int64_t c = 0; c < nc && !err; c++, touched++) {
        was[c] = col[c]->attrs;
        err = q_index_grow(&col[c], ray_table_get_col_idx(rows, c));
    }
    for (int64_t c = 0; c < nc; c++) {
        if (err && c < touched) q_index_ungrow(col[c], nx, was[c]);
        ray_table_set_col_idx(flat, c, col[c]);
        ray_release(col[c]);
    }
    free(col);
    if (err) return err;
    flat->attrs &= (uint8_t)~RAY_ATTR_SORTED;            /* what a fresh concat result carries */
    ray_retain(flat);
    return flat;
}

/* THE strictness law, one spelling whether the target has rows or not: a simple typed column takes the SAME
 * element type — except int<->long, where the payload is cast TO THE COLUMN (kdb 2.x was 32-bit with `i` the
 * default, 3.x 64-bit with `j`, and inserts come from outside, so KX kept i<->j working: owner ruling 2026-09-13;
 * ref/insert.md:85 is silent).  Nothing else widens — `insert[`t;(`ferrari;8.22)]` into a long column is 'type
 * (ref/join.md:186); a nested (list) target accepts anything; an enum column coerces the payload into its domain
 * whole and keeps 20h (the FK write law; a LINKED column carries its mapping onto the adopted ints); a 0-row
 * payload has nothing to check.  The payload re-made with the cast columns under the target's names, owned — for
 * an EMPTY target that remake IS the appended table. */
ray_t* q_table_rows_typed(ray_t* flat, ray_t* rows) {
    int64_t nc = ray_table_ncols(flat);
    int checked = q_count(rows) > 0;
    ray_t* typed = ray_table_new(nc > 0 ? nc : 1);
    for (int64_t c = 0; c < nc && !RAY_IS_ERR(typed); c++) {
        ray_t* oc = ray_table_get_col_idx(flat, c);
        ray_t* col = ray_table_get_col_idx(rows, c);
        /* ref/join.md:229: into unenumerated symbols an enum is de-enumerated as part of the append */
        ray_t* vals = oc && col && checked && col->type == RAY_ENUM && ray_is_vec(oc) ? q_enum_val_image(col) : NULL;
        if (vals && RAY_IS_ERR(vals)) { ray_release(typed); return vals; }
        if (vals) col = vals;
        if (oc && col && checked && oc->type == RAY_ENUM)
            col = q_enum_col_ingest(oc, col);
        else if (oc && col && checked && ray_is_vec(oc) && col->type != oc->type)
            col = q_type_widens(oc->type, col->type) ? q_dollar_cast(oc->type, col) : q_err(QE_TYPE);
        else if (col) ray_retain(col);
        if (vals) ray_release(vals);
        if (!col || RAY_IS_ERR(col)) { ray_release(typed); return col ? col : q_err(QE_TYPE); }
        typed = ray_table_add_col(typed, ray_table_col_name(flat, c), col);
        ray_release(col);
    }
    return typed ? typed : q_err(QE_OOM);
}

/* One column of q_table_append.  Plain `,` joins it with q's own `,` (ref/join.md:33), except a column of records:
 * its cells are records (basics/glossary.md:769), never a target the payload's cells are rows of, so it joins as a
 * list of cells that is a table again only if every cell is a like record.  A general column never collapses (D5)
 * and takes a table payload as its records. */
static ray_t* table_col_join(ray_t* oc, ray_t* pc, int strict) {
    if (!oc || !pc) return q_err(QE_TYPE);
    if (!strict && q_type_is_table(oc)) {
        ray_t* recs = q_list_uncollapse(oc);
        if (!recs || RAY_IS_ERR(recs)) return recs ? recs : q_err(QE_OOM);
        ray_t* j = table_col_join(recs, pc, 1);
        ray_release(recs);
        if (!j || RAY_IS_ERR(j)) return j;
        ray_t* c = q_list_collapse(j);
        ray_release(j);
        return c;
    }
    if (!strict && oc->type != RAY_LIST) {
        ray_t* av[2] = { oc, pc };
        return q_eval_apply_value(q_registry_lookup_name(",", 1, Q_DYADIC), av, 2);
    }
    if (oc->type == RAY_ENUM) {
        ray_t* j = q_enum_col_concat(oc, pc);
        return j && !RAY_IS_ERR(j) ? q_enum_stamp(j, q_enum_domain(oc)) : j;
    }
    if (ray_is_vec(oc))
        return q_attr_append_keep(q_attr_letter(oc), q_count(oc), q_attr_index_clone(oc), ray_concat_fn(oc, pc));
    if (oc->type != RAY_LIST || !q_type_is_table(pc)) return ray_concat_fn(oc, pc);
    ray_t* recs = q_list_uncollapse(pc);
    ray_t* j = recs && !RAY_IS_ERR(recs) ? ray_concat_fn(oc, recs) : recs;
    if (recs && !RAY_IS_ERR(recs)) ray_release(recs);
    return j;
}

/* Append normalized rows to a flat table.  An EMPTY target (0 rows — e.g.
 * `([]name:();age:())`) adopts the payload columns wholesale: that is how the
 * first insert types an untyped empty schema (insert.qcmd `meta u`), and how a
 * TYPED 0-row column takes what the strictness law let through.  Column name
 * set is the target's either way. */
ray_t* q_table_append(ray_t* flat, ray_t* rows, int exclusive, int strict) {
    int64_t nc = ray_table_ncols(flat);
    ray_t* typed = strict ? q_table_rows_typed(flat, rows) : (ray_retain(rows), rows);
    if (q_count(flat) == 0 || RAY_IS_ERR(typed)) return typed;
    rows = typed;                                                          /* owned from here */
    ray_t* out = NULL;
    if (!exclusive || !(out = table_append_inplace(flat, rows))) {
        out = ray_table_new(nc > 0 ? nc : 1);
        for (int64_t c = 0; c < nc && !RAY_IS_ERR(out); c++) {
            ray_t* joined = table_col_join(ray_table_get_col_idx(flat, c), ray_table_get_col_idx(rows, c), strict);
            if (!joined || RAY_IS_ERR(joined)) { ray_release(out); out = joined ? joined : q_err(QE_OOM); break; }
            out = ray_table_add_col(out, ray_table_col_name(flat, c), joined);
            ray_release(joined);
        }
    }
    ray_release(rows);
    return out;
}

/* Resolve a table operand that may be BY NAME (-RAY_SYM naming a global).
 * Returns the borrowed target (env-owned, or the operand itself) and sets
 * *sym_out to the name id (or -1 for by-value).  NULL => not a table. */
ray_t* q_table_operand(ray_t* y, int64_t* sym_out) {
    *sym_out = -1;
    if (!y) return NULL;
    if (y->type == -RAY_SYM) {
        ray_t* g = q_env_handle_get(y->i64);
        if (g && (g->type == RAY_TABLE || q_type_is_keyed(g))) { *sym_out = y->i64; return g; }
        return NULL;
    }
    if (y->type == RAY_TABLE || q_type_is_keyed(y)) return y;
    return NULL;
}

ray_t* q_table_operand_set(ray_t* y, int64_t sym, ray_t* r) {
    if (sym < 0 || !r || RAY_IS_ERR(r)) return r;
    ray_err_t e = q_env_handle_set(sym, r);               /* retains */
    ray_release(r);
    if (e != RAY_OK) return q_env_err(e);
    ray_retain(y);
    return y;
}

/* A table's column dict (colnames ! list-of-columns) — the table half of the flip law, and what every internal
 * reader of a table's REAL columns (index, search, mmu, the funsql merges) composes on. */
ray_t* q_table_to_dict(ray_t* x) {
    int64_t nc = ray_table_ncols(x);
    ray_t* k = ray_sym_vec_new(RAY_SYM_W64, nc > 0 ? nc : 1);
    if (!k || RAY_IS_ERR(k)) return k ? k : q_err(QE_OOM);
    ray_t* v = ray_list_new(nc > 0 ? nc : 1);
    if (RAY_IS_ERR(v)) { ray_release(k); return v; }
    for (int64_t c = 0; c < nc; c++) {
        int64_t nm = ray_table_col_name(x, c);
        k = ray_vec_append(k, &nm);
        if (!k || RAY_IS_ERR(k)) { ray_release(v); return k ? k : q_err(QE_OOM); }
        v = ray_list_append(v, ray_table_get_col_idx(x, c));   /* retains */
        if (RAY_IS_ERR(v)) { ray_release(k); return v; }
    }
    return ray_dict_new(k, v);                        /* consumes both */
}

static ray_t* table_colnames(ray_t* x);

/* flip of n same-typed fixed-width vectors of length L: each row gathered straight into its vector, the answer the
 * boxed cell-by-cell walk collapses to.  NULL = not that shape. */
static ray_t* flip_vecs(ray_t** e, int64_t n, int64_t L) {
    int8_t t = e[0]->type;
    size_t esz = ray_is_vec(e[0]) ? ray_type_sizes[(uint8_t)t] : 0;
    if (!esz || t == RAY_SYM || t == RAY_STR || t == RAY_ENUM || L < 1) return NULL;
    for (int64_t i = 0; i < n; i++)
        if (e[i]->type != t) return NULL;
    ray_t* out = ray_list_new(L);
    for (int64_t r = 0; r < L && !RAY_IS_ERR(out); r++) {
        ray_t* row = ray_vec_new(t, n);
        if (!row || RAY_IS_ERR(row)) { ray_release(out); return row ? row : q_err(QE_OOM); }
        row->len = n;
        uint8_t* dst = (uint8_t*)ray_data(row);
        for (int64_t i = 0; i < n; i++)
            memcpy(dst + (size_t)i * esz, (const uint8_t*)ray_data(e[i]) + (size_t)r * esz, esz);
        row->attrs |= RAY_ATTR_HAS_NULLS;          /* probe with the gate open: payload truth decides the bit */
        int any = 0;
        for (int64_t i = 0; i < n && !any; i++) any = ray_vec_is_null(row, i);
        if (!any) row->attrs &= (uint8_t)~RAY_ATTR_HAS_NULLS;
        out = ray_list_append(out, row);
        ray_release(row);
    }
    return out;
}

/* K!T transposes its two symbol axes: (cols T)!flip K!value each T, so flip flip d ~ d; a 0-row T is 'length */
static ray_t* flip_dict_of_table(ray_t* k, ray_t* t) {
    ray_t* cd = q_table_to_dict(t);
    if (!cd || RAY_IS_ERR(cd)) return cd ? cd : q_err(QE_OOM);
    ray_t* rows = q_flip_wrap(ray_dict_vals(cd));
    ray_t* inner = RAY_IS_ERR(rows) ? rows : q_bang(k, rows);
    if (inner != rows) ray_release(rows);
    ray_t* tbl = RAY_IS_ERR(inner) ? inner : q_flip_wrap(inner);
    if (tbl != inner) ray_release(inner);
    ray_t* r = RAY_IS_ERR(tbl) ? tbl : q_bang(ray_dict_keys(cd), tbl);
    if (r != tbl) ray_release(tbl);
    ray_release(cd);
    return r;
}

/* q `flip x` / monadic `+` — transpose.
 *   table         -> dict (colnames ! list-of-columns)      [flip flip t ~ t]
 *                    a MAPPED splay -> `cols!`:dir/` (ref/flip-splayed.md: the table IS the flip of that dict)
 *   POINTER dict  -> the same pair unmarked (a provider table is that flip too — q_provider.h)
 *   dict          -> table (sym keys; vector vals share one length L, atoms
 *                    broadcast to L; mismatched vector length -> 'length);
 *                    `cols!`:dir/` -> the deferred table, `cols!`:pq:duckdb:db:t/` the bound provider pointer,
 *                    `cols!`name` the unresolved partitioned table
 *                    a TABLE value K!T -> (cols T)!flip K!value each T
 *   list of lists -> transposed list (atom items broadcast; a table item is its list of rows)
 * Keyed tables, atoms, and an ALL-ATOM list are 'rank.  An ALL-ATOM dict is 'rank
 * under classic only: "to define a 1-row table, enlist at least one of the column
 * values" (basics/syntax.md:236); outside classic it is one row, so `([]a:1)` and
 * `eval parse` of it agree.  qSQL's one-row aggregate exception is stated in
 * q_funsql.c, not here.  An EMPTY dict is still the 0-column empty table. */
ray_t* q_flip_wrap(ray_t* x) {
    if (!x) return q_err(QE_TYPE);
    if (x->type == RAY_TABLE) {
        int64_t dir = q_splay_table_path(x);
        if (!dir) return q_table_to_dict(x);
        ray_t* k = table_colnames(x);
        if (!k || RAY_IS_ERR(k)) return k ? k : q_err(QE_OOM);
        return ray_dict_new(k, ray_sym(dir));             /* consumes both */
    }
    if (q_type_is_keyed(x)) return q_err(QE_RANK);
    if (x->type == RAY_DICT) {
        ray_t* u = q_provider_unflip(x);                  /* a provider POINTER flips back to its plain pair */
        if (u) return u;
        ray_t* k = ray_dict_keys(x);                      /* borrowed */
        ray_t* v = ray_dict_vals(x);                      /* borrowed */
        if (!k || k->type != RAY_SYM || !v)
            return q_err(QE_TYPE);
        if (v->type == -RAY_SYM) {                        /* ONE symbol-valued arm, dispatching on the spelling */
            ray_t* t = q_splay_flip(k, v->i64);           /* `:dir/ or `name -> the table reference */
            if (!t) t = q_provider_flip(k, v->i64);       /* `:pq:duckdb:db:t/ -> the bound pointer */
            if (t) return t;
        }
        if (v->type == RAY_TABLE) return flip_dict_of_table(k, v);
        int64_t nc = q_count(k);
        if (!(v->type == RAY_LIST || ray_is_vec(v)) || q_count(v) != nc)
            return q_err(QE_LENGTH);
        /* pass 1: L = shared vector length (atoms broadcast) */
        int64_t L = -1;
        for (int64_t c = 0; c < nc; c++) {
            ray_t* col = q_join_item(v, c);
            if (!col || RAY_IS_ERR(col)) return col ? col : q_err(QE_OOM);
            if (!ray_is_atom(col)) {
                int64_t l = q_count(col);
                if (L < 0) L = l;
                else if (l != L) { ray_release(col); return q_err(QE_LENGTH); }
            }
            ray_release(col);
        }
        if (L < 0 && nc > 0) {
            if (q_classic_on()) return q_err(QE_RANK);
            L = 1;
        }
        /* pass 2: build the table (atoms broadcast to L) */
        ray_t* out = ray_table_new(nc > 0 ? nc : 1);
        for (int64_t c = 0; c < nc && !RAY_IS_ERR(out); c++) {
            /* borrowed domain atom — never released (table/sym.h) */
            ray_t* s = ray_sym_vec_cell(k, c);
            int64_t nm = s ? ray_sym_intern_runtime(ray_str_ptr(s), ray_str_len(s)) : 0;
            ray_t* col = q_join_item(v, c);
            if (!col || RAY_IS_ERR(col)) { ray_release(out); return col ? col : q_err(QE_OOM); }
            if (ray_is_atom(col)) {
                ray_t* b = q_table_bcast_col(col, L);
                ray_release(col);
                col = b;
                if (!col || RAY_IS_ERR(col)) { ray_release(out); return col ? col : q_err(QE_OOM); }
            }
            ray_t* stored = q_table_col_rows(col);
            ray_release(col);
            col = stored;
            if (!col || RAY_IS_ERR(col)) { ray_release(out); return col ? col : q_err(QE_OOM); }
            out = ray_table_add_col(out, nm, col);
            ray_release(col);
        }
        return out;
    }
    if (x->type == RAY_LIST) {
        int64_t n = q_count(x);
        if (n == 0) { ray_retain(x); return x; }
        ray_t** e = (ray_t**)ray_data(x);
        int64_t L = -1;
        for (int64_t i = 0; i < n; i++) {
            ray_t* it = e[i];
            if (q_type_is_iter(it)) {
                int64_t l = q_count(it);
                if (L < 0) L = l;
                else if (l != L) return q_err(QE_LENGTH);
            }
        }
        if (L < 0) return q_err(QE_RANK);
        ray_t* fast = flip_vecs(e, n, L);
        if (fast) return fast;
        ray_t* out = ray_list_new(L > 0 ? L : 1);
        if (RAY_IS_ERR(out)) return out;
        for (int64_t r = 0; r < L; r++) {
            ray_t* rowl = ray_list_new(n);
            if (RAY_IS_ERR(rowl)) { ray_release(out); return rowl; }
            for (int64_t i = 0; i < n; i++) {
                ray_t* it = e[i];
                ray_t* cell;
                if (q_type_is_iter(it)) {
                    cell = q_join_item(it, r);
                } else { cell = it; if (cell) ray_retain(cell); }
                if (!cell || RAY_IS_ERR(cell)) { ray_release(rowl); ray_release(out); return cell ? cell : q_err(QE_OOM); }
                rowl = ray_list_append(rowl, cell);
                ray_release(cell);
                if (RAY_IS_ERR(rowl)) { ray_release(out); return rowl; }
            }
            ray_t* rowc = q_list_collapse(rowl);
            ray_release(rowl);
            if (!rowc || RAY_IS_ERR(rowc)) { ray_release(out); return rowc ? rowc : q_err(QE_OOM); }
            out = ray_list_append(out, rowc);
            ray_release(rowc);
            if (RAY_IS_ERR(out)) return out;
        }
        return out;
    }
    return q_err(QE_RANK);
}

/* q `x xkey y` — set key columns: reorder x-first, enkey count x (reuses
 * q_bang_enkey).  By-reference (y a name): rebind and return the name. */
ray_t* q_xkey_wrap(ray_t* x, ray_t* y) {
    int64_t names[64];
    int64_t n = sym_ids(x, names, 64);
    if (n < 0) return q_err(QE_TYPE);
    int64_t sym;
    ray_t* t = q_table_operand(y, &sym);
    if (!t) return q_err(QE_TYPE);
    ray_t* flat = q_table_flatten(t);
    if (!flat || RAY_IS_ERR(flat)) return flat;
    ray_t* keyed;
    if (n == 0) keyed = flat;                             /* () xkey t -> unkey */
    else {
        ray_t* reord = table_reorder(flat, names, n);
        ray_release(flat);
        if (!reord || RAY_IS_ERR(reord)) return reord;
        keyed = q_bang_enkey(n, reord);
        ray_release(reord);
        if (!keyed || RAY_IS_ERR(keyed)) return keyed;
    }
    return q_table_operand_set(y, sym, keyed);
}

/* q `x xgroup y` — key by x, remaining columns become per-group nested lists
 * (first-occurrence group order, ref/xgroup.md). */
ray_t* q_xgroup_wrap(ray_t* x, ray_t* y) {
    int64_t names[64];
    int64_t nk = sym_ids(x, names, 64);
    if (nk <= 0) return q_err(QE_TYPE);
    int64_t sym;
    ray_t* t = q_table_operand(y, &sym);
    if (!t) return q_err(QE_TYPE);
    ray_t* flat = q_table_flatten(t);
    if (!flat || RAY_IS_ERR(flat)) return flat;
    ray_t* reord = table_reorder(flat, names, nk);      /* key cols first */
    ray_release(flat);
    if (!reord || RAY_IS_ERR(reord)) return reord;
    int64_t nc = ray_table_ncols(reord);
    int64_t nr = q_count(reord);
    int64_t* gid = malloc(sizeof(int64_t) * (size_t)(nr > 0 ? nr : 1));
    int64_t* rep = malloc(sizeof(int64_t) * (size_t)(nr > 0 ? nr : 1));
    if (!gid || !rep) { free(gid); free(rep); ray_release(reord); return q_err(QE_WSFULL); }
    int64_t ng = q_table_row_groups(reord, nk, gid, rep);
    if (ng < 0) { free(gid); free(rep); ray_release(reord); return q_err(QE_WSFULL); }
    /* key table: the first-occurrence rows of the key columns */
    ray_t* keycols = ray_table_new(nk);
    for (int64_t c = 0; c < nk && !RAY_IS_ERR(keycols); c++)
        keycols = ray_table_add_col(keycols, ray_table_col_name(reord, c),
                                    ray_table_get_col_idx(reord, c));
    ray_t* kt = RAY_IS_ERR(keycols) ? keycols : qj_table_gather_idx(keycols, rep, ng);
    if (!RAY_IS_ERR(keycols)) ray_release(keycols);
    /* the per-group row-index vectors, built ONCE — not per value column.
     * Sized from a single counting pass: `nr` slots per group would be
     * O(nr*ng), i.e. quadratic on unique keys. */
    int64_t* cnt = rep;                       /* rep is done — reuse as counts */
    memset(cnt, 0, sizeof(int64_t) * (size_t)(ng > 0 ? ng : 1));
    for (int64_t r = 0; r < nr; r++) cnt[gid[r]]++;
    ray_t* gidx = ray_list_new(ng > 0 ? ng : 1);
    for (int64_t j = 0; j < ng && !RAY_IS_ERR(gidx); j++) {
        ray_t* iv = ray_vec_new(RAY_I64, cnt[j] > 0 ? cnt[j] : 1);
        if (RAY_IS_ERR(iv)) { ray_release(gidx); gidx = iv; break; }
        iv->len = 0;
        gidx = ray_list_append(gidx, iv);
        ray_release(iv);
    }
    if (!RAY_IS_ERR(gidx)) {
        ray_t** ivs = (ray_t**)ray_data(gidx);
        for (int64_t r = 0; r < nr; r++) {
            ray_t* iv = ivs[gid[r]];
            ((int64_t*)ray_data(iv))[iv->len++] = r;
        }
    }
    /* value table: each remaining column gathered per group into nested cells */
    ray_t* vt = RAY_IS_ERR(gidx) ? gidx : ray_table_new(nc - nk > 0 ? nc - nk : 1);
    for (int64_t c = nk; c < nc && !RAY_IS_ERR(vt); c++) {
        ray_t* acc = ray_list_new(ng > 0 ? ng : 1);
        ray_t** ivs = (ray_t**)ray_data(gidx);
        for (int64_t j = 0; j < ng && !RAY_IS_ERR(acc); j++) {
            ray_t* grp = q_index_at(ray_table_get_col_idx(reord, c), &ivs[j], 1);
            if (!grp || RAY_IS_ERR(grp)) { ray_release(acc); acc = grp ? grp : q_err(QE_OOM); break; }
            if (grp->type == RAY_LIST) {
                ray_t* gc = q_list_collapse(grp);
                ray_release(grp);
                grp = gc;
                if (!grp || RAY_IS_ERR(grp)) { ray_release(acc); acc = grp ? grp : q_err(QE_OOM); break; }
            }
            acc = ray_list_append(acc, grp);
            ray_release(grp);
        }
        if (RAY_IS_ERR(acc)) { ray_release(vt); vt = acc; break; }
        vt = ray_table_add_col(vt, ray_table_col_name(reord, c), acc);
        ray_release(acc);
    }
    if (!RAY_IS_ERR(gidx)) ray_release(gidx);
    free(gid); free(rep);
    ray_release(reord);
    if (RAY_IS_ERR(kt)) { if (vt && !RAY_IS_ERR(vt)) ray_release(vt); return kt; }
    if (RAY_IS_ERR(vt)) { ray_release(kt); return vt; }
    return ray_dict_new(kt, vt);                          /* consumes both */
}

/* keys (consumed) and each of the nr items' group in gid: the dict of ascending index lists; cnt is ng scratch */
static ray_t* group_dict(ray_t* keys, const int64_t* gid, int64_t* cnt, int64_t ng, int64_t nr) {
    memset(cnt, 0, sizeof(int64_t) * (size_t)(ng > 0 ? ng : 1));
    for (int64_t r = 0; r < nr; r++) cnt[gid[r]]++;
    ray_t* vals = ray_list_new(ng > 0 ? ng : 1);
    for (int64_t j = 0; j < ng && !RAY_IS_ERR(vals); j++) {
        ray_t* iv = ray_vec_new(RAY_I64, cnt[j] > 0 ? cnt[j] : 1);
        if (RAY_IS_ERR(iv)) { ray_release(vals); vals = iv; break; }
        iv->len = cnt[j];
        vals = ray_list_append(vals, iv);
        ray_release(iv);
    }
    if (RAY_IS_ERR(vals)) { ray_release(keys); return vals; }
    ray_t** vs = (ray_t**)ray_data(vals);
    /* cnt turns into each list's write offset: a length bumped in the list's own header stalls the fill */
    memset(cnt, 0, sizeof(int64_t) * (size_t)(ng > 0 ? ng : 1));
    for (int64_t r = 0; r < nr; r++) {
        int64_t g = gid[r];
        ((int64_t*)ray_data(vs[g]))[cnt[g]++] = r;
    }
    return ray_dict_new(keys, vals);
}

/* q `group x` — one law for every shape (ref/group.md; funsql waves 1-2):
 * vector -> base hash kernel; list -> distinct's keys (group_list); dict -> `(key d) group value d` (each index
 * list maps through the keys); table -> `(distinct t)!(row-index lists)`,
 * first-occurrence order — dense-hashed via agg_group_keys when every column
 * is int64/sym/str-readable, the self-Find fallback otherwise (q_table_row_groups). */
static ray_t* group_table(ray_t* t) {
    int64_t nc = ray_table_ncols(t);
    int64_t nr = q_count(t);
    int64_t* gid = malloc(sizeof(int64_t) * (size_t)(nr > 0 ? nr : 1));
    int64_t* rep = malloc(sizeof(int64_t) * (size_t)(nr > 0 ? nr : 1));
    if (!gid || !rep) { free(gid); free(rep); return q_err(QE_WSFULL); }
    int64_t ng = q_table_row_groups(t, nc, gid, rep);
    if (ng < 0) { free(gid); free(rep); return q_err(QE_WSFULL); }
    ray_t* kt = qj_table_gather_idx(t, rep, ng);          /* ≡ distinct t */
    ray_t* g = !kt || RAY_IS_ERR(kt) ? kt : group_dict(kt, gid, rep, ng, nr);
    free(gid); free(rep);
    return g ? g : q_err(QE_OOM);
}

/* a list's keys are distinct's own (group.md:10-11), so they never meet where `~` keeps them apart */
static ray_t* group_list(ray_t* x) {
    int64_t n = q_count(x);
    int64_t* gid = malloc(sizeof(int64_t) * (size_t)(n > 0 ? n : 1));
    int64_t* cnt = malloc(sizeof(int64_t) * (size_t)(n > 0 ? n : 1));
    ray_t* u = !gid || !cnt ? q_err(QE_WSFULL) : q_setops_uniques(x, gid);
    int64_t ng = RAY_IS_ERR(u) ? 0 : q_count(u);
    ray_t* k = RAY_IS_ERR(u) ? u : q_list_collapse(u);
    if (!RAY_IS_ERR(u)) ray_release(u);
    ray_t* g = !k || RAY_IS_ERR(k) ? k : group_dict(k, gid, cnt, ng, n);
    free(gid); free(cnt);
    return g ? g : q_err(QE_OOM);
}

/* `group` off the attribute index (set-attribute.md:130): the key set gathered as the scan would build it, each
 * value the key's ascending rows straight from the block — the scan's bytes with no hashing.  NULL = no lane,
 * including a front that declines a key mid-way (the scan then answers, and its own error if memory is out). */
static ray_t* group_idx(ray_t* x) {
    ray_t* rows = NULL;
    ray_t* keys = q_attr_index_keys(x, &rows);
    if (!keys || RAY_IS_ERR(keys)) return keys;
    int64_t k = q_count(rows);
    const int64_t* ri = (const int64_t*)ray_data(rows);
    ray_t* vals = ray_list_new(k);
    for (int64_t j = 0; j < k && vals && !RAY_IS_ERR(vals); j++) {
        ray_t* iv = ray_index_group_rows(x, ri[j]);
        if (!iv) { ray_release(vals); vals = NULL; break; }
        vals = ray_list_append(vals, iv);
        ray_release(iv);
    }
    ray_release(rows);
    if (!vals || RAY_IS_ERR(vals)) { ray_release(keys); return vals; }
    return ray_dict_new(keys, vals);
}

ray_t* q_group_wrap(ray_t* x) {
    if (!x) return q_err(QE_TYPE);
    if (ray_is_vec(x) && ray_index_has(x)) {
        ray_t* g = group_idx(x);
        if (g) return g;
    }
    if (q_type_is_table(x)) return group_table(x);
    if (q_type_is_dict(x)) {
        ray_t* g = q_group_wrap(ray_dict_vals(x));        /* group the range */
        if (!g || RAY_IS_ERR(g)) return g ? g : q_err(QE_TYPE);
        ray_t* keys = ray_dict_keys(x);
        ray_t* gv = ray_dict_vals(g);
        int64_t ng = q_count(gv);
        ray_t* nv = ray_list_new(ng > 0 ? ng : 1);
        for (int64_t j = 0; j < ng && !RAY_IS_ERR(nv); j++) {
            ray_t* iv = q_index_elem_at(gv, j);
            ray_t* m = (iv && !RAY_IS_ERR(iv)) ? q_index_at(keys, &iv, 1) : iv;
            if (m != iv && iv) ray_release(iv);
            if (m) { ray_t* c = q_list_collapse(m); ray_release(m); m = c; }
            if (!m || RAY_IS_ERR(m)) { ray_release(nv); nv = m ? m : q_err(QE_OOM); break; }
            nv = ray_list_append(nv, m);
            ray_release(m);
        }
        if (RAY_IS_ERR(nv)) { ray_release(g); return nv; }
        ray_t* gk = ray_dict_keys(g);
        ray_retain(gk);
        ray_release(g);
        return ray_dict_new(gk, nv);
    }
    if (x->type == RAY_LIST) return group_list(x);
    return ray_group_fn(x);
}

/* Item count of row r: the nested cells' common count (1 when none is nested), else 'length; a row dict is one
 * cell and votes for no count. */
static ray_t* ungroup_counts(ray_t* flat, int64_t nc, int64_t nr, int64_t* cnt) {
    for (int64_t r = 0; r < nr; r++) {
        cnt[r] = -1;
        for (int64_t c = 0; c < nc; c++) {
            ray_t* col = ray_table_get_col_idx(flat, c);
            if (!col || col->type != RAY_LIST) continue;
            ray_t* cell = q_join_item(col, r);
            if (!cell || RAY_IS_ERR(cell)) return cell ? cell : q_err(QE_OOM);
            int nested = (q_type_is_iter(cell) && cell->type != RAY_TABLE) || cell->type == RAY_STR || cell->type == -RAY_STR;
            int64_t l = nested ? q_count(cell) : 1;
            int row = cell->type == RAY_DICT;
            ray_release(cell);
            if (row) continue;
            if (cnt[r] < 0) cnt[r] = l;
            else if (l != cnt[r]) return q_err(QE_LENGTH);
        }
        if (cnt[r] < 0) cnt[r] = 1;
    }
    return NULL;
}

/* A nested column whose cells are all simple vectors of one type is the raze of its cells. */
static ray_t* ungroup_raze(ray_t* col) {
    int64_t n = q_count(col);
    ray_t** cells = (ray_t**)ray_data(col);
    int8_t t = cells[0] ? cells[0]->type : 0;
    if (t <= 0 || t == RAY_LIST || t == RAY_STR || t == RAY_TABLE || t == RAY_DICT || q_enum_is(cells[0])) return NULL;
    for (int64_t r = 0; r < n; r++)
        if (!cells[r] || cells[r]->type != t || !ray_is_vec(cells[r])) return NULL;
    return q_raze_wrap(col);
}

/* A column's ungrouped cells one by one: a nested cell explodes into its items, any other repeats. */
static ray_t* ungroup_cells(ray_t* col, int64_t nr, const int64_t* cnt, int64_t total) {
    ray_t* acc = ray_list_new(total > 0 ? total : 1);
    for (int64_t r = 0; r < nr && !RAY_IS_ERR(acc); r++) {
        ray_t* cell = q_join_item(col, r);
        if (!cell || RAY_IS_ERR(cell)) { ray_release(acc); return cell ? cell : q_err(QE_OOM); }
        int explode = col->type == RAY_LIST && cell->type != RAY_DICT;
        for (int64_t i = 0; i < cnt[r] && !RAY_IS_ERR(acc); i++) {
            ray_t* e = explode ? q_join_item(cell, i) : cell;
            if (!e || RAY_IS_ERR(e)) { ray_release(cell); ray_release(acc); return e ? e : q_err(QE_OOM); }
            acc = ray_list_append(acc, e);
            if (explode) ray_release(e);
        }
        ray_release(cell);
    }
    return acc;
}

/* q `ungroup x` — inverse of xgroup, column by column: a nested column razes, every other column is gathered by
 * the rows' item counts (`where count each`); ragged nested rows -> 'length.  Keyed tables flatten first. */
ray_t* q_ungroup_wrap(ray_t* x) {
    int64_t sym;
    ray_t* t = q_table_operand(x, &sym);
    if (!t) return q_err(QE_TYPE);
    ray_t* flat = q_table_flatten(t);
    if (!flat || RAY_IS_ERR(flat)) return flat;
    int64_t nc = ray_table_ncols(flat);
    int64_t nr = q_count(flat);
    int64_t* cnt = malloc((size_t)(nr > 0 ? nr : 1) * sizeof *cnt);
    ray_t** acc = malloc((size_t)(nc > 0 ? nc : 1) * sizeof *acc);
    ray_t* err = cnt && acc ? ungroup_counts(flat, nc, nr, cnt) : q_err(QE_OOM);
    int64_t total = 0;
    for (int64_t r = 0; r < nr && !err; r++) total += cnt[r];
    int64_t* ids = err ? NULL : malloc((size_t)(total > 0 ? total : 1) * sizeof *ids);
    if (!err && !ids) err = q_err(QE_OOM);
    if (err) { free(cnt); free(acc); free(ids); ray_release(flat); return err; }
    for (int64_t r = 0, k = 0; r < nr; r++)
        for (int64_t i = 0; i < cnt[r]; i++) ids[k++] = r;
    /* an empty result keeps today's general-list columns, so only a non-empty one takes the vector routes */
    for (int64_t c = 0; c < nc; c++) {
        ray_t* col = ray_table_get_col_idx(flat, c);
        ray_t* v = NULL;
        if (total > 0 && col && col->type == RAY_LIST) v = ungroup_raze(col);
        else if (total > 0 && col && ray_is_vec(col) && col->type != RAY_STR && col->type != RAY_TABLE && !q_enum_is(col))
            v = ray_gather_by_idx(col, ids, total);
        acc[c] = v ? v : col ? ungroup_cells(col, nr, cnt, total) : q_err(QE_OOM);
    }
    ray_t* out = q_table_cols_from_accs((const int64_t*)ray_data(ray_table_schema(flat)), acc, nc, rows_col);
    free(ids);
    free(cnt);
    free(acc);
    ray_release(flat);
    return out;
}

/* Column name ids of a table as a RAY_SYM vector.  A keyed table yields key
 * cols ++ value cols — which is exactly the flatten order; a plain one is read as it is, so a deferred splay
 * answers its names with nothing mapped. */
static ray_t* table_colnames(ray_t* x) {
    if (!q_type_is_table(x) && !q_type_is_keyed(x)) return q_err(QE_TYPE);
    ray_t* flat = x->type == RAY_TABLE ? x : q_table_flatten(x);
    if (flat == x) ray_retain(x);
    if (!flat || RAY_IS_ERR(flat)) return flat ? flat : q_err(QE_OOM);
    int64_t nc = ray_table_ncols(flat);
    ray_t* out = ray_sym_vec_new(RAY_SYM_W64, nc > 0 ? nc : 1);
    for (int64_t c = 0; c < nc && out && !RAY_IS_ERR(out); c++) {
        int64_t nm = ray_table_col_name(flat, c);
        out = ray_vec_append(out, &nm);
    }
    ray_release(flat);
    return out ? out : q_err(QE_OOM);
}

/* Resolve a by-name table operand (cols`t / meta`t): a -RAY_SYM naming a
 * global plain/keyed/mapped-splay table resolves to it (borrowed); else x. */
static ray_t* table_bi_deref(ray_t* x) {
    if (x && x->type == -RAY_SYM) {
        ray_t* g = q_env_handle_get(x->i64);            /* borrowed */
        if (g && (g->type == RAY_TABLE || q_type_is_keyed(g) || q_provider_carrier_is(g)))
            return g;
    }
    return x;
}

/* (cols x) — column names of a table as a symbol vector; a dict answers with its keys, which
 * is what makes a carrier (a `cols!coordinate` dict) need no arm of its own here. */
ray_t* q_cols_fn(ray_t* x) {
    if (!x) return q_err(QE_TYPE);
    ray_t* car = q_provider_get_carrier(x);   /* a table coordinate, splay symmetry */
    if (car) {
        if (RAY_IS_ERR(car)) return car;
        ray_t* k = q_cols_fn(car);
        ray_release(car);
        return k;
    }
    ray_t* shape = q_io_is_fsym(x) ? q_io_parquet_shape(x, 0) : NULL;
    if (shape) return shape;
    ray_t* dec = q_io_is_fsym(x) ? q_io_resource_table(x) : NULL;
    if (dec) {                                /* a resource that decodes to a table
                                               * answers with the decoded columns */
        if (RAY_IS_ERR(dec)) return dec;
        ray_t* c = table_colnames(dec);
        ray_release(dec);
        return c;
    }
    ray_t* t = table_bi_deref(x);
    if (q_type_is_plain_dict(t)) {            /* the keys ARE the cols (a carrier's SNAPSHOT too) */
        ray_t* k = ray_dict_keys(t);
        ray_retain(k);
        return k;
    }
    ray_t* parts = q_splay_table_named(t) ? q_splay_named_values() : NULL;
    if (!parts || RAY_IS_ERR(parts)) return parts ? parts : table_colnames(t);
    ray_t* field = table_colnames(parts);     /* a partitioned table's first column is the partition's (kb/partition.md) */
    ray_t* rest = table_colnames(t);
    ray_t* all = RAY_IS_ERR(field) ? field : RAY_IS_ERR(rest) ? rest : q_join_wrap(field, rest);
    if (all != field) ray_release(field);
    if (all != rest) ray_release(rest);
    ray_release(parts);
    return all;
}

/* (meta x) — table metadata keyed by column name: (c) -> (t; f; a) — t via q_ty_char, a via q_attr_letter (a
 * mapped column carries its disk letter as a trusted stamp).  The result is a RAY_DICT from a 1-col key table to a
 * 3-col value table — "a keyed table is just a dictionary from one table to another". */
ray_t* q_meta_fn(ray_t* x) {
    ray_t* car = x ? q_provider_get_carrier(x) : NULL;   /* a table coordinate */
    if (car) {
        if (RAY_IS_ERR(car)) return car;
        ray_t* r = q_provider_carrier_meta(car);
        ray_release(car);
        return r;
    }
    ray_t* shape = x && q_io_is_fsym(x) ? q_io_parquet_shape(x, 1) : NULL;
    if (shape) return shape;
    ray_t* dec = x && q_io_is_fsym(x) ? q_io_resource_table(x) : NULL;
    if (dec) {                                /* a resource that decodes to a table, as in q_cols_fn */
        if (RAY_IS_ERR(dec)) return dec;
        ray_t* m = q_meta_fn(dec);
        ray_release(dec);
        return m;
    }
    ray_t* t = x ? table_bi_deref(x) : NULL;
    if (q_provider_carrier_is(t)) return q_provider_carrier_meta(t);
    if (!q_type_is_table(t) && !q_type_is_keyed(t)) return q_err(QE_TYPE);
    ray_t* flat = q_splay_named_latest(t);   /* a partitioned table's meta is its most recent partition's */
    if (!flat) flat = q_table_flatten(t);
    if (!flat || RAY_IS_ERR(flat)) return flat ? flat : q_err(QE_OOM);
    int64_t nc = ray_table_ncols(flat);
    int64_t cap = nc > 0 ? nc : 1;
    ray_t* cvec = ray_sym_vec_new(RAY_SYM_W64, cap);   /* c: names          */
    ray_t* fvec = ray_sym_vec_new(RAY_SYM_W64, cap);   /* f: blank per col  */
    ray_t* avec = ray_sym_vec_new(RAY_SYM_W64, cap);   /* a: attr or blank  */
    char stackt[64];
    char* tbuf = (cap <= (int64_t)sizeof stackt) ? stackt : (char*)malloc((size_t)cap);
    int ok = cvec && !RAY_IS_ERR(cvec) && fvec && !RAY_IS_ERR(fvec) &&
             avec && !RAY_IS_ERR(avec) && tbuf;
    int64_t blank = ray_sym_intern_runtime("", 0);
    for (int64_t c = 0; c < nc && ok; c++) {
        int64_t a = blank, f = blank;
        int64_t nm = ray_table_col_name(flat, c);
        ray_t* col = ray_table_get_col_idx(flat, c);      /* borrowed */
        char tc = q_ty_char(col);
        char fc = q_enum_meta_f(col, &f);   /* FK/link target + t override */
        if (fc) tc = fc;
        char ac = q_attr_letter(col);
        if (ac) a = ray_sym_intern_runtime(&ac, 1);
        tbuf[c] = tc ? tc : ' ';
        cvec = ray_vec_append(cvec, &nm);
        fvec = ray_vec_append(fvec, &f);
        avec = ray_vec_append(avec, &a);
        if (!cvec || RAY_IS_ERR(cvec) || !fvec || RAY_IS_ERR(fvec) ||
            !avec || RAY_IS_ERR(avec)) ok = 0;
    }
    ray_release(flat);
    ray_t* tvec = ok ? ray_charv(tbuf, nc) : NULL;
    if (tbuf && tbuf != stackt) free(tbuf);
    if (!ok || !tvec || RAY_IS_ERR(tvec)) {
        if (cvec && !RAY_IS_ERR(cvec)) ray_release(cvec);
        if (fvec && !RAY_IS_ERR(fvec)) ray_release(fvec);
        if (avec && !RAY_IS_ERR(avec)) ray_release(avec);
        if (tvec && !RAY_IS_ERR(tvec)) ray_release(tvec);
        return q_err(QE_WSFULL);
    }
    return q_table_meta_assemble(cvec, tvec, fvec, avec);
}

/* (fkeys x) — ref/fkeys.md: the dictionary mapping foreign-key columns to
 * their tables.  A foreign key is an enum column whose domain names a KEYED
 * table (single-key or compound).  A link to an unkeyed table shows in meta's
 * f but is "not strictly a foreign key" (kb/linking-columns.md) and stays
 * out, as does a symlist-domain enum (no table). */
ray_t* q_fkeys_wrap(ray_t* x) {
    ray_t* t = x ? table_bi_deref(x) : NULL;
    if (!t || (!q_type_is_table(t) && !q_type_is_keyed(t)))
        return q_err(QE_TYPE);
    ray_t* flat = q_table_flatten(t);
    if (!flat || RAY_IS_ERR(flat)) return flat ? flat : q_err(QE_OOM);
    int64_t nc = ray_table_ncols(flat);
    ray_t* ks = ray_sym_vec_new(RAY_SYM_W64, nc > 0 ? nc : 1);
    ray_t* vs = ray_sym_vec_new(RAY_SYM_W64, nc > 0 ? nc : 1);
    for (int64_t c = 0; ks && vs && !RAY_IS_ERR(ks) && !RAY_IS_ERR(vs) && c < nc; c++) {
        int64_t f = -1;
        q_enum_meta_f(ray_table_get_col_idx(flat, c), &f);
        int64_t nm = ray_table_col_name(flat, c);
        ray_t* d = f >= 0 ? q_env_handle_get(f) : NULL;  /* borrowed */
        if (!d || RAY_IS_ERR(d) || !q_type_is_keyed(d)) continue;
        ks = ray_vec_append(ks, &nm);
        if (ks && !RAY_IS_ERR(ks)) vs = ray_vec_append(vs, &f);
    }
    ray_release(flat);
    if (!ks || RAY_IS_ERR(ks) || !vs || RAY_IS_ERR(vs)) {
        if (ks && !RAY_IS_ERR(ks)) ray_release(ks);
        if (vs && !RAY_IS_ERR(vs)) ray_release(vs);
        return q_err(QE_OOM);
    }
    ray_t* r = ray_dict_new(ks, vs);                     /* consumes both */
    return r ? r : q_err(QE_OOM);
}

/* key table: c ; value table: t f a  -> keyed table dict (consumes all four).
 * tvec is a CHAR VECTOR: the letters are a computed value, so `where t="C"`
 * reads them, and a physical RAY_STR here would answer 21h to every reader. */
ray_t* q_table_meta_assemble(ray_t* cvec, ray_t* tvec, ray_t* fvec, ray_t* avec) {
    ray_t* kt = ray_table_new(1);
    kt = ray_table_add_col(kt, ray_sym_intern("c", 1), cvec);
    ray_release(cvec);
    ray_t* vt = ray_table_new(3);
    vt = ray_table_add_col(vt, ray_sym_intern("t", 1), tvec); ray_release(tvec);
    if (!RAY_IS_ERR(vt)) { vt = ray_table_add_col(vt, ray_sym_intern("f", 1), fvec); }
    ray_release(fvec);
    if (!RAY_IS_ERR(vt)) { vt = ray_table_add_col(vt, ray_sym_intern("a", 1), avec); }
    ray_release(avec);
    if (RAY_IS_ERR(kt)) { if (!RAY_IS_ERR(vt)) ray_release(vt); return kt; }
    if (RAY_IS_ERR(vt)) { ray_release(kt); return vt; }
    return ray_dict_new(kt, vt);   /* consumes kt, vt */
}
