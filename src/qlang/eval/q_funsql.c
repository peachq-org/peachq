/* q_funsql — functional qSQL (basics/funsql.md, basics/qsql.md).  The
 * implementation IS the equivalence laws of the 2026-07-28 wave plan: phrases
 * run through q_eval under one NON-barrier column scope; Where is successive
 * refinement of an index vector; sel is `flip names!phrases`; limit composes
 * on take/drop; by rides the group core; update is dict update over Amend At;
 * delete is drop / complement select.  Order: From-Where-Sort-Limit-By-Select. */
#define _POSIX_C_SOURCE 200809L
#include "qlang/q_count.h"
#include "qlang/eval/q_funsql.h"
#include "qlang/eval/q_eval.h"
#include "qlang/eval/q_eval_internal.h" /* q_eval_symvec_has */
#include "qlang/eval/q_view.h"          /* q_view_is — a view's value is not a constant */
#include "qlang/eval/q_dbg.h"           /* q_dbg_hold — a phrase tree's errors caret the query */
#include "qlang/base/q_err.h"
#include "qlang/base/q_type.h"         /* q_type_widens, q_type_common — the numeric pair laws */
#include "qlang/q_prim.h"              /* q_cols_fn, q_attr_sort_keyed_key */
#include "qlang/q_registry_internal.h" /* q_take_wrap, q_where_wrap, q_flip_wrap, ... */
#include "qlang/ops/q_bang.h"
#include "qlang/ops/q_dollar.h"        /* q_dollar_cast — the Where-form update keeps the column type */
#include "qlang/ops/q_index.h"
#include "qlang/ops/q_key.h"           /* q_key_name — a namespace's members, for `delete from `.ns` */
#include "qlang/ops/q_table.h"         /* q_table_bcast_col — an empty Update result fills its rows */
#include "qlang/io/q_splay.h"          /* mapped splays: from materializes, writes 'splay */
#include "qlang/io/q_io.h"             /* q_io_is_fsym / q_io_resource_table — resource From-resolve */
#include "qlang/io/q_provider.h"         /* provider carriers: qsql push / materialize */
#include "qlang/q_env.h"
#include "lang/internal.h"             /* ray_til_fn, ray_typed_null, ray_sorted_span, ray_sorted_bound */
#include "ops/idxop.h"                 /* the kind-neutral index fronts + routing counters */
#include "ops/rowsel.h"                /* ray_rowsel_to_indices */
#include "table/dict.h"                /* ray_dict_slots — keyed-table halves */
#include <math.h>
#include <stdlib.h>
#include <string.h>


static int is_empty_gen(ray_t* v) {
    return v && ((v->type == RAY_LIST && q_count(v) == 0) || RAY_IS_NULL(v));
}

/* no Where: any empty list, of any type (q 5, q-lint correctness.cases:1134) */
static int no_where(ray_t* c) {
    return !c || RAY_IS_NULL(c) || (q_type_is_iter(c) && c->type != RAY_TABLE && q_count(c) == 0);
}

static int is_bool_atom(ray_t* v, int truth) {
    return v && q_type_is_bool(v) && (v->b8 != 0) == truth;
}

/* one gather home for everything: x@idx via value-apply (law 7) */
static ray_t* gather(ray_t* x, ray_t* idx) {
    return q_eval_apply_value(x, &idx, 1);
}

/* an ATOM phrase result conforms to the row count: n#atom (law 8) */
static ray_t* conform_col(ray_t* v, int64_t n) {
    if (!v || RAY_IS_ERR(v) || !ray_is_atom(v)) return v;
    ray_t* na = ray_i64(n);
    ray_t* c = q_take_wrap(na, v);
    ray_release(na);
    ray_release(v);
    return c;
}

/* The source axis over BOTH From shapes — a table's columns, or a dict source's entries (owner ruling 2026-09-16:
 * `select`/`exec` over a dict is flip -> select -> flip back, and works for every dict).  Rows are the widest
 * non-atom entry's (an all-atom dict is one row); an ATOM entry is a constant column, answering as it is under the
 * full row set and conforming to a narrowed one — which is what lets a non-conformable dict ride the one ladder. */
static int64_t src_ncols(ray_t* t) { return q_type_is_dict(t) ? q_count(t) : ray_table_ncols(t); }

static ray_t* src_col(ray_t* t, int64_t c) {                 /* owned */
    if (q_type_is_dict(t)) return q_index_elem_at(ray_dict_vals(t), c);
    ray_t* col = ray_table_get_col_idx(t, c);
    if (col) ray_retain(col);
    return col;
}

static int64_t src_name(ray_t* t, int64_t c) {               /* -1: the entry has no name */
    if (!q_type_is_dict(t)) return ray_table_col_name(t, c);
    ray_t* k = ray_dict_keys(t);
    return k->type == RAY_SYM ? ray_read_sym(ray_data(k), c, RAY_SYM, k->attrs) : -1;
}

static int64_t src_count(ray_t* t) {
    if (!q_type_is_dict(t)) return q_count(t);
    int64_t n = -1, nc = q_count(t);
    for (int64_t c = 0; c < nc; c++) {
        ray_t* v = src_col(t, c);
        int64_t k = (v && !RAY_IS_ERR(v) && !ray_is_atom(v)) ? q_count(v) : -1;
        if (k > n) n = k;
        if (v) ray_release(v);
    }
    return n >= 0 ? n : (nc > 0 ? 1 : 0);
}

/* one entry at the rows (consumes v): a column gathers, a constant conforms — an atom idx is the row itself */
static ray_t* entry_at(ray_t* v, ray_t* idx) {
    if (!v || RAY_IS_ERR(v)) return v;
    if (ray_is_atom(v)) return ray_is_atom(idx) ? v : conform_col(v, q_count(idx));
    ray_t* r = gather(v, idx);
    ray_release(v);
    return r;
}

static ray_t* til_count(ray_t* t) {
    ray_t* n = ray_i64(src_count(t));
    ray_t* r = ray_til_fn(n);
    ray_release(n);
    return r ? r : q_err(QE_TYPE);
}

/* From-resolve (law 24): sym -> env; keyed -> 0!; dict -> itself (a dict source, owner 2026-09-16).
 * A `:...` RESOURCE resolves in the format-inference order:
 * explicit provider, then a recognised tabular suffix, then q's own object load (which is
 * what makes `:dir/` a splay and `:t` a serialized table) — an unrecognised one fails
 * rather than being guessed, and a plain STRING is never a table source.
 * Enum columns flow through ENUMERATED (wp/foreign-keys.md:59-64) — a phrase that
 * computes on one decays at its verb per the one apply-module law, never here.
 * *nkey (optional, caller-initialised) reports the source's key width so a caller can re-key.
 * A name resolving to a name is followed, but not forever: `x:`x` (or a hook's local `t` holding
 * its own table name, seen from the debugger) is 'type, not a stack overflow. */
#define QUES_FROM_HOPS 8

/* a dotted name reads its head column too: `sym.name` walks a foreign key from `sym`, where `a.b` may be a column */
static void phrase_name(int64_t id, ray_t** acc) {
    const int64_t* segs;
    if (ray_sym_segs(id, &segs) && !RAY_IS_ERR(*acc)) *acc = ray_vec_append(*acc, &segs[0]);
    if (!RAY_IS_ERR(*acc)) *acc = ray_vec_append(*acc, &id);
}

static void phrase_names(ray_t* x, ray_t** acc) {
    if (!x || RAY_IS_ERR(*acc)) return;
    if (x->type == -RAY_SYM) phrase_name(x->i64, acc);
    else if (x->type == RAY_SYM) {
        for (int64_t i = 0; i < q_count(x); i++) phrase_name(ray_vec_get_sym_id(x, i), acc);
    } else if (x->type == RAY_LIST) {
        for (int64_t i = 0; i < q_count(x); i++) phrase_names(((ray_t**)ray_data(x))[i], acc);
    } else if (q_type_is_dict(x)) {
        phrase_names(ray_dict_keys(x), acc);
        phrase_names(ray_dict_vals(x), acc);
    }
}

/* What a select names (kb/file-compression.md:150: "Columns are mapped for the duration of the select"): every
 * symbol in its where, by, select and sort phrases — a superset of its columns — or NULL for all of them: no
 * select phrase, or not a rank 4-6 select at all. */
static ray_t* ques_names(ray_t** q, int64_t n) {
    if (!q || is_empty_gen(q[3]) || (q_type_is_dict(q[3]) && q_count(q[3]) == 0)) return NULL;
    ray_t* acc = ray_vec_new(RAY_SYM, 8);
    for (int64_t i = 1; i < n; i++)
        if (i != 4) phrase_names(q[i], &acc);
    if (acc && !RAY_IS_ERR(acc)) return acc;
    if (acc) ray_error_free(acc);
    return NULL;
}

/* The columns of a deferred source its select did NOT map.  The phrase frames watch them (phrase_eval): a name that
 * reaches one at run time — `eval cn`, a symbol applied, a string valued — was a column the scan of the phrases
 * could not see, and the select is run again over every column rather than answer from a global of that name. */
static ray_t* g_unmapped;

static void ques_unmapped(ray_t* t, ray_t* mapped) {
    ray_t* acc = ray_vec_new(RAY_SYM, 8);
    for (int64_t c = 0; c < ray_table_ncols(t) && acc && !RAY_IS_ERR(acc); c++) {
        int64_t id = ray_table_col_name(t, c);
        if (!ray_table_get_col(mapped, id)) acc = ray_vec_append(acc, &id);
    }
    if (g_unmapped) ray_release(g_unmapped);
    g_unmapped = acc && !RAY_IS_ERR(acc) ? acc : NULL;
}

/* The select's partitioned per-query table and each of its rows' number within its partition: the virtual `i` a
 * phrase over that table sees (basics/qsql.md:250-252).  The table is borrowed, the numbers owned.  They are built
 * when a phrase names `i`, or on the run again once a phrase reached it at run time (`eval`), so `i` is left unbound
 * and watched until then. */
static ray_t* g_part_tbl;
static ray_t* g_part_rows;
static int    g_part_every;

static void part_rows_set(ray_t* tbl, ray_t* rows) {
    if (g_part_rows) ray_release(g_part_rows);
    g_part_tbl = tbl;
    g_part_rows = rows;
}

static ray_t* where_fold(ray_t* c, ray_t* t);
static ray_t* fby_subst(ray_t* tree, ray_t* t);

/* does a constraint name the partition column, and neither a column of t's own nor the row index? */
static int names_partition(ray_t* tree, ray_t* t, int64_t field) {
    ray_t* acc = ray_vec_new(RAY_SYM, 8);
    phrase_names(tree, &acc);
    if (!acc || RAY_IS_ERR(acc)) { if (acc) ray_error_free(acc); return 0; }
    int has = 0, other = 0;
    int64_t row = ray_sym_intern_runtime("i", 1);
    for (int64_t j = 0; j < q_count(acc); j++) {
        int64_t id = ray_vec_get_sym_id(acc, j);
        if (id == field) has = 1;
        else if (id == row || ray_table_get_col(t, id)) other = 1;
    }
    ray_release(acc);
    return has && !other;
}

/* does a phrase of the select name the virtual `i`?  Only then are the partition-relative row numbers built. */
static int ques_names_row(ray_t** q, int64_t qn) {
    ray_t* acc = ray_vec_new(RAY_SYM, 8);
    for (int64_t j = 1; j < qn; j++) phrase_names(q[j], &acc);
    if (!acc || RAY_IS_ERR(acc)) { if (acc) ray_error_free(acc); return 1; }
    int64_t row = ray_sym_intern_runtime("i", 1), hit = 0;
    for (int64_t j = 0; j < q_count(acc) && !hit; j++) hit = ray_vec_get_sym_id(acc, j) == row;
    ray_release(acc);
    return (int)hit;
}

/* A partitioned source resolves to ONE in-memory table for the query (kb/partition.md; basics/qsql.md:306-308): the
 * leading constraints that name only the partition column choose the partitions, answered over the partition
 * values; those partitions' named columns are read and razed, and *lead counts the constraints so answered — the
 * select runs the rest.  An exec reads the same table, so it answers what `exec … from select …` answers: kdb
 * refuses it (ref/exec.md:35-40), a deliberate extension.  NULL: the loaded database holds no table of that name. */
static ray_t* ques_partitioned(ray_t* t, ray_t* names, ray_t** q, int64_t qn, int64_t* lead) {
    if (qn > 4) return q_err(QE_NYI);                     /* ref/flip-splayed.md:23: nor select's extra arguments */
    ray_t* values = q ? q_splay_named_values() : NULL;
    if (values && RAY_IS_ERR(values)) return values;
    int64_t n = values && q[1] && q[1]->type == RAY_LIST ? q_count(q[1]) : 0, k = 0;
    ray_t* head = ray_list_new(n > 0 ? n : 1);
    for (int own = 1; own && k < n && !RAY_IS_ERR(head); k += own) {
        ray_t* tree = q_index_elem_at(q[1], k);
        own = tree && !RAY_IS_ERR(tree) && names_partition(tree, t, ray_table_col_name(values, 0));
        if (own) head = ray_list_append(head, tree);
        if (tree && RAY_IS_ERR(tree)) ray_error_free(tree);
        else if (tree) ray_release(tree);
    }
    ray_t* parts = RAY_IS_ERR(head) ? head : k ? where_fold(head, values) : NULL;
    ray_t* m = parts && RAY_IS_ERR(parts) ? parts : q_splay_named_map(t, names, parts);
    int ok = m && !RAY_IS_ERR(m) && lead;
    ray_t* rows = ok && (g_part_every || ques_names_row(q, qn)) ? q_splay_named_rows(t, parts) : NULL;
    if (parts && parts != m) ray_release(parts);
    if (head != m) ray_release(head);
    if (values) ray_release(values);
    if (rows && RAY_IS_ERR(rows)) { ray_release(m); return rows; }
    if (ok) {
        *lead = k;
        part_rows_set(m, rows);
    }
    return m;
}

/* `names`: the columns the select names (NULL = every one); `q`: its arguments, by which a partitioned source
 * chooses its partitions (NULL: no select), *lead then counting the constraints the partitions answered. */
static ray_t* ques_from_n(ray_t* t, int64_t* nkey, int hops, ray_t* names, ray_t** q, int64_t qn, int64_t* lead) {
    if (!t) return q_err(QE_TYPE);
    ray_t* pm = q_provider_from_table(t);   /* carrier / table coordinate: provider truth */
    if (pm) return pm;
    if (q_io_is_fsym(t)) {
        ray_t* v = q_io_resource_table(t);
        if (!v) v = q_eval_value_wrap(t);
        if (RAY_IS_ERR(v)) return v;
        ray_t* r = ques_from_n(v, nkey, hops + 1, names, q, qn, lead);
        ray_release(v);
        return r;
    }
    if (t->type == -RAY_SYM) {
        if (hops >= QUES_FROM_HOPS) return q_err(QE_TYPE);
        ray_t* v = q_env_handle_resolve(t->i64);
        if (!v) return q_err(QE_NAME);
        if (RAY_IS_ERR(v)) return v;
        ray_t* r = ques_from_n(v, nkey, hops + 1, names, q, qn, lead);
        ray_release(v);
        return r;
    }
    if (q_type_is_keyed(t)) {
        if (nkey) *nkey = ray_table_ncols(ray_dict_keys(t));
        return q_bang_enkey(0, t);
    }
    if (q_type_is_dict(t)) { ray_retain(t); return t; }
    if (q_splay_table_deferred(t)) {     /* mapped for this query; a missing dir is a column file the OS refuses, a name itself */
        int named = q_splay_table_named(t);
        ray_t* m = named ? ques_partitioned(t, names, q, qn, lead) : q_splay_deferred_map(t, names);
        if (m && !RAY_IS_ERR(m) && ray_table_ncols(m) < ray_table_ncols(t) + named) ques_unmapped(t, m);
        if (named && m == g_part_tbl && !g_part_rows) {
            int64_t row = ray_sym_intern_runtime("i", 1);
            if (!g_unmapped) g_unmapped = ray_vec_new(RAY_SYM, 1);
            if (g_unmapped && !RAY_IS_ERR(g_unmapped)) g_unmapped = ray_vec_append(g_unmapped, &row);
            if (g_unmapped && RAY_IS_ERR(g_unmapped)) { ray_error_free(g_unmapped); g_unmapped = NULL; }
        }
        if (m) return m;
        ray_t* s = ray_sym(q_splay_table_path(t));
        ray_t* nm = ray_sym_str(s->i64);                  /* borrowed */
        ray_t* e = q_io_is_fsym(s) ? q_splay_absent(t, names) : q_err_name(ray_str_ptr(nm), ray_str_len(nm));
        ray_release(s);
        return e;
    }
    if (q_type_is_table(t)) { ray_retain(t); return t; }
    return q_err(QE_TYPE);
}

static ray_t* ques_from(ray_t* t, int64_t* nkey) { return ques_from_n(t, nkey, 0, NULL, NULL, 0, NULL); }

/* one column of the from-value, OWNED (NULL = no such column) */
static ray_t* from_col_owned(ray_t* t, int64_t nm) {
    ray_t* c = ray_table_get_col(t, nm);
    if (c) ray_retain(c);
    return c;
}

/* funsql's idx starts as til n and only ever REFINES, so an identity idx is
 * common — but `?[t;i;p]` hands USER i straight in, so identity is verified,
 * never inferred from the length alone */
static int idx_is_identity(ray_t* idx, int64_t n) {
    if (!idx || idx->type != RAY_I64 || q_count(idx) != n) return 0;
    const int64_t* p = (const int64_t*)ray_data(idx);
    for (int64_t j = 0; j < n; j++)
        if (p[j] != j) return 0;
    return 1;
}

static ray_t* col_self(void* ctx, ray_t* col) { (void)ctx; ray_retain(col); return col; }

/* a dict source at rows: every entry at idx, keys kept (`flip (flip d) idx` for the dicts that flip) */
static ray_t* dict_rows(ray_t* d, ray_t* idx) {
    int64_t nc = q_count(d);
    ray_t* vals = ray_list_new(nc > 0 ? nc : 1);
    for (int64_t c = 0; c < nc && !RAY_IS_ERR(vals); c++) {
        ray_t* g = entry_at(src_col(d, c), idx);
        if (!g || RAY_IS_ERR(g)) { ray_release(vals); return g ? g : q_err(QE_TYPE); }
        vals = ray_list_append(vals, g);
        ray_release(g);
    }
    if (RAY_IS_ERR(vals)) return vals;
    ray_t* c = q_list_collapse(vals);
    ray_release(vals);
    if (!c || RAY_IS_ERR(c)) return c ? c : q_err(QE_TYPE);
    ray_t* r = q_bang(ray_dict_keys(d), c);
    ray_release(c);
    return r;
}

/* rows of the from-value at idx: an identity idx takes the value itself without a copy — a mapped table as a
 * fresh block over the same columns, so the result is derived and plain (ref/dotq.md `.Q.qp select from B` -> 0) */
static ray_t* from_rows(ray_t* t, ray_t* idx) {
    ray_t* use = idx_is_identity(idx, src_count(t)) ? NULL : idx;
    if (use) return q_type_is_dict(t) ? dict_rows(t, use) : gather(t, use);
    if (q_splay_table_path(t)) return q_table_map_cols(col_self, NULL, t);
    ray_retain(t);
    return t;
}

/* Law 4: THE evaluator runs the phrase inside one NON-barrier scope (qsql.md
 * name order: column -> enclosing locals -> global in the SESSION `\d`, not the
 * lambda's defining one); virtual `i` = idx.  `only` (NULL = every column) names the columns a phrase known to read
 * no other is bound. */
static ray_t* phrase_eval_cols(ray_t* tree, ray_t* t, ray_t* idx, ray_t* only, bool full) {
    if (q_env_frame_push(0) != RAY_OK) return q_err(QE_STACK);
    ray_t* err = NULL;
    int ident = full || idx_is_identity(idx, src_count(t));
    {
        /* the narrowing law: an identity idx binds the column ITSELF — the
         * per-element gather here was the projection cliff that priced
         * `select c1 from m` by the table's WIDTH (PLAN.md 2026-08-04) */
        int64_t nc = src_ncols(t);
        for (int64_t c = 0; c < nc && !err; c++) {
            int64_t nm = src_name(t, c);
            if (only && !q_eval_symvec_has(only, nm)) continue;
            ray_t* col = src_col(t, c);
            ray_t* g = ident ? col : entry_at(col, idx);
            if (!g || RAY_IS_ERR(g)) { err = g ? g : q_err(QE_TYPE); break; }
            if (nm >= 0) q_env_local_set(nm, g);            /* retains */
            ray_release(g);
        }
    }
    ray_t* rows = !err && idx && g_part_rows && t == g_part_tbl ? q_index_at(g_part_rows, &idx, 1) : NULL;
    if (rows && RAY_IS_ERR(rows)) err = rows;
    else if (!err && idx && (rows || t != g_part_tbl)) q_env_local_set(ray_sym_intern_runtime("i", 1), rows ? rows : idx);
    if (rows && !RAY_IS_ERR(rows)) ray_release(rows);
    q_env_frame_watch(g_unmapped);
    q_dbg_hold_t hold = q_dbg_hold();              /* the phrase tree is not the frame's text: its caret stays on the query */
    int64_t scope = q_env_scope(Q_ENV_SCOPE_SESSION);
    ray_t* sub = err ? NULL : fby_subst(tree, t);
    ray_t* r = err ? err : q_eval_apply_concrete(q_eval(sub ? sub : tree));
    if (sub) ray_release(sub);
    q_env_scope(scope);
    q_dbg_release(hold);
    q_env_frame_pop();
    return r;
}

/* A phrase binds only the columns it names, as by_runs binds them, so narrowed rows never pay for the table's width:
 * a name read at run time (`eval cn`) resolves outside this frame either way.  A deferred source binds every column
 * it mapped, as its run-time watch (g_unmapped) expects. */
static ray_t* phrase_eval_rows(ray_t* tree, ray_t* t, ray_t* idx, bool full) {
    if (g_unmapped) return phrase_eval_cols(tree, t, idx, NULL, full);
    ray_t* names = ray_vec_new(RAY_SYM, 4);
    phrase_names(tree, &names);
    if (RAY_IS_ERR(names)) { ray_error_free(names); return phrase_eval_cols(tree, t, idx, NULL, full); }
    ray_t* r = phrase_eval_cols(tree, t, idx, names, full);
    ray_release(names);
    return r;
}

static ray_t* phrase_eval(ray_t* tree, ray_t* t, ray_t* idx) {
    return phrase_eval_rows(tree, t, idx, false);
}

/* idx[where r] — the one refinement step every constraint ends in.  Consumes r. */
static ray_t* where_refine(ray_t* idx, ray_t* r) {
    if (r && q_type_is_bool(r)) r = conform_col(r, q_count(idx));   /* a boolean atom keeps every row or none (q 5) */
    ray_t* w = (r && !RAY_IS_ERR(r)) ? q_where_wrap(r) : r;
    if (r && w != r) ray_release(r);
    ray_t* nidx = (w && !RAY_IS_ERR(w)) ? gather(idx, w) : w;
    if (w && nidx != w) ray_release(w);
    return nidx ? nidx : q_err(QE_TYPE);
}

static int idx_is_ascending(ray_t* idx, bool* distinct) {
    int64_t n = q_count(idx);
    const int64_t* p = (const int64_t*)ray_data(idx);
    for (int64_t j = 1; j < n; j++) {
        if (p[j] < p[j - 1]) return 0;
        *distinct &= p[j] != p[j - 1];
    }
    return 1;
}

static ray_t* rows_new(int64_t n) {
    ray_t* r = ray_vec_new(RAY_I64, n > 0 ? n : 1);
    if (!RAY_IS_ERR(r)) r->len = n;
    return r;
}

/* the positions in [lo, hi) then in [lo2, hi2), read through the ascending ids pos, or as they are (pos NULL) */
static ray_t* rows_runs(const int64_t* pos, int64_t lo, int64_t hi, int64_t lo2, int64_t hi2) {
    int64_t a = hi > lo ? hi - lo : 0, b = hi2 > lo2 ? hi2 - lo2 : 0;
    ray_t* r = rows_new(a + b);
    if (RAY_IS_ERR(r)) return r;
    int64_t* d = (int64_t*)ray_data(r);
    for (int64_t i = 0; i < a; i++) d[i] = pos ? pos[lo + i] : lo + i;
    for (int64_t i = 0; i < b; i++) d[a + i] = pos ? pos[lo2 + i] : lo2 + i;
    return r;
}

/* a front's rowsel (consumed; NULL = it declined) as the ascending id vector it flattens to */
static ray_t* rows_of_rowsel(ray_t* sel) {
    ray_t* r = sel ? ray_rowsel_to_indices(sel) : NULL;
    if (sel) ray_rowsel_release(sel);
    return r;
}

static int cmp_i64_pair(const void* a, const void* b) {
    int64_t x = *(const int64_t*)a, y = *(const int64_t*)b;
    return (x > y) - (x < y);
}

/* rows of a sorted column with a value in `set`: one span per needle, the spans ordered and merged (distinct values
 * give disjoint spans, equal needles the same span); the `in` primitive's m <= n/32 guard, the scan past it */
static ray_t* rows_sorted_in(ray_t* col, ray_t* set) {
    int64_t m = q_count(set), n = q_count(col);
    if (set->type != col->type || (set->attrs & RAY_ATTR_HAS_NULLS) || m > n / 32) return NULL;
    int64_t* sp = (int64_t*)malloc(sizeof(int64_t) * 2 * (size_t)(m > 0 ? m : 1));
    if (!sp) return NULL;
    int64_t spans = 0;
    int64_t total = 0;
    for (int64_t i = 0; i < m; i++) {
        ray_t* e = q_index_elem_at(set, i);
        int64_t lo, hi;
        int ok = e && !RAY_IS_ERR(e) && ray_sorted_span(col, e, NULL, &lo, &hi);
        if (e) ray_release(e);
        if (!ok) { free(sp); return NULL; }
        /* A miss can have the same lower bound as a hit. Only hits participate in deduplication. */
        if (lo < hi) {
            sp[2 * spans] = lo;
            sp[2 * spans + 1] = hi;
            spans++;
        }
    }
    qsort(sp, (size_t)spans, 2 * sizeof(int64_t), cmp_i64_pair);
    for (int64_t i = 0; i < spans; i++)
        if (i == 0 || sp[2 * i] != sp[2 * i - 2]) total += sp[2 * i + 1] - sp[2 * i];
    ray_t* r = rows_new(total);
    if (!RAY_IS_ERR(r)) {
        int64_t* d = (int64_t*)ray_data(r);
        for (int64_t i = 0, k = 0; i < spans; i++)
            if (i == 0 || sp[2 * i] != sp[2 * i - 2])
                for (int64_t j = sp[2 * i]; j < sp[2 * i + 1]; j++) d[k++] = j;
    }
    free(sp);
    return r;
}

typedef enum { WA_EQ, WA_IN, WA_WITHIN, WA_NE, WA_LT, WA_LE, WA_GT, WA_GE } where_attr_op;

/* The rows comparing as op, given the half-open bounds [lo, hi) in source positions of the items equal to the
 * constant (`within`: inside the pair).  The rows are the positions 0..n-1, or the ascending ids sub keeps of them,
 * where each bound is found by binary search, so the rows read are the rows kept.  Each op is one run, `<>` two. */
static ray_t* rows_compare(where_attr_op op, int64_t lo, int64_t hi, int64_t n, ray_t* sub) {
    const int64_t* pos = NULL;
    if (sub) {
        ray_t* k = rows_new(2);
        if (RAY_IS_ERR(k)) return k;
        ((int64_t*)ray_data(k))[0] = lo;
        ((int64_t*)ray_data(k))[1] = hi;
        n = q_count(sub);
        lo = ray_sorted_bound(sub, 0, n, k, 0, 0);
        hi = ray_sorted_bound(sub, 0, n, k, 1, 0);
        ray_release(k);
        pos = (const int64_t*)ray_data(sub);
    }
    switch (op) {
    case WA_LT: return rows_runs(pos, 0, lo, 0, 0);
    case WA_LE: return rows_runs(pos, 0, hi, 0, 0);
    case WA_GT: return rows_runs(pos, hi, n, 0, 0);
    case WA_GE: return rows_runs(pos, lo, n, 0, 0);
    case WA_NE: return rows_runs(pos, 0, lo, hi, n);
    default:    return rows_runs(pos, lo, hi, 0, 0);
    }
}

static int64_t clip_position(double x, int64_t n) {
    return x <= 0 ? 0 : x >= (double)n ? n : (int64_t)x;
}

/* lo and hi for `i op v` over n rows, by arithmetic: i is the source position (basics/qsql.md:248).  False where v is
 * not a non-null long, int or float, an int is infinite, or the float tolerance (basics/precision.md) could make an
 * integer next to v equal it. */
static bool i_bounds(ray_t* v, int64_t n, int64_t* lo, int64_t* hi) {
    if (!ray_is_atom(v) || RAY_ATOM_IS_NULL(v)) return false;
    bool fl = q_type_is_float_tag(v->type), narrow = q_type_widens(v->type, RAY_I64);
    if (!fl && !narrow && v->type != -RAY_I64) return false;
    double d = as_f64(v), f = floor(d);
    if (narrow && q_type_is_inf(v)) return false;
    double near[3] = { f - 1, f, f + 1 };
    for (int j = 0; fl && j < 3; j++)
        if (near[j] != d && ray_cmp_tol_eq(near[j], d)) return false;
    *lo = clip_position(ceil(d), n);
    *hi = clip_position(f + 1, n);
    return true;
}

/* The cells tolerantly equal to k from p outward (basics/precision.md:135): on a sorted column the values tolerantly
 * equal to a finite k are one interval holding k, so from an exact bound they are a prefix, galloped then bisected. */
static int64_t tolerant_band(ray_t* col, double k, int64_t p, int64_t dir, int64_t m) {
    int64_t in = 0, out = m;
    for (int64_t j = 0; j < out; j = 2 * j + 1) {
        if (!ray_cmp_tol_eq(ray_vec_get_f64(col, p + dir * j), k)) out = j;
        else in = j + 1;
    }
    while (in < out) {
        int64_t j = in + (out - in) / 2;
        if (ray_cmp_tol_eq(ray_vec_get_f64(col, p + dir * j), k)) in = j + 1;
        else out = j;
    }
    return in;
}

/* lo and hi for a sorted column against v (`within`: the pair's ends), off ray_sorted_span and wherever it declines.
 * Its search is exact, so on a real, float or datetime column each bound then moves across the cells tolerantly equal
 * to its end: every verb here compares with tolerance (basics/precision.md § Use).  Guids take the lane for = and
 * within only. */
static bool sorted_bounds(ray_t* col, ray_t* v, where_attr_op op, int64_t* lo, int64_t* hi) {
    if (op == WA_IN || q_enum_is(col) || !ray_attr_is_sorted(col)) return false;
    if (op != WA_EQ && op != WA_WITHIN && col->type == RAY_GUID) return false;
    if (op == WA_WITHIN ? !ray_is_vec(v) || q_count(v) != 2
                        : !ray_is_atom(v) || v->type != -col->type || atom_is_oob_null(v)) return false;
    ray_idx_consults[IDX_SITE_FILTER_RANGE]++;
    ray_t* a = op == WA_WITHIN ? q_index_elem_at(v, 0) : (ray_retain(v), v);
    ray_t* b = op == WA_WITHIN ? q_index_elem_at(v, 1) : NULL;
    bool ok = a && !RAY_IS_ERR(a) && (op != WA_WITHIN || (b && !RAY_IS_ERR(b))) && ray_sorted_span(col, a, b, lo, hi);
    if (ok && (q_type_is_float_tag(col->type) || RAY_IS_TEMPORALF(col->type))) {
        *lo -= tolerant_band(col, as_f64(a), *lo - 1, -1, *lo);
        *hi += tolerant_band(col, as_f64(b ? b : a), *hi, 1, q_count(col) - *hi);
    }
    if (a) ray_release(a);
    if (b) ray_release(b);
    if (ok) ray_idx_hits[IDX_SITE_FILTER_RANGE]++;
    return ok;
}

/* The rows of the FULL column a constraint keeps, off its index or the sorted lane of `in` — NULL when neither
 * applies, or the index would return more than limit rows.  The needle carries the column's own type (a widening
 * pair is the verb's law); a null needle stays with the verb. */
static ray_t* attr_rows(ray_t* col, ray_t* v, where_attr_op op, int64_t limit) {
    if (op != WA_EQ && op != WA_IN) return NULL;
    if (q_enum_is(col)) {                               /* an indexed enum is asked in position space */
        ray_t* k = ray_index_has(col) && ray_is_atom(v) == (op == WA_EQ) ? q_enum_keys(col, v) : NULL;
        if (!k) return NULL;
        ray_idx_consults[IDX_SITE_FILTER_HASH]++;
        ray_t* r = rows_of_rowsel(op == WA_EQ ? ray_index_eq_rowsel(col, k->i64, limit) : ray_index_in_rowsel(col, k, limit));
        ray_release(k);
        if (r) ray_idx_hits[IDX_SITE_FILTER_HASH]++;
        return r;
    }
    /* A PART index keys every row, nulls among them. Sorted bounds check
     * nullable columns under their own type rules. */
    bool indexed = ray_index_has(col) &&
                   (!(col->attrs & RAY_ATTR_HAS_NULLS) || ray_index_wake(col) == RAY_IDX_PART);
    int64_t key;
    if (op == WA_IN) {
        if (!ray_is_vec(v)) return NULL;
        if (indexed) {
            ray_idx_consults[IDX_SITE_FILTER_HASH]++;
            ray_t* r = rows_of_rowsel(ray_index_in_rowsel(col, v, limit));
            if (r) { ray_idx_hits[IDX_SITE_FILTER_HASH]++; return r; }
        }
        if (!ray_attr_is_sorted(col)) return NULL;
        ray_idx_consults[IDX_SITE_FILTER_RANGE]++;
        ray_t* r = rows_sorted_in(col, v);
        if (r) ray_idx_hits[IDX_SITE_FILTER_RANGE]++;
        return r;
    }
    if (!ray_is_atom(v) || v->type != -col->type || atom_is_oob_null(v) || !indexed) return NULL;
    if (!ray_index_atom_key(col, v, &key)) return NULL;
    ray_idx_consults[IDX_SITE_FILTER_HASH]++;
    ray_t* r = rows_of_rowsel(ray_index_eq_rowsel(col, key, limit));
    if (r) ray_idx_hits[IDX_SITE_FILTER_HASH]++;
    return r;
}

/* The index answers a constraint only when the rows it reads are at most this share of the rows still selected, the
 * rows the scan would read: past it the verb over those rows is cheaper.  Measured on the TAQ day (9.2M quotes,
 * `g#sym`, rows weighted by merge levels): the index won up to 0.52 of the whole table and lost from 0.68; after a
 * narrowing to 1M-4M rows the crossover fell to 0.12-0.25. */
#define WHERE_INDEX_SELECTIVITY 0.4

/* A deferred source's run-time watch may reach `i` too (g_unmapped). */
static bool phrase_may_read_i(ray_t* x) {
    if (g_unmapped) return true;
    ray_t* names = ray_vec_new(RAY_SYM, 4);
    phrase_names(x, &names);
    if (RAY_IS_ERR(names)) { ray_error_free(names); return true; }
    bool r = q_eval_symvec_has(names, ray_sym_intern_runtime("i", 1));
    ray_release(names);
    return r;
}

/* Law 6 over index rows: rows are over the FULL column, so the entries of idx among them are kept, in idx's order
 * (both ascending, idx's duplicates kept).  Consumes rows. */
static ray_t* idx_restrict(ray_t* idx, bool ident, bool distinct, ray_t* rows) {
    if (ident) return rows;
    int64_t ni = q_count(idx), nr = q_count(rows), k = 0;
    const int64_t* d = (const int64_t*)ray_data(idx);
    const int64_t* r = (const int64_t*)ray_data(rows);
    ray_t* out = rows_new(distinct && nr < ni ? nr : ni);
    if (RAY_IS_ERR(out)) { ray_release(rows); return out; }
    int64_t* o = (int64_t*)ray_data(out);
    for (int64_t i = 0, j = 0; i < ni; i++) {
        while (j < nr && r[j] < d[i]) j++;
        if (j < nr && r[j] == d[i]) o[k++] = d[i];
    }
    out->len = k;
    ray_release(rows);
    return out;
}

/* A `col = x` / `x = col` / `col in x` / `col within x` constraint on an attributed column (set-attribute.md:127:
 * the where clause is where `=`/`within` answer positions) takes its rows off the index; a comparison (`<>` `<` `<=`
 * `>` `>=`, either way round) on a sorted column, or of `i`, takes them as runs.  A literal right operand
 * is taken as is; any other is evaluated once, as the phrase would (right to left, same scope), and when no lane
 * applies the verb runs on that value — so nothing evaluates twice.  NULL = not this shape, or idx is not an
 * ascending subsequence: the phrase evaluates as before.  A mapped column answers like any other: its lookup reads
 * the index and the cells at the edges of the runs it keeps, never the column. */
static ray_t* where_attr(ray_t* tree, ray_t* t, ray_t** current) {
    if (!tree || tree->type != RAY_LIST || q_count(tree) != 3 || q_type_is_dict(t)) return NULL;
    ray_t** e = (ray_t**)ray_data(tree);
    if (!e[0] || !e[1] || !e[2]) return NULL;
    static const struct { const char* name; where_attr_op op, swap; } verbs[] = {
        { "=", WA_EQ, WA_EQ }, { "<>", WA_NE, WA_NE }, { "<", WA_LT, WA_GT }, { "<=", WA_LE, WA_GE },
        { ">", WA_GT, WA_LT }, { ">=", WA_GE, WA_LE }, { "in", WA_IN, WA_IN }, { "within", WA_WITHIN, WA_WITHIN } };
    size_t w = 0, nw = sizeof verbs / sizeof verbs[0];
    while (w < nw && e[0] != q_registry_lookup_name(verbs[w].name, strlen(verbs[w].name), Q_DYADIC)) w++;
    if (w == nw) return NULL;
    bool swapped = verbs[w].op != WA_IN && verbs[w].op != WA_WITHIN && e[1]->type != -RAY_SYM &&
                   e[1]->type != RAY_LIST && e[2]->type == -RAY_SYM;
    where_attr_op op = swapped ? verbs[w].swap : verbs[w].op;
    ray_t* cn = swapped ? e[2] : e[1];
    /* i is the virtual column even beside a column of that name, as the phrase binds it (phrase_eval_cols); over a
     * partitioned table it numbers each partition's rows (basics/qsql.md:252), which stays with the verb */
    bool is_i = cn->type == -RAY_SYM && cn->i64 == ray_sym_intern_runtime("i", 1);
    bool row = is_i && op != WA_IN && op != WA_WITHIN && t != g_part_tbl;
    ray_t* col = cn->type == -RAY_SYM && !is_i ? ray_table_get_col(t, cn->i64) : NULL;       /* borrowed */
    if (!row && (!col || !(ray_index_has(col) || ray_attr_is_sorted(col)))) return NULL;
    ray_t* idx = *current;
    bool ident = !idx || idx_is_identity(idx, src_count(t));
    bool distinct = true;
    if (!ident && !idx_is_ascending(idx, &distinct)) return NULL;
    ray_t* x = swapped ? e[1] : e[2];
    bool expression = x->type == -RAY_SYM || x->type == RAY_LIST;
    /* Only a right side that reads the virtual i needs the whole table's row ids. */
    if (expression && !idx && phrase_may_read_i(x)) {
        idx = *current = til_count(t);
        if (RAY_IS_ERR(idx)) return idx;
    }
    q_dbg_hold_t hold = q_dbg_hold();
    ray_t* v = expression ? phrase_eval_rows(x, t, idx, ident) : q_eval(x);
    q_dbg_release(hold);
    if (!v || RAY_IS_ERR(v)) return v ? v : q_err(QE_TYPE);
    int64_t limit = (int64_t)((double)(ident ? src_count(t) : q_count(idx)) * WHERE_INDEX_SELECTIVITY);
    ray_t* rows = row ? NULL : attr_rows(col, v, op, limit);
    if (rows && !RAY_IS_ERR(rows)) rows = idx_restrict(idx, ident, distinct, rows);
    int64_t lo, hi, n = src_count(t);
    if (!rows && (row ? i_bounds(v, n, &lo, &hi) : sorted_bounds(col, v, op, &lo, &hi)))
        rows = rows_compare(op, lo, hi, n, ident ? NULL : idx);
    if (rows) { ray_release(v); return rows; }
    if (!idx) {
        idx = *current = til_count(t);
        if (RAY_IS_ERR(idx)) { ray_release(v); return idx; }
    }
    ray_t* cv = row ? (ray_retain(idx), idx) : ident ? (ray_retain(col), col) : gather(col, idx);
    ray_t* av[2] = { swapped ? v : cv, swapped ? cv : v };
    ray_t* r = (cv && !RAY_IS_ERR(cv)) ? q_eval_apply_value(e[0], av, 2) : cv;
    if (cv && r != cv) ray_release(cv);
    ray_release(v);
    return where_refine(idx, r);
}

/* Law 6: SUCCESSIVE refinement — each constraint sees only the rows the
 * previous ones kept; idx:=idx[where result].  A symbol vector (a collapsed
 * enlist) is that many bare-column constraints. NULL idx is the whole
 * source, materialized only if a predicate or the result needs it. */
static ray_t* where_fold(ray_t* c, ray_t* t) {
    if (no_where(c)) return til_count(t);
    if (c->type != RAY_LIST && c->type != RAY_SYM) return q_err(QE_TYPE);
    ray_t* idx = NULL;
    int64_t n = q_count(c);
    for (int64_t j = 0; j < n; j++) {
        ray_t* tree = q_index_elem_at(c, j);
        ray_t* nidx = (tree && !RAY_IS_ERR(tree)) ? where_attr(tree, t, &idx) : tree;
        if (!nidx) {
            bool full = !idx;
            if (full) idx = til_count(t);
            nidx = RAY_IS_ERR(idx) ? idx : where_refine(idx, phrase_eval_rows(tree, t, idx, full));
        }
        if (tree && nidx != tree) ray_release(tree);
        if (idx && idx != nidx) ray_release(idx);
        if (!nidx || RAY_IS_ERR(nidx)) return nidx ? nidx : q_err(QE_TYPE);
        idx = nidx;
    }
    return idx;
}

/* every phrase of rng -> owned LIST of columns; atoms conform unless exec */
static ray_t* sel_cols(ray_t* rng, ray_t* t, ray_t* idx, int conform) {
    int64_t nc = q_count(rng);
    int64_t n = q_count(idx);
    ray_t* vals = ray_list_new(nc > 0 ? nc : 1);
    for (int64_t j = 0; j < nc && !RAY_IS_ERR(vals); j++) {
        ray_t* tree = q_index_elem_at(rng, j);
        ray_t* v = (tree && !RAY_IS_ERR(tree)) ? phrase_eval(tree, t, idx) : tree;
        if (tree && v != tree) ray_release(tree);
        if (conform) v = conform_col(v, n);
        if (!v || RAY_IS_ERR(v)) { ray_release(vals); return v ? v : q_err(QE_TYPE); }
        vals = ray_list_append(vals, v);
        ray_release(v);
    }
    return vals;
}

/* A qSQL result table never holds one name twice: a collision WITHIN one name
 * list renames the later column by the derived-name suffix (basics/qsql.md:168,
 * :234 `c1 c11`).  The parser already aliased a select's list (where the
 * cols-vs-groups 'dup lives); this seam covers the functional door and grouped
 * exec.  Raw construction stays permissive — `` `p`o`p!1 2 3 `` and `flip` of
 * such a dict are legal values, so `!`/`flip` must not learn this rule.
 * Both args borrowed, as q_bang's are. */
static ray_t* bang_unique(ray_t* names, ray_t* vals) {
    int64_t n = names && names->type == RAY_SYM ? q_count(names) : 0;
    ray_t* out = NULL;
    for (int64_t i = 1; i < n && !out; i++)
        for (int64_t j = 0; j < i && !out; j++)
            if (ray_read_sym(ray_data(names), i, RAY_SYM, names->attrs) ==
                ray_read_sym(ray_data(names), j, RAY_SYM, names->attrs))
                out = ray_sym_vec_new(RAY_SYM_W64, n);
    if (!out) return q_bang(names, vals);
    for (int64_t i = 0; i < n && !RAY_IS_ERR(out); i++) {
        int64_t id = ray_read_sym(ray_data(names), i, RAY_SYM, names->attrs);
        id = q_name_dedup(id, (const int64_t*)ray_data(out), i);
        out = ray_vec_append(out, &id);
    }
    if (RAY_IS_ERR(out)) return out;
    ray_t* d = q_bang(out, vals);
    ray_release(out);
    return d;
}

/* x applies an aggregate or `count`, read off the manifest's family column */
static int agg_head(ray_t* x) {
    int64_t n = x && x->type == RAY_LIST ? q_count(x) : 0;
    ray_t** e = n ? (ray_t**)ray_data(x) : NULL;
    if (n < 2 || n > 3 || !e[0]) return 0;
    const q_op_t* row = e[0]->type == (n == 2 ? RAY_UNARY : RAY_BINARY)
                            ? q_registry_row_of(e[0], n == 2 ? Q_MONADIC : Q_DYADIC) : NULL;
    return q_registry_family(row) == Q_FAM_AGGREGATE ||
           (n == 2 && e[0] == q_registry_lookup_name("count", 5, Q_MONADIC));
}

/* The AGGREGATE law (basics/qsql.md:430): phrases that ALL gave atoms, or are
 * an explicit aggregate (qsql.md §Special functions, "enlisting results"), make
 * the ONE-row result table — `select sum a from ([]a:1 2 3)` is a single 6,
 * `select first w` one row holding a string.  It is qSQL's law, not `flip`'s:
 * an all-atom column dict is 'rank everywhere else, so a Select states the
 * exception itself.  trees (borrowed, NULL for none) are the phrases.  Consumes vals. */
static ray_t* agg_conform(ray_t* vals, ray_t* trees) {
    int64_t n = vals->type == RAY_LIST ? q_count(vals) : 0;
    if (n == 0) return vals;
    ray_t** e = (ray_t**)ray_data(vals);
    ray_t** tr = trees && trees->type == RAY_LIST ? (ray_t**)ray_data(trees) : NULL;
    for (int64_t i = 0; i < n; i++)
        if (!e[i] || !(ray_is_atom(e[i]) || (tr && agg_head(tr[i])))) return vals;
    ray_t* out = ray_list_new(n);
    for (int64_t i = 0; i < n && !RAY_IS_ERR(out); i++) {
        ray_t* c = q_enlist_wrap(&e[i], 1);
        if (!c || RAY_IS_ERR(c)) { ray_release(out); ray_release(vals); return c ? c : q_err(QE_OOM); }
        out = ray_list_append(out, c);
        ray_release(c);
    }
    ray_release(vals);
    return out;
}

/* Law 8: a phrase-columns result table IS `flip names!cols` — and `flip` IS
 * the conform law, so a Select hands it the RAW phrase values: an atom beside
 * a column rides that column's length.  A By key instead spans the rows, so it
 * conforms first; an all-atom phrase list takes the aggregate law above. */
static ray_t* cols_table(ray_t* names, ray_t* rng, ray_t* t, ray_t* idx, int conform) {
    ray_t* vals = sel_cols(rng, t, idx, conform);
    if (RAY_IS_ERR(vals)) return vals;
    int dict = q_type_is_dict(t);            /* a dict source's Select is names!values: the flip back */
    if (dict) { ray_t* c = q_list_collapse(vals); ray_release(vals); vals = c; }
    else vals = agg_conform(vals, conform ? NULL : rng);
    if (!vals || RAY_IS_ERR(vals)) return vals ? vals : q_err(QE_TYPE);
    ray_t* d = bang_unique(names, vals);
    ray_release(vals);
    if (!d || RAY_IS_ERR(d) || dict) return d ? d : q_err(QE_TYPE);
    ray_t* r = q_flip_wrap(d);
    ray_release(d);
    return r;
}

static ray_t* sel_table(ray_t* a, ray_t* t, ray_t* idx) {
    return cols_table(ray_dict_keys(a), ray_dict_vals(a), t, idx, 0);
}

/* Exec at b=() (law 11): () -> last row; sym/tree -> value; dict unconformed */
static ray_t* exec_shape(ray_t* a, ray_t* t, ray_t* idx) {
    if (is_empty_gen(a)) {
        ray_t* rows = from_rows(t, idx);
        if (!rows || RAY_IS_ERR(rows)) return rows ? rows : q_err(QE_TYPE);
        int64_t n = src_count(rows), j = n > 0 ? n - 1 : 0;
        ray_t* last = ray_i64(j);
        ray_t* r = q_type_is_dict(rows) ? dict_rows(rows, last) : q_index_elem_at(rows, j);
        ray_release(last);
        ray_release(rows);
        return r;
    }
    if (q_type_is_dict(a)) {
        ray_t* vals = sel_cols(ray_dict_vals(a), t, idx, 0);
        if (RAY_IS_ERR(vals)) return vals;
        ray_t* c = q_list_collapse(vals);
        ray_release(vals);
        if (!c || RAY_IS_ERR(c)) return c ? c : q_err(QE_TYPE);
        ray_t* d = q_bang(ray_dict_keys(a), c);
        ray_release(c);
        return d;
    }
    return phrase_eval(a, t, idx);
}

/* Rank 5 (law 9): n#r, pair (i;j) is j#i _ r; "up to n" clamps (ref/select.md).
 * r is the post-Where ROW INDEX, not the finished result — select.md:121 takes
 * the first n rows BEFORE the Select phrase runs (divergent for aggregates). */
static ray_t* limit_apply(ray_t* nspec, ray_t* r) {
    if (!r || RAY_IS_ERR(r)) return r;
    int64_t cnt = q_count(r);
    if (q_type_is_int_atom(nspec) && !RAY_ATOM_IS_NULL(nspec)) {
        int64_t n = q_type_iatom_val(nspec);
        if (n > cnt) n = cnt;
        if (n < -cnt) n = -cnt;
        ray_t* na = ray_i64(n);
        ray_t* out = q_take_wrap(na, r);
        ray_release(na);
        ray_release(r);
        return out;
    }
    if (q_type_is_int_vec(nspec) && q_count(nspec) == 2) {
        ray_t* ia = q_index_elem_at(nspec, 0);
        ray_t* ja = q_index_elem_at(nspec, 1);
        int64_t i = q_type_iatom_val(ia), j = q_type_iatom_val(ja);
        ray_release(ia);
        ray_release(ja);
        if (i < 0 || j < 0) { ray_release(r); return q_err(QE_DOMAIN); }
        ray_t* na = ray_i64(i);
        ray_t* d = q_drop_wrap(na, r);
        ray_release(na);
        ray_release(r);
        if (!d || RAY_IS_ERR(d)) return d ? d : q_err(QE_TYPE);
        int64_t left = q_count(d);
        if (j > left) j = left;
        na = ray_i64(j);
        ray_t* out = q_take_wrap(na, d);
        ray_release(na);
        ray_release(d);
        return out;
    }
    ray_release(r);
    return q_err(QE_TYPE);
}


/* a value table from names + ready column list (no conform, no re-eval) */
static ray_t* named_table(ray_t* names, ray_t* cols) {
    ray_t* d = bang_unique(names, cols);
    if (!d || RAY_IS_ERR(d)) return d ? d : q_err(QE_TYPE);
    ray_t* r = q_flip_wrap(d);
    ray_release(d);
    return r;
}

/* ===== by (wave 3): laws 14-16 on the wave-1 group core ================== */

/* b -> (names, trees): dict keys!range; a sym atom/vector IS both — the
 * name and the column phrase.  Owned result + owned *trees_out. */
static ray_t* by_specs(ray_t* b, ray_t** trees_out) {
    *trees_out = NULL;
    if (q_type_is_dict(b)) {
        ray_t* k = ray_dict_keys(b);
        ray_t* v = ray_dict_vals(b);
        ray_retain(k);
        ray_retain(v);
        *trees_out = v;
        return k;
    }
    ray_t* sv = (b->type == -RAY_SYM) ? q_enlist_wrap(&b, 1)
                                      : (ray_retain(b), b);
    if (!sv || RAY_IS_ERR(sv)) return sv;
    ray_retain(sv);
    *trees_out = sv;
    return sv;
}

/* per group: the ORIGINAL row numbers, idx@positions (law 14) — or the positions themselves under a NULL idx,
 * when they already are original rows — the groups taken in `ord` order, so every by-consumer is handed law 15
 * already done */
static ray_t* by_orig_idx(ray_t* idx, ray_t* gv, ray_t* ord) {
    int64_t ng = q_count(gv);
    ray_t* out = ray_list_new(ng > 0 ? ng : 1);
    for (int64_t j = 0; j < ng && !RAY_IS_ERR(out); j++) {
        ray_t* pos = q_index_elem_at(gv, q_type_ivec_get(ord, j));
        ray_t* gi = (pos && !RAY_IS_ERR(pos) && idx) ? gather(idx, pos) : pos;
        if (pos && gi != pos) ray_release(pos);
        if (!gi || RAY_IS_ERR(gi)) { ray_release(out); return gi ? gi : q_err(QE_TYPE); }
        out = ray_list_append(out, gi);
        ray_release(gi);
    }
    return out;
}

/* Zero groups evaluate no phrase, so nothing carries the result column's type.
 * The phrase's answer for a group of NO rows is that same evaluation at width
 * zero — the one thing that can say what the column would have held. */
static ray_t* by_empty_probe(ray_t* tree, ray_t* t) {
    ray_t* gi = q_type_empty(RAY_I64);
    ray_t* v = phrase_eval(tree, t, gi);
    ray_release(gi);
    return v ? v : q_err(QE_TYPE);
}

static int by_col_name(int64_t id, ray_t* t) { return id == ray_sym_intern_runtime("i", 1) || ray_table_get_col(t, id); }

/* `i`, a column, or a name the phrase reads as one data atom — a local or global, shadowed by a column of that name
 * (phrase_eval's order), so every row reads the same value.  Not a dotted name (it walks a link from its head) */
static int by_name_rowwise(int64_t id, ray_t* t) {
    const int64_t* segs;
    if (ray_sym_segs(id, &segs)) return 0;
    if (by_col_name(id, t)) return 1;
    if (g_unmapped && q_eval_symvec_has(g_unmapped, id)) return 0;
    int64_t scope = q_env_scope(Q_ENV_SCOPE_SESSION);
    ray_t* v = q_env_resolve(id);
    q_env_scope(scope);
    int atom = v && !RAY_IS_ERR(v) && v->type < 0 && !q_view_is(v);
    if (v) ray_release(v);
    return atom;
}

/* x an atomic verb applied to its arguments — but not an atomic MONAD of a char column: a group of chars is one
 * string, and `getenv` reads a string whole */
static int by_atomic_node(ray_t* x, ray_t* t) {
    int64_t n = x && x->type == RAY_LIST ? q_count(x) : 0;
    ray_t** e = n ? (ray_t**)ray_data(x) : NULL;
    if (n < 2 || !q_eval_apply_lifts_atomic(e[0], n - 1)) return 0;
    ray_t* col = n == 2 && e[1] && e[1]->type == -RAY_SYM ? ray_table_get_col(t, e[1]->i64) : NULL;
    return !(col && col->type == RAY_CHARV);
}

/* A phrase that reads each row alone — a name above, an atom, an atomic verb of those — answers over all the rows
 * at once what it answers one group at a time. */
static int by_rowwise(ray_t* x, ray_t* t) {
    if (!x) return 0;
    if (x->type == -RAY_SYM) return by_name_rowwise(x->i64, t);
    if (x->type < 0 || (x->type == RAY_SYM && q_count(x) == 1)) return 1;
    if (!by_atomic_node(x, t)) return 0;
    for (int64_t k = 1; k < q_count(x); k++)
        if (!by_rowwise(((ray_t**)ray_data(x))[k], t)) return 0;
    return 1;
}

/* `f x` or `f[x;y]` over row-wise arguments, f an aggregate or `count`; or (where the caller takes one) a lambda of
 * one COLUMN — its argument is read before its first call, so nothing a call changes may be what the argument reads */
static int by_is_agg(ray_t* x, ray_t* t, int lambda) {
    int64_t n = x && x->type == RAY_LIST ? q_count(x) : 0;
    ray_t** e = n ? (ray_t**)ray_data(x) : NULL;
    if (!agg_head(x) &&
        !(n == 2 && lambda && e[0] && q_eval_apply_carrier_kind(e[0]) == Q_EVAL_CAR_LAMBDA && e[1] && e[1]->type == -RAY_SYM &&
          by_col_name(e[1]->i64, t)))
        return 0;
    for (int64_t k = 1; k < n; k++)
        if (!by_rowwise(e[k], t)) return 0;
    return 1;
}

/* atomic verbs over aggregates and atoms: `(sum x)%count i` */
static int by_is_agg_expr(ray_t* x, ray_t* t) {
    if (by_is_agg(x, t, 0)) return 1;
    int64_t n = x && x->type == RAY_LIST ? q_count(x) : 0;
    ray_t** e = n ? (ray_t**)ray_data(x) : NULL;
    if (n < 2 || !q_eval_apply_lifts_atomic(e[0], n - 1)) return 0;
    int aggs = 0;
    for (int64_t k = 1; k < n; k++) {
        if (e[k] && by_is_agg_expr(e[k], t)) aggs++;
        else if (!e[k] || e[k]->type >= 0 || e[k]->type == -RAY_SYM) return 0;
    }
    return aggs > 0;
}

/* atomic verbs over row-wise parts and aggregates: `price-avg price` — each row's answer reads only that row and
 * its group's aggregates */
static int by_is_row_expr(ray_t* x, ray_t* t) {
    if (by_rowwise(x, t) || by_is_agg(x, t, 0)) return 1;
    if (!by_atomic_node(x, t)) return 0;
    for (int64_t k = 1; k < q_count(x); k++)
        if (!by_is_row_expr(((ray_t**)ray_data(x))[k], t)) return 0;
    return 1;
}

/* every group's rows end to end (`raze`), so each group is one run of them; NULL where that is not row numbers */
static ray_t* by_rows(ray_t* gidxs) {
    ray_t* rows = q_raze_wrap(gidxs);
    if (rows && !RAY_IS_ERR(rows) && rows->type == RAY_I64) return rows;
    if (rows) ray_release(rows);
    return NULL;
}

/* f of one run [lo, hi) of its arguments; no f, the run itself */
static ray_t* by_run(ray_t* f, ray_t** arg, int64_t n, int64_t lo, int64_t hi) {
    ray_t* run = rows_runs(NULL, lo, hi, 0, 0);
    if (RAY_IS_ERR(run)) return run;
    ray_t* a[2] = { NULL, NULL };
    ray_t* v = NULL;
    for (int64_t k = 0; k < n && !v; k++) {
        a[k] = gather(arg[k], run);
        if (!a[k] || RAY_IS_ERR(a[k])) { v = a[k] ? a[k] : q_err(QE_TYPE); a[k] = NULL; }
    }
    if (!v && f) v = q_eval_apply_concrete(q_eval_apply_value(f, a, n));
    else if (!v) v = a[0], a[0] = NULL;
    for (int64_t k = 0; k < n; k++)
        if (a[k]) ray_release(a[k]);
    ray_release(run);
    return v ? v : q_err(QE_TYPE);
}

/* f over n row-wise argument phrases for every group: each argument evaluated ONCE over `rows`, then f of each
 * group's run of it — the list the per-group phrase hands f, without the phrase — by f's run kernel where it has
 * one.  No f: the one argument's runs themselves.  NULL declines: an argument that is not one list over the rows. */
static ray_t* by_runs(ray_t* f, ray_t** phrase, int64_t n, ray_t* t, ray_t* gidxs, ray_t* rows) {
    int64_t ng = q_count(gidxs);
    ray_t* lens = rows_new(ng);
    if (RAY_IS_ERR(lens)) return lens;
    int64_t* len = (int64_t*)ray_data(lens);
    for (int64_t j = 0; j < ng; j++) len[j] = q_count(((ray_t**)ray_data(gidxs))[j]);
    if (f && phrase[0]->type == -RAY_SYM && by_col_name(phrase[0]->i64, t) &&
        f == q_registry_lookup_name("count", 5, Q_MONADIC))
        return lens;
    ray_t* arg[2] = { NULL, NULL };
    ray_t* names = ray_vec_new(RAY_SYM, 4);
    for (int64_t k = 0; k < n; k++) phrase_names(phrase[k], &names);
    int ok = !RAY_IS_ERR(names);
    for (int64_t k = 0; k < n && ok; k++) {
        arg[k] = phrase_eval_cols(phrase[k], t, rows, names, false);
        ok = arg[k] && !RAY_IS_ERR(arg[k]) && (ray_is_vec(arg[k]) || arg[k]->type == RAY_LIST) &&
             q_count(arg[k]) == q_count(rows);
    }
    ray_release(names);
    ray_t* out = ok && f && n == 1 ? q_agg_runs(f, arg[0], lens) : NULL;
    if (ok && !out) {
        out = ray_list_new(ng);
        q_dbg_hold_t hold = q_dbg_hold();
        int64_t scope = q_env_scope(Q_ENV_SCOPE_SESSION);
        for (int64_t j = 0, lo = 0; j < ng && !RAY_IS_ERR(out); lo += len[j], j++) {
            ray_t* v = by_run(f, arg, n, lo, lo + len[j]);
            if (RAY_IS_ERR(v)) { ray_release(out); out = v; break; }
            out = ray_list_append(out, v);
            ray_release(v);
        }
        q_env_scope(scope);
        q_dbg_release(hold);
    }
    ray_release(lens);
    for (int64_t k = 0; k < n; k++)
        if (arg[k]) ray_release(arg[k]);
    if (!out || RAY_IS_ERR(out)) return out;
    ray_t* c = q_list_collapse(out);
    ray_release(out);
    return c;
}

/* x with each aggregate node replaced by its per-group vector — a constant the atomic verbs above it take whole —
 * or, given `gpos` (a group number per row), by that vector at gpos: each row's own group's value.  NULL declines:
 * an aggregate that did not answer one plain vector, or answered symbols (in a tree, names) or chars (to a string
 * verb, one string). */
static ray_t* by_agg_subst(ray_t* x, ray_t* t, ray_t* gidxs, ray_t* rows, ray_t* gpos) {
    ray_t** e = x->type == RAY_LIST ? (ray_t**)ray_data(x) : NULL;
    int64_t n = e ? q_count(x) : 0;
    if (by_is_agg(x, t, 0)) {
        ray_t* v = by_runs(e[0], e + 1, n - 1, t, gidxs, rows);
        if (v && !RAY_IS_ERR(v) && ray_is_vec(v) && v->type != RAY_SYM && v->type != RAY_CHARV &&
            q_count(v) == q_count(gidxs)) {
            if (!gpos) return v;
            ray_t* s = gather(v, gpos);
            ray_release(v);
            if (s && !RAY_IS_ERR(s)) return s;
            v = s;
        }
        if (v) ray_release(v);
        return NULL;
    }
    if (!e) { ray_retain(x); return x; }
    ray_t* out = ray_list_new(n);
    for (int64_t k = 0; k < n && out && !RAY_IS_ERR(out); k++) {
        ray_t* s = by_agg_subst(e[k], t, gidxs, rows, gpos);
        if (!s) { ray_release(out); return NULL; }
        out = ray_list_append(out, s);
        ray_release(s);
    }
    if (out && !RAY_IS_ERR(out)) return out;
    if (out) ray_release(out);
    return NULL;
}

/* THE grouped pass.  A by-phrase that is row-wise, one aggregate (or lambda) of row-wise arguments, or atomic verbs
 * over such aggregates evaluates its row-wise parts once for all groups.  NULL declines to the per-group phrase,
 * which also owns every error a pure step raises here; a lambda runs once per group either way, so its error is the
 * answer.  `*rows` caches by_rows across one query's phrases. */
static ray_t* by_col_grouped(ray_t* tree, ray_t* t, ray_t* gidxs, ray_t** rows) {
    int64_t ng = q_count(gidxs);
    if (!ng || q_type_is_dict(t) || t == g_part_tbl) return NULL;
    int one = by_is_agg(tree, t, 1);
    int row = !one && tree && (tree->type == -RAY_SYM || tree->type == RAY_LIST) && by_rowwise(tree, t);
    if (!one && !row && !by_is_agg_expr(tree, t)) return NULL;
    if (!*rows) *rows = by_rows(gidxs);
    if (!*rows) return NULL;
    ray_t** e = one ? (ray_t**)ray_data(tree) : NULL;
    ray_t* r;
    if (one || row) {
        r = one ? by_runs(e[0], e + 1, q_count(tree) - 1, t, gidxs, *rows) : by_runs(NULL, &tree, 1, t, gidxs, *rows);
        if (!r || !RAY_IS_ERR(r) || (one && q_eval_apply_carrier_kind(e[0]) == Q_EVAL_CAR_LAMBDA)) return r;
    } else {
        ray_t* sub = by_agg_subst(tree, t, gidxs, *rows, NULL);
        r = sub ? q_eval_apply_concrete(q_eval(sub)) : NULL;
        if (sub) ray_release(sub);
        if (r && !RAY_IS_ERR(r) && ray_is_vec(r) && q_count(r) == ng) return r;
    }
    if (r) ray_release(r);
    return NULL;
}

/* one a-phrase per group over its original rows; collapse (aggregates ->
 * vector, uniforms -> nested column) */
static ray_t* by_col(ray_t* tree, ray_t* t, ray_t* gidxs, ray_t** rows) {
    ray_t* grouped = by_col_grouped(tree, t, gidxs, rows);
    if (grouped) return grouped;
    int64_t ng = q_count(gidxs);
    ray_t** gi = (ray_t**)ray_data(gidxs);
    ray_t* out = ray_list_new(ng > 0 ? ng : 1);
    for (int64_t j = 0; j < ng && !RAY_IS_ERR(out); j++) {
        ray_t* v = phrase_eval(tree, t, gi[j]);
        if (!v || RAY_IS_ERR(v)) { ray_release(out); return v ? v : q_err(QE_TYPE); }
        out = ray_list_append(out, v);
        ray_release(v);
    }
    if (RAY_IS_ERR(out)) return out;
    ray_t* c = q_list_collapse(out);
    ray_release(out);
    if (ng) return c;
    /* enlisted, the probe IS the proto the empty column inherits from — an
     * aggregate's atom gives a typed vector, a uniform's vector a nested one */
    ray_t* v = by_empty_probe(tree, t);
    if (RAY_IS_ERR(v)) { ray_release(c); return v; }
    ray_t* proto = q_enlist_wrap(&v, 1);
    ray_release(v);
    if (RAY_IS_ERR(proto)) { ray_release(c); return proto; }
    c = q_typed_empty_like(c, proto);
    ray_release(proto);
    return c;
}

/* every a-phrase through by_col -> owned LIST of value columns */
static ray_t* by_cols(ray_t* rng, ray_t* t, ray_t* gidxs) {
    int64_t nc = q_count(rng);
    ray_t* vals = ray_list_new(nc > 0 ? nc : 1);
    ray_t* rows = NULL;
    for (int64_t j = 0; j < nc && !RAY_IS_ERR(vals); j++) {
        ray_t* tree = q_index_elem_at(rng, j);
        ray_t* v = (tree && !RAY_IS_ERR(tree)) ? by_col(tree, t, gidxs, &rows) : tree;
        if (tree && v != tree) ray_release(tree);
        if (!v || RAY_IS_ERR(v)) { ray_release(vals); vals = v ? v : q_err(QE_TYPE); break; }
        vals = ray_list_append(vals, v);
        ray_release(v);
    }
    if (rows) ray_release(rows);
    return vals;
}

/* per group LAST original row (select.md: a By with no Select phrase) */
static ray_t* by_last_idx(ray_t* gidxs) {
    int64_t ng = q_count(gidxs);
    ray_t** gi = (ray_t**)ray_data(gidxs);
    ray_t* out = ray_vec_new(RAY_I64, ng > 0 ? ng : 1);
    if (RAY_IS_ERR(out)) return out;
    out->len = 0;
    for (int64_t j = 0; j < ng; j++) {
        int64_t n = q_count(gi[j]);
        ray_t* e = n > 0 ? q_index_elem_at(gi[j], n - 1) : NULL;
        int64_t v = (e && !RAY_IS_ERR(e)) ? q_type_iatom_val(e) : 0;
        if (e && !RAY_IS_ERR(e)) ray_release(e);
        else if (e) { ray_release(out); return e; }
        out = ray_vec_append(out, &v);
        if (!out || RAY_IS_ERR(out)) return out ? out : q_err(QE_OOM);
    }
    return out;
}

/* a where-refined idx is a strict subsequence of til n; a user idx that repeats a row would have to be kept twice,
 * so the lane declines it rather than learn that */
static int idx_is_strict(ray_t* idx, int64_t n) {
    int64_t ni = q_count(idx);
    const int64_t* p = (const int64_t*)ray_data(idx);
    if (ni == 0 || p[0] < 0 || p[ni - 1] >= n) return 0;
    for (int64_t j = 1; j < ni; j++)
        if (p[j] <= p[j - 1]) return 0;
    return 1;
}

static uint8_t* rows_bitmap(ray_t* rows, int64_t n) {
    uint8_t* bm = calloc((size_t)(n / 8 + 1), 1);
    const int64_t* p = (const int64_t*)ray_data(rows);
    for (int64_t j = 0; bm && j < q_count(rows); j++) bm[p[j] >> 3] |= (uint8_t)(1u << (p[j] & 7));
    return bm;
}

/* A single-column By is `group` on the column filtered by idx, never a re-hash of a gathered copy: each key's rows
 * come off the index (#733's fronts) and are kept where idx's bit is set — one pass over the column's rows, where a
 * merge per key was k passes over idx.  Owned keys!ORIGINAL rows, shaped as `group` answers a one-column table, or
 * NULL for the scan path: not this shape, the fronts declined, or no memory for the bitmap (the scan says so). */
static ray_t* by_group_idx(ray_t* names, ray_t* trees, ray_t* t, ray_t* idx) {
    int64_t n = src_count(t);
    if (names->type != RAY_SYM || q_count(names) != 1 || q_count(trees) != 1 || q_type_is_dict(t)) return NULL;
    ray_t* tree = q_index_elem_at(trees, 0);
    int name = tree && !RAY_IS_ERR(tree) && tree->type == -RAY_SYM && tree->i64 != ray_sym_intern_runtime("i", 1);
    ray_t* col = name ? ray_table_get_col(t, tree->i64) : NULL;       /* virtual `i` shadows a column, as the phrase */
    if (tree) ray_release(tree);
    int ident = col && ray_is_vec(col) && idx_is_identity(idx, n);
    if (!col || !ray_is_vec(col) || (!ident && !idx_is_strict(idx, n))) return NULL;
    uint8_t* bm = ident ? NULL : rows_bitmap(idx, n);
    ray_t* first = (ident || bm) ? ray_index_keys_rows(col) : NULL;
    if (!first) { free(bm); return NULL; }
    int64_t k = q_count(first), m = 0;
    const int64_t* fr = (const int64_t*)ray_data(first);
    ray_t* keep = rows_new(k);
    ray_t* vals = RAY_IS_ERR(keep) ? NULL : ray_list_new(k > 0 ? k : 1);
    for (int64_t j = 0; j < k && vals && !RAY_IS_ERR(vals); j++) {
        ray_t* iv = ray_index_group_rows(col, fr[j]);
        if (!iv) { ray_release(vals); vals = NULL; break; }
        if (bm) {
            int64_t* d = (int64_t*)ray_data(iv), c = 0, len = q_count(iv);
            for (int64_t i = 0; i < len; i++)
                if (bm[d[i] >> 3] & (1u << (d[i] & 7))) d[c++] = d[i];
            iv->len = c;
        }
        if (q_count(iv) == 0) { ray_release(iv); continue; }
        ((int64_t*)ray_data(keep))[m++] = ((const int64_t*)ray_data(iv))[0];   /* -0.0 and 0.0 share a key */
        vals = ray_list_append(vals, iv);
        ray_release(iv);
    }
    free(bm);
    ray_release(first);
    if (!vals || RAY_IS_ERR(vals)) {                    /* NULL: a front declined mid-way, the scan answers */
        if (RAY_IS_ERR(keep)) return keep;
        ray_release(keep);
        return vals;
    }
    keep->len = m;
    ray_t* kc = gather(col, keep);
    ray_release(keep);
    if (!kc || RAY_IS_ERR(kc)) { ray_release(vals); return kc ? kc : q_err(QE_TYPE); }
    ray_t* cols = ray_list_append(ray_list_new(1), kc);
    ray_release(kc);
    ray_t* kt = RAY_IS_ERR(cols) ? cols : named_table(names, cols);
    if (!RAY_IS_ERR(cols)) ray_release(cols);
    if (!kt || RAY_IS_ERR(kt)) { ray_release(vals); return kt ? kt : q_err(QE_TYPE); }
    return ray_dict_new(kt, vals);
}

/* grouped state shared by every by-consumer (laws 2+14): the by-table's
 * distinct rows as the owned key TABLE, and the original rows per group as
 * *gidxs_out.  Both come back ASCENDING BY KEY — law 15 is a By law, so it
 * belongs here, once, and not in each consumer; `group` itself keeps its
 * definitional first-occurrence order (ref/group.md). */
static ray_t* by_group(ray_t* names, ray_t* trees, ray_t* t, ray_t* idx,
                       ray_t** gidxs_out) {
    *gidxs_out = NULL;
    ray_t* g = by_group_idx(names, trees, t, idx);
    if (q_splay_fault_pending()) {                      /* the key's p# index, denied by its cells: no phrase need apply to say so */
        if (g) ray_release(g);
        return q_err(QE_CORRUPT);
    }
    int rows_are_original = g != NULL;
    if (!rows_are_original) {
        ray_t* bt = cols_table(names, trees, t, idx, 1);
        if (!bt || RAY_IS_ERR(bt)) return bt ? bt : q_err(QE_TYPE);
        g = q_group_wrap(bt);
        ray_release(bt);
    }
    if (!g || RAY_IS_ERR(g)) return g ? g : q_err(QE_TYPE);
    ray_t* ord = q_iasc_wrap(ray_dict_keys(g));
    if (!ord || RAY_IS_ERR(ord)) { ray_release(g); return ord ? ord : q_err(QE_TYPE); }
    int ident = rows_are_original || idx_is_identity(idx, src_count(t));
    ray_t* gidxs = by_orig_idx(ident ? NULL : idx, ray_dict_vals(g), ord);
    ray_t* kt = RAY_IS_ERR(gidxs) ? gidxs : gather(ray_dict_keys(g), ord);
    ray_release(ord);
    ray_release(g);
    if (RAY_IS_ERR(gidxs)) return gidxs;
    if (!kt || RAY_IS_ERR(kt)) { ray_release(gidxs); return kt ? kt : q_err(QE_TYPE); }
    *gidxs_out = gidxs;
    return kt;
}

/* Select-by (b a dict — the keyword By lowering): result keyed by the group
 * key (already ascending — law 15 lives in by_group), built by the `!`
 * table!table law; a=() takes the last row per group minus the by-named
 * columns (select.md); a sym gives the dict shape (funsql.md "Group by a
 * dictionary"). */
static ray_t* by_select(ray_t* names, ray_t* trees, ray_t* a, ray_t* t,
                        ray_t* idx) {
    ray_t* gidxs = NULL;
    ray_t* kt = by_group(names, trees, t, idx, &gidxs);
    if (RAY_IS_ERR(kt)) return kt;
    ray_t* r;
    if (is_empty_gen(a)) {                              /* last row per group */
        ray_t* li = by_last_idx(gidxs);
        ray_t* rows = RAY_IS_ERR(li) ? li : from_rows(t, li);
        if (!RAY_IS_ERR(li) && rows != li) ray_release(li);
        if (!rows || RAY_IS_ERR(rows)) r = rows ? rows : q_err(QE_TYPE);
        else {
            ray_t* tcols = q_cols_fn(rows);
            ray_t* keep = (tcols && !RAY_IS_ERR(tcols))
                              ? q_except_wrap(tcols, names) : tcols;
            if (tcols && !RAY_IS_ERR(tcols) && keep != tcols) ray_release(tcols);
            ray_t* vt = (keep && !RAY_IS_ERR(keep)) ? q_take_wrap(keep, rows)
                                                    : keep;
            if (keep && !RAY_IS_ERR(keep) && vt != keep) ray_release(keep);
            ray_release(rows);
            if (!vt || RAY_IS_ERR(vt)) r = vt ? vt : q_err(QE_TYPE);
            else r = q_bang(kt, vt), ray_release(vt);
        }
    } else if (q_type_is_dict(a)) {
        ray_t* vcols = by_cols(ray_dict_vals(a), t, gidxs);
        ray_t* vt = RAY_IS_ERR(vcols) ? vcols
                    : named_table(ray_dict_keys(a), vcols);
        if (!RAY_IS_ERR(vcols) && vt != vcols) ray_release(vcols);
        if (!vt || RAY_IS_ERR(vt)) r = vt ? vt : q_err(QE_TYPE);
        else r = q_bang(kt, vt), ray_release(vt);
    } else {                                            /* a sym/tree -> dict */
        ray_t* rows = NULL;
        ray_t* vl = by_col(a, t, gidxs, &rows);
        if (rows) ray_release(rows);
        if (!vl || RAY_IS_ERR(vl)) r = vl ? vl : q_err(QE_TYPE);
        else r = q_bang(kt, vl), ray_release(vl);
    }
    ray_release(kt);
    ray_release(gidxs);
    return r;
}

/* ref/select.md:206 — no sort order, so the key IS ascending, and it is marked as an unassigned `s#r`
 * marks it (kdb writes 62 01 under an unmarked 63).  A key the `s#` verifier cannot vouch for (a nested
 * column: `<=` is item-wise) stays unmarked rather than failing the select. */
static ray_t* by_mark_sorted(ray_t* r) {
    if (r && !RAY_IS_ERR(r) && q_type_is_keyed(r)) {
        ray_t* e = q_attr_sort_keyed_key(r);
        if (e) ray_release(e);
    }
    return r;
}

/* Exec-by, b a sym ATOM: plain dict keyed by the column's distinct values,
 * ascending like Select-by (law 15 — the hand-curated qsql/exec ledger decides
 * what the docs leave open); a=dict keys by a one-ANONYMOUS-column table
 * (funsql.md "Group by column"). */
static ray_t* by_exec_atom(ray_t* names, ray_t* trees, ray_t* a, ray_t* t,
                           ray_t* idx) {
    if (is_empty_gen(a)) return q_err(QE_NYI);          /* matrix "-" */
    ray_t* gidxs = NULL;
    ray_t* kt = by_group(names, trees, t, idx, &gidxs); /* 1-col distinct */
    if (RAY_IS_ERR(kt)) return kt;
    ray_t* r;
    if (q_type_is_dict(a)) {
        ray_t* vcols = by_cols(ray_dict_vals(a), t, gidxs);
        ray_t* vt = RAY_IS_ERR(vcols) ? vcols
                    : named_table(ray_dict_keys(a), vcols);
        if (!RAY_IS_ERR(vcols) && vt != vcols) ray_release(vcols);
        if (!vt || RAY_IS_ERR(vt)) r = vt ? vt : q_err(QE_TYPE);
        else {
            ray_t* akt = ray_table_new(1);
            akt = ray_table_add_col(akt, ray_sym_intern_runtime("", 0),
                                    ray_table_get_col_idx(kt, 0));
            if (RAY_IS_ERR(akt)) r = akt;
            else r = q_bang(akt, vt), ray_release(akt);
            ray_release(vt);
        }
    } else {
        ray_t* rows = NULL;
        ray_t* vl = by_col(a, t, gidxs, &rows);
        if (rows) ray_release(rows);
        if (!vl || RAY_IS_ERR(vl)) r = vl ? vl : q_err(QE_TYPE);
        else {
            r = q_bang(ray_table_get_col_idx(kt, 0), vl);
            ray_release(vl);
        }
    }
    ray_release(gidxs);
    ray_release(kt);
    return r;
}

/* Exec-by, b a sym VECTOR (funsql.md "Group by columns", doc-literal): the
 * key is the empty symbol and the values run over the WHOLE filtered set. */
static ray_t* by_exec_vec(ray_t* a, ray_t* t, ray_t* idx) {
    ray_t* es = ray_sym(ray_sym_intern_runtime("", 0));
    ray_t* ek = (es && !RAY_IS_ERR(es)) ? q_enlist_wrap(&es, 1) : es;
    if (es && !RAY_IS_ERR(es) && ek != es) ray_release(es);
    if (!ek || RAY_IS_ERR(ek)) return ek ? ek : q_err(QE_TYPE);
    ray_t* r;
    if (q_type_is_dict(a)) {
        ray_t* vals = sel_cols(ray_dict_vals(a), t, idx, 0);
        if (RAY_IS_ERR(vals)) r = vals;
        else {
            int64_t nc = q_count(vals);          /* enlist each -> 1-row table */
            ray_t* cols1 = ray_list_new(nc > 0 ? nc : 1);
            for (int64_t j = 0; j < nc && !RAY_IS_ERR(cols1); j++) {
                ray_t* v = q_index_elem_at(vals, j);
                ray_t* e = (v && !RAY_IS_ERR(v)) ? q_enlist_wrap(&v, 1) : v;
                if (v && !RAY_IS_ERR(v) && e != v) ray_release(v);
                if (!e || RAY_IS_ERR(e)) { ray_release(cols1); cols1 = e ? e : q_err(QE_TYPE); break; }
                cols1 = ray_list_append(cols1, e);
                ray_release(e);
            }
            ray_release(vals);
            ray_t* vt = RAY_IS_ERR(cols1) ? cols1
                        : named_table(ray_dict_keys(a), cols1);
            if (!RAY_IS_ERR(cols1) && vt != cols1) ray_release(cols1);
            if (!vt || RAY_IS_ERR(vt)) r = vt ? vt : q_err(QE_TYPE);
            else r = q_bang(ek, vt), ray_release(vt);
        }
    } else if (!is_empty_gen(a)) {
        ray_t* v = phrase_eval(a, t, idx);
        ray_t* vl = (v && !RAY_IS_ERR(v)) ? q_enlist_wrap(&v, 1) : v;
        if (v && !RAY_IS_ERR(v) && vl != v) ray_release(v);
        if (!vl || RAY_IS_ERR(vl)) r = vl ? vl : q_err(QE_TYPE);
        else r = q_bang(ek, vl), ray_release(vl);
    } else {
        r = q_err(QE_NYI);
    }
    ray_release(ek);
    return r;
}


/* Rank 6 (ref/select.md:112): permute the post-Where rows by `g cn` — g is
 * APPLIED through the one apply path (iasc/idesc/`<:`/`>:`/any unary grader),
 * never recognized from a catalogue. */
static ray_t* sort_idx(ray_t* spec, ray_t* t, ray_t* idx) {
    ray_t** e = (spec && spec->type == RAY_LIST && q_count(spec) == 2)
                    ? (ray_t**)ray_data(spec) : NULL;
    if (!e || !e[0] || !e[1]) {                 /* no (g;cn) pair: q 5 'length (q-lint refusals.cases:2609) */
        ray_release(idx);
        return q_err(QE_LENGTH);
    }
    ray_t* col = phrase_eval(e[1], t, idx);
    if (!col || RAY_IS_ERR(col)) { ray_release(idx); return col ? col : q_err(QE_TYPE); }
    ray_t* perm = q_eval_apply_value(e[0], &col, 1);
    ray_release(col);
    if (!perm || RAY_IS_ERR(perm)) { ray_release(idx); return perm ? perm : q_err(QE_TYPE); }
    ray_t* r = gather(idx, perm);
    ray_release(perm);
    ray_release(idx);
    return r;
}

static int64_t dict_key_at(ray_t* d, int64_t sym) {
    ray_t* k = q_type_is_dict(d) ? ray_dict_keys(d) : NULL;
    if (!k || k->type != RAY_SYM) return -1;
    const int64_t* s = (const int64_t*)ray_data(k);
    for (int64_t i = 0, n = q_count(k); i < n; i++)
        if (s[i] == sym) return i;
    return -1;
}

/* Rank 6 sorts the RESULT (basics/funsql.md:227): cn names a column the phrase or the by computes.  A by-less
 * passthrough (`cn:cn`) or a source-only cn keeps the source-row sort: the same rows, without the full select. */
static int orders_result(ray_t* spec, ray_t* b, ray_t* a) {
    ray_t** e = (spec && spec->type == RAY_LIST && q_count(spec) == 2) ? (ray_t**)ray_data(spec) : NULL;
    if (!e || !e[1] || e[1]->type != -RAY_SYM) return 0;
    int64_t cn = e[1]->i64;
    if (q_type_is_dict(b))
        return is_empty_gen(a) || (q_type_is_dict(a) && (dict_key_at(b, cn) >= 0 || dict_key_at(a, cn) >= 0));
    int64_t at = dict_key_at(a, cn);
    if (at < 0 || !(is_bool_atom(b, 0) || is_bool_atom(b, 1))) return 0;
    ray_t* tree = q_index_elem_at(ray_dict_vals(a), at);
    int passthrough = tree && !RAY_IS_ERR(tree) && tree->type == -RAY_SYM && tree->i64 == cn;
    if (tree) ray_release(tree);
    return !passthrough;
}

/* the result's rows permuted by `g cn`, then the rank-5 take: a keyed result sorts and re-keys as one table */
static ray_t* sort_result(ray_t* spec, ray_t* nspec, ray_t* r) {
    ray_t** e = (ray_t**)ray_data(spec);
    int64_t nk = q_type_is_keyed(r) ? ray_table_ncols(ray_dict_keys(r)) : 0;
    ray_t* flat = nk ? q_bang_enkey(0, r) : r;
    if (!nk) ray_retain(flat);
    ray_release(r);
    if (!flat || RAY_IS_ERR(flat)) return flat ? flat : q_err(QE_TYPE);
    ray_t* col = flat->type == RAY_TABLE ? ray_table_get_col(flat, e[1]->i64) : NULL;
    if (col) ray_retain(col);
    else {                                                /* not a result column: the name's own error */
        ray_t* all = til_count(flat);
        col = phrase_eval(e[1], flat, all);
        ray_release(all);
    }
    ray_t* perm = col && !RAY_IS_ERR(col) ? q_eval_apply_value(e[0], &col, 1) : col;
    if (col && !RAY_IS_ERR(col)) ray_release(col);
    if (nspec && perm && !RAY_IS_ERR(perm)) perm = limit_apply(nspec, perm);
    if (!perm || RAY_IS_ERR(perm)) { ray_release(flat); return perm ? perm : q_err(QE_TYPE); }
    ray_t* rows = gather(flat, perm);
    ray_release(perm);
    ray_release(flat);
    if (!nk || !rows || RAY_IS_ERR(rows)) return rows ? rows : q_err(QE_TYPE);
    ray_t* rk = q_bang_enkey(nk, rows);
    ray_release(rows);
    return rk;
}

static ray_t* ques_select_over(ray_t** args, int64_t n, ray_t* t, int64_t nk);

/* the select over its source resolved for the columns `names` (NULL = every one); the constraints a partitioned
 * source's partitions answered are not run again */
static ray_t* ques_select_from(ray_t** args, int64_t n, ray_t* names) {
    int64_t nk = 0, lead = 0;                    /* keyed source: re-key the result */
    ray_t* t = ques_from_n(args[0], &nk, 0, names, args, n, &lead);
    if (!lead) return ques_select_over(args, n, t, nk);
    ray_t* rest[6];
    memcpy(rest, args, (size_t)n * sizeof *rest);
    ray_t* na = ray_i64(lead);
    rest[1] = q_drop_wrap(na, args[1]);
    ray_release(na);
    if (!rest[1] || RAY_IS_ERR(rest[1])) {
        if (t && !RAY_IS_ERR(t)) ray_release(t);
        return rest[1] ? rest[1] : q_err(QE_TYPE);
    }
    ray_t* r = ques_select_over(rest, n, t, nk);
    ray_release(rest[1]);
    return r;
}

/* A select a door answers somewhere else: a parquet file, or a provider's table (bound, by coordinate, or by the name
 * of a global bound to one). */
static int ques_door(ray_t* t) {
    if (q_io_parquet_named(t) || q_provider_carrier_is(t) || q_provider_coord_sym_form(t)) return 1;
    if (!t || t->type != -RAY_SYM) return 0;
    ray_t* v = q_env_handle_resolve(t->i64);
    int is = v && !RAY_IS_ERR(v) && q_provider_carrier_is(v);
    if (v && RAY_IS_ERR(v)) ray_error_free(v);
    else if (v) ray_release(v);
    return is;
}

/* What each name the select mentions resolves to HERE, a dict: a door is a library function, out of sight of the
 * caller's locals, and a name it resolved itself would be a global's. */
static ray_t* ques_env(ray_t** args, int64_t n) {
    ray_t *names = ray_vec_new(RAY_SYM, 8), *keys = ray_vec_new(RAY_SYM, 8), *vals = ray_list_new(8);
    for (int64_t i = 1; i < n; i++)
        if (i != 4) phrase_names(args[i], &names);
    int ok = names && keys && vals && !RAY_IS_ERR(names) && !RAY_IS_ERR(keys) && !RAY_IS_ERR(vals);
    for (int64_t i = 0; ok && i < q_count(names); i++) {
        int64_t id = ray_vec_get_sym_id(names, i);
        ray_t* v = q_env_resolve(id);
        if (!v) continue;
        if (RAY_IS_ERR(v)) { q_err_drop(); ray_error_free(v); continue; }
        keys = ray_vec_append(keys, &id);
        vals = ray_list_append(vals, v);
        ray_release(v);
        ok = !RAY_IS_ERR(keys) && !RAY_IS_ERR(vals);
    }
    if (names && !RAY_IS_ERR(names)) ray_release(names);
    else if (names) ray_error_free(names);
    ray_t* env = ok ? ray_dict_new(keys, vals) : NULL;
    if (!ok) {
        if (keys) { if (RAY_IS_ERR(keys)) ray_error_free(keys); else ray_release(keys); }
        if (vals) { if (RAY_IS_ERR(vals)) ray_error_free(vals); else ray_release(vals); }
    }
    return env ? env : q_err(QE_WSFULL);
}

/* THE resolver seam: every door is handed the select with that dict as its last item, and reads it through one
 * resolver (.pq.i.resolve).  NULL: no door's, or the door declined. */
static ray_t* ques_pushed(ray_t** args, int64_t n) {
    if (n < 4 || n > 6 || !ques_door(args[0])) return NULL;
    ray_t* with[7];
    memcpy(with, args, (size_t)n * sizeof *with);
    with[n] = ques_env(args, n);
    if (RAY_IS_ERR(with[n])) return with[n];
    ray_t* r = q_provider_qsql_push(with, n + 1);
    if (!r && q_io_parquet_named(args[0])) r = q_io_parquet_select(with, n + 1);
    ray_release(with[n]);
    return r;
}

static ray_t* ques_select(ray_t** args, int64_t n) {
    ray_t* pushed = ques_pushed(args, n);
    if (pushed) return pushed;
    ray_t* outer = g_unmapped;                   /* an enclosing select's: restored when this one is done */
    ray_t *outer_tbl = g_part_tbl, *outer_rows = g_part_rows;
    int outer_every = g_part_every;
    g_unmapped = NULL;
    g_part_tbl = g_part_rows = NULL;
    g_part_every = 0;
    int64_t hits = q_env_frame_watch_hits();
    ray_t* names = ques_names(args, n);
    ray_t* r = ques_select_from(args, n, names);
    if (names) ray_release(names);
    if (g_unmapped && hits != q_env_frame_watch_hits()) {
        if (r && RAY_IS_ERR(r)) ray_error_free(r);
        else if (r) ray_release(r);
        ray_release(g_unmapped);
        g_unmapped = NULL;
        part_rows_set(NULL, NULL);
        g_part_every = 1;
        r = ques_select_from(args, n, NULL);
    }
    if (g_unmapped) ray_release(g_unmapped);
    g_unmapped = outer;
    part_rows_set(outer_tbl, outer_rows);
    g_part_every = outer_every;
    return r;
}

/* the select over its resolved source; consumes t */
static ray_t* ques_select_over(ray_t** args, int64_t n, ray_t* t, int64_t nk) {
    if (!t || RAY_IS_ERR(t)) return t ? t : q_err(QE_TYPE);
    if (q_type_is_dict(t) && !(is_bool_atom(args[2], 0) || is_empty_gen(args[2]))) {   /* by / distinct: no witness */
        ray_release(t);
        return q_err(QE_NYI);
    }
    ray_t* empty = q_type_is_dict(args[3]) && q_count(args[3]) == 0 ? ray_list_new(0) : NULL;
    ray_t* a = empty ? empty : args[3];         /* any empty dict phrase is () (owner 2026-11-09, btick2 qtx.q:28) */
    ray_t* idx = where_fold(args[1], t);
    int on_result = n == 6 && !q_type_is_dict(t) && orders_result(args[5], args[2], a);   /* a dict answers a dict */
    if (n == 6 && !on_result && !RAY_IS_ERR(idx)) idx = sort_idx(args[5], t, idx);
    if (n >= 5 && !on_result && !RAY_IS_ERR(idx)) idx = limit_apply(args[4], idx);
    if (RAY_IS_ERR(idx)) { if (empty) ray_release(empty); ray_release(t); return idx; }
    ray_t* b = args[2];
    ray_t* r;
    /* only the by-less, phrase-less form returns the evaluated table expression (ref/select.md:47) */
    if (!(is_bool_atom(b, 0) && is_empty_gen(a))) nk = 0;
    if (is_bool_atom(b, 0)) {
        if (is_empty_gen(a))            r = from_rows(t, idx);         /* law 5/7 */
        else if (q_type_is_dict(a))     r = sel_table(a, t, idx);
        else                            r = q_err(QE_NYI);          /* matrix "-" */
    } else if (is_empty_gen(b)) {
        r = exec_shape(a, t, idx);
    } else if (is_bool_atom(b, 1)) {    /* b=1b: distinct of the rank-4 result */
        ray_t* sub;
        if (is_empty_gen(a))            sub = from_rows(t, idx);
        else if (q_type_is_dict(a))     sub = sel_table(a, t, idx);
        else                            sub = q_err(QE_NYI);
        if (!sub || RAY_IS_ERR(sub)) r = sub ? sub : q_err(QE_TYPE);
        else { r = q_distinct_wrap(sub); ray_release(sub); }
    } else if (q_type_is_dict(b) || b->type == -RAY_SYM) {
        ray_t* trees = NULL;
        ray_t* names = by_specs(b, &trees);
        if (!names || RAY_IS_ERR(names)) r = names ? names : q_err(QE_TYPE);
        else {
            r = (b->type == -RAY_SYM) ? by_exec_atom(names, trees, a, t, idx)
                                      : by_select(names, trees, a, t, idx);
            if (b->type != -RAY_SYM && n != 6) r = by_mark_sorted(r);
            ray_release(names);
            ray_release(trees);
        }
    } else if (b->type == RAY_SYM) {
        r = by_exec_vec(a, t, idx);
    } else {
        r = q_err(QE_TYPE);
    }
    if (empty) ray_release(empty);
    ray_release(idx);
    ray_release(t);
    if (on_result && r && !RAY_IS_ERR(r)) r = sort_result(args[5], args[4], r);
    if (nk > 0 && r && !RAY_IS_ERR(r)) {
        ray_t* rk = q_bang_enkey(nk, r);
        ray_release(r);
        r = rk;
    }
    return r;
}


/* Simple Exec `?[t;i;p]` (law 10): the phrase over t[i] */
static ray_t* ques_simple_exec(ray_t* t, ray_t* i, ray_t* p) {
    ray_t* rt = ques_from(t, NULL);
    if (!rt || RAY_IS_ERR(rt)) return rt ? rt : q_err(QE_TYPE);
    ray_t* r = phrase_eval(p, rt, i);
    ray_release(rt);
    return r;
}

/* Vector Conditional (ref/vector-conditional.md, law 12): item-wise merge,
 * atoms repeat, an atom x picks a whole side */
static ray_t* vec_cond(ray_t* b, ray_t* x, ray_t* y) {
    if (!x || !y) return q_err(QE_TYPE);
    if (b->type == -RAY_BOOL) {
        ray_t* pick = b->b8 ? x : y;
        ray_retain(pick);
        return pick;
    }
    int64_t n = q_count(b);
    if ((q_type_is_iter(x) && q_count(x) != n) ||
        (q_type_is_iter(y) && q_count(y) != n))
        return q_err(QE_LENGTH);
    int8_t xt = (int8_t)-q_type_elem_tag(x), yt = (int8_t)-q_type_elem_tag(y);
    if (xt != yt && q_type_is_num_tag(xt) && q_type_is_num_tag(yt)) {
        /* two numeric sides merge in their common type (uqf microstructure.q:617 `?[0=n;0n;n]` is a float vector) */
        int8_t to = q_type_common(xt, yt);
        ray_t* cx = to ? q_dollar_cast(to, x) : q_err(QE_TYPE);
        if (!cx || RAY_IS_ERR(cx)) return cx ? cx : q_err(QE_OOM);
        ray_t* cy = q_dollar_cast(to, y);
        if (!cy || RAY_IS_ERR(cy)) { ray_release(cx); return cy ? cy : q_err(QE_OOM); }
        ray_t* r = vec_cond(b, cx, cy);
        ray_release(cx);
        ray_release(cy);
        return r;
    }
    if (n == 0 && xt == yt && q_type_char(xt) && xt != RAY_STR) return q_type_empty(xt);
    const bool* bp = (const bool*)ray_data(b);
    ray_t* l = ray_list_new(n > 0 ? n : 1);
    for (int64_t j = 0; j < n && !RAY_IS_ERR(l); j++) {
        ray_t* pick = bp[j] ? x : y;
        ray_t* e;
        if (q_type_is_iter(pick)) e = q_index_elem_at(pick, j);
        else { ray_retain(pick); e = pick; }
        if (!e || RAY_IS_ERR(e)) { ray_release(l); return e ? e : q_err(QE_TYPE); }
        l = ray_list_append(l, e);
        ray_release(e);
    }
    if (RAY_IS_ERR(l)) return l;
    ray_t* c = q_list_collapse(l);
    ray_release(l);
    return c;
}


/* ===== `#` / `_` on the entries axis ======================================
 * One index derived from the DOMAIN drives both halves and `!` rebuilds it —
 * the same law for a dict (vector domain), a keyed table (table domain) and,
 * through `flip`, a table's columns.
 *
 * The two verbs read the index differently.  Take answers in PROBE order and
 * so may repeat or reorder entries (ref/take.md "returns matching rows");
 * Drop answers in DOMAIN order, each unselected entry once.  Both ignore a key
 * the search missed, which is why `` `b`x _ d `` drops d of `b` alone
 * (basics/dictsandtables.md). */

/* one search position, whether Find answered with an atom or a run; -1 for
 * anything that is not an int lane, which entries_index reads as "no entry" */
static int64_t search_pos_at(ray_t* pos, int64_t j) {
    if (ray_is_atom(pos)) return q_type_is_int_atom(pos) ? q_type_iatom_val(pos) : -1;
    return q_type_is_int_vec(pos) ? q_type_ivec_get(pos, j) : -1;
}

/* The found positions in probe order (take), or the unfound domain positions in
 * domain order (drop).  Find answers a miss with the count, so "found" is just
 * "in range".  Consumes nothing; owned i64 vector. */
static ray_t* entries_index(ray_t* pos, int64_t n, int drop) {
    int64_t m = ray_is_atom(pos) ? 1 : q_count(pos);
    ray_t* out = ray_vec_new(RAY_I64, (drop ? n : m) > 0 ? (drop ? n : m) : 1);
    if (RAY_IS_ERR(out)) return out;
    int64_t* o = (int64_t*)ray_data(out);
    int64_t c = 0;
    if (!drop) {
        for (int64_t j = 0; j < m; j++) {
            int64_t p = search_pos_at(pos, j);
            if (p >= 0 && p < n) o[c++] = p;
        }
    } else {
        char* hit = calloc((size_t)(n > 0 ? n : 1), 1);
        if (!hit) { ray_release(out); return q_err(QE_OOM); }
        for (int64_t j = 0; j < m; j++) {
            int64_t p = search_pos_at(pos, j);
            if (p >= 0 && p < n) hit[p] = 1;
        }
        for (int64_t p = 0; p < n; p++)
            if (!hit[p]) o[c++] = p;
        free(hit);
    }
    out->len = c;
    return out;
}

/* an empty selection keeps the source's element type (`` type key `a _ `a!1 ``
 * is 11h, not 0h) */
static ray_t* entries_gather(ray_t* x, ray_t* idx) {
    return q_typed_empty_like(q_index_at(x, &idx, 1), x);
}

static ray_t* entries_select(ray_t* dom, ray_t* rng, ray_t* x, int drop) {
    ray_t* pos = q_search_find(dom, x);
    if (!pos || RAY_IS_ERR(pos)) return pos ? pos : q_err(QE_TYPE);
    ray_t* idx = entries_index(pos, q_count(dom), drop);
    ray_release(pos);
    if (RAY_IS_ERR(idx)) return idx;
    ray_t* nk = entries_gather(dom, idx);
    ray_t* nv = (nk && !RAY_IS_ERR(nk)) ? entries_gather(rng, idx) : NULL;
    ray_release(idx);
    ray_t* r = (nv && !RAY_IS_ERR(nv)) ? q_bang(nk, nv) : (nv ? nv : nk);
    if (nk && r != nk) ray_release(nk);
    if (nv && r != nv) ray_release(nv);
    return r ? r : q_err(QE_TYPE);
}

/* a table IS `flip` of its column dict, so column take/drop is the entries law
 * with the flip on either side.  A column Take cannot miss: the take signals (owner ruling 2026-09-17; the
 * class is not known, 'type chosen) where Drop, as everywhere, ignores an absent name. */
static ray_t* cols_select(ray_t* x, ray_t* t, int drop) {
    ray_t* fd = q_table_to_dict(t);                          /* owned */
    if (!fd || RAY_IS_ERR(fd)) return fd ? fd : q_err(QE_TYPE);
    ray_t* nd = q_type_is_plain_dict(fd)
                    ? entries_select(ray_dict_keys(fd), ray_dict_vals(fd), x, drop)
                    : q_err(QE_TYPE);
    ray_release(fd);
    if (!nd || RAY_IS_ERR(nd)) return nd ? nd : q_err(QE_TYPE);
    if (!drop && q_count(ray_dict_keys(nd)) != q_count(x)) { ray_release(nd); return q_err(QE_TYPE); }
    ray_t* r = q_flip_wrap(nd);
    ray_release(nd);
    return r;
}

/* The selection alone, by the kind of y; the verb has already ruled that x names entries.  A dict's entries
 * are named by ANY key type (ref/take.md:8; kdb-common log.q:271 takes with a char vector). */
static ray_t* entries_verb(ray_t* x, ray_t* y, int drop) {
    if (q_type_is_plain_dict(y)) {
        if (drop || ray_is_atom(x)) return entries_select(ray_dict_keys(y), ray_dict_vals(y), x, drop);
        ray_t* v = q_index_at(y, &x, 1);         /* `x#d` IS `x!d x` (owner ruling 2026-09-17) */
        if (!v || RAY_IS_ERR(v)) return v ? v : q_err(QE_TYPE);
        ray_t* r = q_bang(x, v);
        ray_release(v);
        return r ? r : q_err(QE_TYPE);
    }
    if (q_type_is_keyed(y))                                  /* ([]k:…)#kt */
        return entries_select(ray_dict_slots(y)[0], ray_dict_slots(y)[1], x, drop);
    return cols_select(x, y, drop);
}

/* drop named entries: the doc's sub-dictionary extraction `(key d) except keys`
 * re-indexed as d[remaining] (ref/drop.md) */
static ray_t* dict_drop_keys(ray_t* keys, ray_t* d) {
    ray_t* rem = q_except_wrap(ray_dict_keys(d), keys);
    if (!rem || RAY_IS_ERR(rem)) return rem ? rem : q_err(QE_TYPE);
    ray_t* nv = q_index_at(d, &rem, 1);
    if (!nv || RAY_IS_ERR(nv)) { ray_release(rem); return nv ? nv : q_err(QE_TYPE); }
    nv = q_typed_empty_like(nv, ray_dict_vals(d));   /* dropping every key keeps the value type */
    return ray_dict_new(rem, nv);
}

ray_t* q_funsql_entries_take(ray_t* x, ray_t* y) { return entries_verb(x, y, 0); }
ray_t* q_funsql_entries_drop(ray_t* x, ray_t* y) { return entries_verb(x, y, 1); }
ray_t* q_funsql_dict_drop_keys(ray_t* keys, ray_t* d) { return dict_drop_keys(keys, d); }


/* ===== `!` rank 4: Update / Delete (wave 4) ============================== */

static ray_t* upd_fill(ray_t* v, int64_t n) {                 /* consumes v */
    ray_t* nn = q_count(v) == 1 ? ray_i64(n) : NULL;
    ray_t* c = nn ? q_take_wrap(nn, v) : q_table_bcast_col(v, n);
    if (nn) ray_release(nn);
    ray_release(v);
    return c;
}

/* a fresh column of v's null, length n (update.md: a created column has
 * nulls wherever the Where phrase did not reach) */
static ray_t* null_col_like(ray_t* v, int64_t n) {
    if (v && q_enum_is(v)) return q_enum_null_col(q_enum_domain(v), n);
    if (v && v->type >= RAY_LAMBDA) {                    /* a function has no typed null: () holds the row */
        ray_t* e = ray_list_new(1);
        return RAY_IS_ERR(e) ? e : upd_fill(e, n);
    }
    int8_t ty = q_type_elem_tag(v);
    ray_t* na = ty ? ray_typed_null(ty) : NULL;
    if (!na) { na = RAY_NULL_OBJ; ray_retain(na); }
    ray_t* nn = ray_i64(n);
    ray_t* col = q_take_wrap(nn, na);
    ray_release(nn);
    ray_release(na);
    return col;
}

/* law 20's per-column step: the existing column (or a fresh null column)
 * amended at rows through Amend At — an atom broadcasts, a uniform result
 * scatters pairwise to the ORIGINAL positions. */
static ray_t* upd_amend(ray_t* cur, ray_t* rows, ray_t* v) {
    /* cur owned; consumed on success, released here on error.  The live column keeps its type: new values
     * cross the int/long pair the way an insert's payload does (owner ruling 2026-09-20, TorQ
     * trackservers.q:110 `update hits:1+hits ... where` on an int column; overrides ref/update.md:77). */
    ray_t* cv = (cur && !RAY_IS_ERR(cur) && ray_is_vec(cur) && q_type_widens(cur->type, q_type_elem_tag(v)))
                    ? q_dollar_cast(cur->type, v) : NULL;
    if (cv && RAY_IS_ERR(cv)) { ray_release(cur); return cv; }
    ray_t* r = q_index_amend_at(cur, rows, NULL, cv ? cv : v);
    if (cv) ray_release(cv);
    if (!r || RAY_IS_ERR(r)) {
        ray_release(cur);
        return r ? r : q_err(QE_TYPE);
    }
    return r;
}

/* A result too short to be a column is a constant in Update: a zero-item list fills each of the n rows it reaches
 * whole (peachq#101); when the update reaches every row of an ungrouped table, a one-item list gives each row its
 * item, n#v (owner 2026-11-09, Dznwxm) — a Where phrase reaching fewer rows keeps 'length (DefconQ concepts/qsql.mdx); every
 * other count mismatch stays 'length. */
static int upd_is_const(ray_t* v, int64_t n, int whole) {
    if (ray_is_atom(v) || !(ray_is_vec(v) || v->type == RAY_ENUM || v->type == RAY_LIST)) return 0;
    int64_t c = q_count(v);
    return c == 0 ? n > 0 : whole && c == 1 && n != 1;
}

/* What the amend starts from.  `full` = the update reaches EVERY row, so no
 * value of the old column survives and its type has no claim — a fresh null
 * column of the PHRASE's type is why `update avg weight by city from p` turns
 * an int column float (ref/update.md By phrase: the groups partition the whole
 * table).  Under a Where phrase the live column stands and "new values must
 * have the type of the column being amended"; a result naming no element type
 * (a nested column) claims nothing either way. */
static ray_t* upd_col_start(ray_t* t, int64_t nm, ray_t* v, int full) {
    ray_t* cur = from_col_owned(t, nm);                 /* owned or NULL */
    if (RAY_IS_ERR(cur)) return cur;
    /* an enum phrase claims its type too (20h sits outside the ray_is_vec
     * band, so elem-tag alone misses it): a full update re-types the column
     * — `update `dom$col from `t`, the training doc's FK creation path */
    if (cur && !(full && (q_type_elem_tag(v) || q_enum_is(v)))) return cur;
    if (cur) ray_release(cur);
    return null_col_like(v, q_count(t));
}

/* each of idx's rows' group number (a NULL idx: every row); NULL where a group is not row numbers */
static ray_t* by_gpos(ray_t* gidxs, ray_t* idx, int64_t n) {
    ray_t* gid = rows_new(n);
    if (RAY_IS_ERR(gid)) { ray_release(gid); return NULL; }
    int64_t* g = (int64_t*)ray_data(gid);
    for (int64_t k = 0; k < q_count(gidxs); k++) {
        ray_t* gi = ((ray_t**)ray_data(gidxs))[k];
        const int64_t* r = gi && gi->type == RAY_I64 ? (const int64_t*)ray_data(gi) : NULL;
        for (int64_t j = 0; r && j < q_count(gi); j++)
            if (r[j] >= 0 && r[j] < n) g[r[j]] = k;
            else r = NULL;
        if (!r) { ray_release(gid); return NULL; }
    }
    if (!idx || idx_is_identity(idx, n)) return gid;
    ray_t* p = gather(gid, idx);
    ray_release(gid);
    if (p && !RAY_IS_ERR(p) && p->type == RAY_I64) return p;
    if (p) ray_release(p);
    return NULL;
}

/* f of d at each group's rows — gidxs[j], or with no gidxs run j of `rows` (the lens[j] after run j-1) — as one
 * typed vector.  Many small groups (under ~1024 rows each, where a call per group costs more than its rows) take
 * f's run kernel over d laid out group by group, the rest a call per group.  NULL where a group's answer is not
 * an atom. */
static ray_t* fby_groups(ray_t* f, ray_t* d, ray_t* gidxs, ray_t* rows, ray_t* lens) {
    int64_t ng = q_count(lens);
    const int64_t* len = (const int64_t*)ray_data(lens);
    ray_t* out = NULL;
    if (ng * 1024 > q_count(d)) {
        ray_t* all = rows ? (ray_retain(rows), rows) : by_rows(gidxs);
        ray_t* dg = all ? gather(d, all) : NULL;
        out = dg && !RAY_IS_ERR(dg) ? q_agg_runs(f, dg, lens) : NULL;
        if (dg) ray_release(dg);
        if (all) ray_release(all);
    }
    if (!out) {
        out = ray_list_new(ng);
        for (int64_t j = 0, lo = 0; j < ng && !RAY_IS_ERR(out); lo += len[j], j++) {
            ray_t* gj = gidxs ? ((ray_t**)ray_data(gidxs))[j] : by_run(NULL, &rows, 1, lo, lo + len[j]);
            ray_t* dj = RAY_IS_ERR(gj) ? NULL : gather(d, gj);
            if (!gidxs) ray_release(gj);
            ray_t* v = dj && !RAY_IS_ERR(dj) ? q_eval_apply_concrete(q_eval_apply_value(f, &dj, 1)) : dj;
            if (dj && v != dj) ray_release(dj);
            if (!v || RAY_IS_ERR(v)) { ray_release(out); out = v; break; }
            out = ray_list_append(out, v);
            ray_release(v);
        }
    }
    ray_t* c = !out || RAY_IS_ERR(out) ? NULL : q_list_collapse(out);
    if (out) ray_release(out);
    if (c && !RAY_IS_ERR(c) && ray_is_vec(c) && q_count(c) == ng) return c;
    if (c) ray_release(c);
    return NULL;
}

/* `group` of a table by its own row core: each row's group number (*gid), every row group by group, each group's
 * ascending (*rows), and the group lengths */
static ray_t* fby_table_groups(ray_t* t, ray_t** gid, ray_t** rows) {
    int64_t m = q_count(t);
    int64_t* at = malloc(sizeof(int64_t) * (size_t)m);
    *gid = rows_new(m);
    *rows = rows_new(m);
    int64_t ng = at && !RAY_IS_ERR(*gid) && !RAY_IS_ERR(*rows)
                     ? q_table_row_groups(t, ray_table_ncols(t), ray_data(*gid), at) : -1;
    ray_t* lens = ng < 0 ? NULL : rows_new(ng);
    if (lens && !RAY_IS_ERR(lens)) {
        const int64_t* g = (const int64_t*)ray_data(*gid);
        int64_t* len = (int64_t*)ray_data(lens);
        memset(len, 0, sizeof(int64_t) * (size_t)ng);
        for (int64_t r = 0; r < m; r++) len[g[r]]++;
        for (int64_t j = 0, s = 0; j < ng; s += len[j], j++) at[j] = s;
        for (int64_t r = 0; r < m; r++) ((int64_t*)ray_data(*rows))[at[g[r]]++] = r;
    }
    free(at);
    if (lens && !RAY_IS_ERR(lens)) return lens;
    if (lens) ray_release(lens);
    ray_release(*gid);
    ray_release(*rows);
    *gid = *rows = NULL;
    return NULL;
}

/* `(f;d) fby y` (ref/fby.md: `(f each d group y) y`), f `count` or a builtin aggregate and y a vector or a table:
 * f answers every group at once and each row takes its own group's value.  NULL: not that shape, an empty y, or a
 * group whose answer is not an atom — .q.fby answers. */
static ray_t* fby_grouped(ray_t* x, ray_t* y) {
    ray_t* f = x->type == RAY_LIST && q_count(x) == 2 ? ((ray_t**)ray_data(x))[0] : NULL;
    ray_t* d = f ? ((ray_t**)ray_data(x))[1] : NULL;
    int64_t m = q_count(y);
    int cnt = f && f == q_registry_lookup_name("count", 5, Q_MONADIC);
    const q_op_t* row = f && f->type == RAY_UNARY ? q_registry_row_of(f, Q_MONADIC) : NULL;
    if (!d || !(ray_is_vec(d) || (cnt && (d->type == RAY_LIST || q_type_is_table(d)))) ||
        !(cnt || q_registry_family(row) == Q_FAM_AGGREGATE) ||
        !m || q_count(d) != m || !((ray_is_vec(y) && y->type != RAY_STR) || q_type_is_table(y)))
        return NULL;
    ray_t *gid = NULL, *rows = NULL, *lens = NULL, *gidxs = NULL;
    ray_t* g = q_type_is_table(y) ? NULL : q_group_wrap(y);
    if (!g) lens = fby_table_groups(y, &gid, &rows);
    else if (!RAY_IS_ERR(g) && q_type_is_dict(g)) {
        gidxs = ray_dict_vals(g);
        gid = by_gpos(gidxs, NULL, m);
        lens = gid ? rows_new(q_count(gidxs)) : NULL;
        for (int64_t j = 0; lens && !RAY_IS_ERR(lens) && j < q_count(gidxs); j++)
            ((int64_t*)ray_data(lens))[j] = q_count(((ray_t**)ray_data(gidxs))[j]);
    }
    ray_t* v = !lens || RAY_IS_ERR(lens) ? NULL : cnt ? (ray_retain(lens), lens) : fby_groups(f, d, gidxs, rows, lens);
    ray_t* r = v ? gather(v, gid) : NULL;
    if (v) ray_release(v);
    if (lens) ray_release(lens);
    if (gid) ray_release(gid);
    if (rows) ray_release(rows);
    if (g) ray_release(g);
    if (r && !RAY_IS_ERR(r)) return r;
    if (r) ray_release(r);
    return NULL;
}

/* a tree that only reads: a column or `i` (a view or a lambda local could run code), a constant, or a list, flip or
 * dict of such — `([]sym;ex)` */
static int fby_reads(ray_t* t, ray_t* tbl) {
    if (!t || t->type != RAY_LIST) return t && (t->type == -RAY_SYM ? by_col_name(t->i64, tbl) : t->type != RAY_SYM);
    int64_t n = q_count(t);
    ray_t** e = (ray_t**)ray_data(t);
    if (n == 1) return 1;
    if (!(e[0] == q_registry_list_value() || (n == 2 && e[0] == q_registry_lookup_name("+", 1, Q_MONADIC)) ||
          (n == 3 && e[0] == q_registry_lookup_name("!", 1, Q_DYADIC))))
        return 0;
    for (int64_t k = 1; k < n; k++)
        if (!fby_reads(e[k], tbl)) return 0;
    return 1;
}

/* `(f;col) fby key` with f a value and both arguments only reading */
static int fby_node(ray_t* t, ray_t* tbl) {
    ray_t** e = t && t->type == RAY_LIST && q_count(t) == 3 ? (ray_t**)ray_data(t) : NULL;
    ray_t** x = e && e[1] && e[1]->type == RAY_LIST && q_count(e[1]) == 3 ? (ray_t**)ray_data(e[1]) : NULL;
    return x && q_eval_apply_carrier_kind(e[0]) == Q_EVAL_CAR_LAMBDA &&
           e[0] == q_env_peek(ray_sym_intern_runtime(".q.fby", 6)) && x[0] == q_registry_list_value() && x[1] &&
           x[1]->type == RAY_UNARY && fby_reads(x[2], tbl) && fby_reads(e[2], tbl);
}

/* a phrase no part of which changes what another reads — columns, constants, fby nodes, and atomic or aggregate
 * builtins over such — so its fby nodes may evaluate first */
static int fby_pure(ray_t* t, ray_t* tbl) {
    int64_t n = t && t->type == RAY_LIST ? q_count(t) : 0;
    ray_t** e = n ? (ray_t**)ray_data(t) : NULL;
    if (fby_reads(t, tbl) || fby_node(t, tbl)) return 1;
    if (n < 2) return 0;
    const q_op_t* row = n <= 3 && e[0] && (e[0]->type == RAY_UNARY || e[0]->type == RAY_BINARY)
                            ? q_registry_row_of(e[0], n == 2 ? Q_MONADIC : Q_DYADIC) : NULL;
    q_family_t fam = q_registry_family(row);
    if (fam != Q_FAM_ATOMIC && fam != Q_FAM_AGGREGATE) return 0;
    for (int64_t k = 1; k < n; k++)
        if (!fby_pure(e[k], tbl)) return 0;
    return 1;
}

/* each fby node replaced by its column through fby_grouped, quoted; NULL where none was */
static ray_t* fby_subst_nodes(ray_t* tree, ray_t* tbl) {
    int64_t n = tree && tree->type == RAY_LIST ? q_count(tree) : 0;
    ray_t** e = n ? (ray_t**)ray_data(tree) : NULL;
    if (n < 2) return NULL;
    if (fby_node(tree, tbl)) {
        ray_t* y = q_eval_apply_concrete(q_eval(e[2]));
        ray_t* x = y && !RAY_IS_ERR(y) ? q_eval_apply_concrete(q_eval(e[1])) : NULL;
        ray_t* v = x && !RAY_IS_ERR(x) ? fby_grouped(x, y) : NULL;
        if (x) ray_release(x);
        if (y) ray_release(y);
        ray_t* q = v ? q_enlist_wrap(&v, 1) : NULL;
        if (v) ray_release(v);
        if (q && !RAY_IS_ERR(q)) return q;
        if (q) ray_release(q);
        return NULL;
    }
    ray_t* out = NULL;
    for (int64_t k = 0; k < n; k++) {
        ray_t* s = fby_subst_nodes(e[k], tbl);
        if (!s) continue;
        if (!out) {
            out = ray_list_new(n);
            for (int64_t j = 0; j < n && !RAY_IS_ERR(out); j++) out = ray_list_append(out, e[j]);
            if (RAY_IS_ERR(out)) { ray_release(s); return NULL; }
        }
        ray_release(((ray_t**)ray_data(out))[k]);
        ((ray_t**)ray_data(out))[k] = s;
    }
    return out;
}

/* A pure phrase with its fby nodes answered ahead of it, each in the phrase's own scope so its names read what the
 * phrase's would; NULL where none was.  A node fby_grouped declines stays, for .q.fby to evaluate as written. */
static ray_t* fby_subst(ray_t* tree, ray_t* t) {
    return !q_type_is_dict(t) && fby_pure(tree, t) ? fby_subst_nodes(tree, t) : NULL;
}

/* Update's By, every group at once: the phrase's aggregates answer each group through the grouped pass, each row
 * takes its own group's answer, and the row-wise rest (`price-avg price`, `i`) is evaluated once over idx — the
 * column the per-group amends would build.  NULL declines to them, and so does a lambda: a group's answer that
 * cannot amend must stop the update before the next group's call. */
static ray_t* upd_by_whole(ray_t* tree, ray_t* t, int64_t nm, ray_t* idx, ray_t* gidxs, ray_t** rows, int full) {
    if (!q_count(gidxs) || q_type_is_dict(t) || t == g_part_tbl || !tree ||
        !(tree->type == -RAY_SYM || tree->type == RAY_LIST))
        return NULL;
    int agg = by_is_agg(tree, t, 0) || by_is_agg_expr(tree, t);
    int row = !agg && by_rowwise(tree, t);
    if (!agg && !row && !by_is_row_expr(tree, t)) return NULL;
    if (!*rows) *rows = by_rows(gidxs);
    ray_t* gpos = *rows && !row ? by_gpos(gidxs, idx, q_count(t)) : NULL;
    if (!*rows || (!row && !gpos)) return NULL;
    ray_t* v = NULL;
    if (agg) {
        ray_t* g = by_col_grouped(tree, t, gidxs, rows);
        if (g && !RAY_IS_ERR(g) && ray_is_vec(g) && q_count(g) == q_count(gidxs)) v = gather(g, gpos);
        if (g) ray_release(g);
    } else {
        ray_t* sub = row ? (ray_retain(tree), tree) : by_agg_subst(tree, t, gidxs, *rows, gpos);
        ray_t* names = sub ? ray_vec_new(RAY_SYM, 4) : NULL;
        if (names) phrase_names(tree, &names);
        if (names && !RAY_IS_ERR(names)) v = phrase_eval_cols(sub, t, idx, names, false);
        if (names) ray_release(names);
        if (sub) ray_release(sub);
    }
    if (gpos) ray_release(gpos);
    if (v && (RAY_IS_ERR(v) || !ray_is_vec(v) || q_count(v) != q_count(idx))) { ray_release(v); v = NULL; }
    if (!v || (full && idx_is_identity(idx, q_count(t)) && !q_attr_letter(v) && q_type_elem_tag(v))) return v;
    ray_t* cur = upd_amend(upd_col_start(t, nm, v, full), idx, v);
    ray_release(v);
    return cur;
}

/* the updated columns as names!cols; grouped when b names groups.  A Where phrase that reaches no row changes no
 * column (ref/update.md: it "restricts the scope of updates"), so on an empty table only a phrase-free update is
 * full (DataIntellectTech/kdbx-modules di/torq/servers/servers.q:182 on an empty `int$() column). */
static ray_t* upd_cols(ray_t* a, ray_t* t, ray_t* idx, ray_t* gidxs, int where) {
    ray_t* keys = ray_dict_keys(a);
    ray_t* rng = ray_dict_vals(a);
    int64_t nc = q_count(rng);
    int whole = q_count(idx) == q_count(t), full = whole && (q_count(idx) || !where);
    ray_t* rows = NULL;
    ray_t* cols = ray_list_new(nc > 0 ? nc : 1);
    for (int64_t j = 0; j < nc && !RAY_IS_ERR(cols); j++) {
        ray_t* nm = q_index_elem_at(keys, j);
        ray_t* tree = q_index_elem_at(rng, j);
        ray_t* cur = NULL;
        ray_t* err = NULL;
        if (!nm || RAY_IS_ERR(nm) || !tree || RAY_IS_ERR(tree)) {
            err = q_err(QE_TYPE);
        } else if (!gidxs) {                             /* ungrouped */
            ray_t* v = phrase_eval(tree, t, idx);
            if (v && !RAY_IS_ERR(v) && upd_is_const(v, q_count(idx), whole)) v = upd_fill(v, q_count(idx));
            if (!v || RAY_IS_ERR(v)) err = v ? v : q_err(QE_TYPE);
            else if (full && (ray_is_vec(v) || v->type == RAY_ENUM || v->type == RAY_LIST) &&
                     q_count(v) == q_count(t)) {
                cur = v;                 /* a FULL update ADOPTS the phrase column —
                                          * `update `g#c from t` keeps the attribute
                                          * (set-attribute.md apply form 3) */
                ray_retain(cur);
                ray_release(v);
            } else if (full && ray_is_atom(v) && !q_enum_is(v)) {      /* n#enum-atom drops the domain */
                cur = conform_col(v, q_count(t));
                if (!cur || RAY_IS_ERR(cur)) { err = cur ? cur : q_err(QE_TYPE); cur = NULL; }
            } else {
                cur = upd_amend(upd_col_start(t, nm->i64, v, full), idx, v);
                if (RAY_IS_ERR(cur)) { err = cur; cur = NULL; }
                ray_release(v);
            }
        } else {                                         /* grouped (law 20) */
            cur = upd_by_whole(tree, t, nm->i64, idx, gidxs, &rows, full);
            if (cur && RAY_IS_ERR(cur)) { err = cur; cur = NULL; }
            int64_t ng = cur ? 0 : q_count(gidxs);
            ray_t** gi = (ray_t**)ray_data(gidxs);
            for (int64_t k = 0; k < ng && !err; k++) {
                ray_t* v = phrase_eval(tree, t, gi[k]);
                int konst = v && !RAY_IS_ERR(v) && upd_is_const(v, q_count(gi[k]), 0);
                if (konst) v = upd_fill(v, q_count(gi[k]));
                if (!v || RAY_IS_ERR(v)) { err = v ? v : q_err(QE_TYPE); break; }
                if (!cur) cur = (full && konst) ? null_col_like(v, q_count(t)) : upd_col_start(t, nm->i64, v, full);
                cur = upd_amend(cur, gi[k], v);
                if (RAY_IS_ERR(cur)) { err = cur; cur = NULL; }
                ray_release(v);
            }
            if (!err && !cur) {                          /* zero groups */
                ray_t* v = by_empty_probe(tree, t);
                if (RAY_IS_ERR(v)) err = v;
                else {
                    cur = upd_col_start(t, nm->i64, v, full);
                    ray_release(v);
                    if (RAY_IS_ERR(cur)) { err = cur; cur = NULL; }
                }
            }
        }
        if (nm && !RAY_IS_ERR(nm)) ray_release(nm);
        if (tree && !RAY_IS_ERR(tree)) ray_release(tree);
        if (err) { ray_release(cols); cols = err; break; }
        cols = ray_list_append(cols, cur);
        ray_release(cur);
    }
    if (rows) ray_release(rows);
    if (RAY_IS_ERR(cols)) return cols;
    ray_t* d = q_bang(keys, cols);
    ray_release(cols);
    return d;
}

/* Update on a table (law 20): amended columns then `flip (flip t),newcols` —
 * the dict-join right-override creates absent sel-key columns. */
static ray_t* update_table(ray_t* a, ray_t* b, ray_t* t, ray_t* idx, int where) {
    ray_t* gidxs = NULL;
    ray_t* kt = NULL;
    int grouped = !(is_bool_atom(b, 0) || is_empty_gen(b));
    if (grouped) {
        ray_t* trees = NULL;
        ray_t* names = by_specs(b, &trees);
        if (!names || RAY_IS_ERR(names)) return names ? names : q_err(QE_TYPE);
        kt = by_group(names, trees, t, idx, &gidxs);
        ray_release(names);
        ray_release(trees);
        if (RAY_IS_ERR(kt)) return kt;
    }
    ray_t* nd = upd_cols(a, t, idx, gidxs, where);
    if (kt) { ray_release(gidxs); ray_release(kt); }
    if (!nd || RAY_IS_ERR(nd)) return nd ? nd : q_err(QE_TYPE);
    ray_t* cd = q_table_to_dict(t);
    ray_t* merged = (cd && !RAY_IS_ERR(cd)) ? q_join_wrap(cd, nd) : cd;
    if (cd && !RAY_IS_ERR(cd) && merged != cd) ray_release(cd);
    ray_release(nd);
    if (!merged || RAY_IS_ERR(merged)) return merged ? merged : q_err(QE_TYPE);
    ray_t* out = q_flip_wrap(merged);
    ray_release(merged);
    return out;
}

/* update on a plain dict: the dict source binding (phrase_eval); result is the
 * dict-join right-override d,a-evaluated (ref/update.md; by -> 'type 4.1) */
static ray_t* update_dict(ray_t* a, ray_t* b, ray_t* c, ray_t* d) {
    if (!(is_bool_atom(b, 0) || is_empty_gen(b))) return q_err(QE_TYPE);
    if (!no_where(c)) return q_err(QE_NYI);
    ray_t* idx = til_count(d);
    if (RAY_IS_ERR(idx)) return idx;
    ray_t* vals = sel_cols(ray_dict_vals(a), d, idx, 0);
    ray_release(idx);
    if (RAY_IS_ERR(vals)) return vals;
    ray_t* nd = q_bang(ray_dict_keys(a), vals);
    ray_release(vals);
    if (!nd || RAY_IS_ERR(nd)) return nd ? nd : q_err(QE_TYPE);
    ray_t* r = q_join_wrap(d, nd);
    ray_release(nd);
    return r;
}

/* is a the delete-columns shape: a symbol vector, empty included */
static int is_symvec(ray_t* a) { return a && a->type == RAY_SYM; }

/* `delete a from `.` / `![`.ns;();0b;`a`b]` — EXPUNGE (q4m3 §12.5).  A namespace
 * is not a dict to rewrite: each name is unbound from the K-tree, so an emptied
 * namespace survives (kdb keeps it in `key ``).  The names are the namespace's
 * own members, absolute — `` `. `` reaches the root under any `\d` or lambda scope.
 * A named marker goes like any member (owner 2026-11-16, resq test_runner.q). */
static ray_t* expunge_ns(int64_t ns, ray_t* names) {
    int64_t n = q_count(names);
    int64_t scope = q_env_scope(0);
    ray_t* e = NULL;
    int marker = 0;
    for (int64_t i = 0; i < n && !e; i++) {
        int64_t member = ray_read_sym(ray_data(names), i, RAY_SYM, names->attrs);
        if (member == q_env_marker_sym()) { marker = 1; continue; }
        int64_t full = q_env_qualify(ns, member);
        ray_err_t rc = full < 0 ? RAY_ERR_DOMAIN : q_env_unbind(full);
        if (rc != RAY_OK) e = rc == RAY_ERR_NOUPDATE ? q_env_err(rc) : q_err(QE_ASSIGN);
    }
    q_env_scope(scope);
    if (!e && marker && q_env_ns_unmark(ns) != RAY_OK) e = q_err(QE_ASSIGN);
    return e;
}

static ray_t* bang_qsql(ray_t** args) {
    ray_t* tslot = args[0];
    ray_t* c = args[1];
    ray_t* b = args[2];
    ray_t* a = args[3];
    int64_t name = -1;
    ray_t* src;
    {   /* by-NAME mutation of a provider coordinate: table form is phase-2
         * ('nyi); a connection form in a table position is 'domain */
        int form = q_provider_coord_sym_form(tslot);
        if (form == 2) return q_err(QE_NYI);
        if (form == 1) return q_err(QE_DOMAIN);
    }
    if (tslot && tslot->type == -RAY_SYM) {
        name = tslot->i64;
        if (q_env_writable(name) != RAY_OK) return q_env_err(RAY_ERR_NOUPDATE);
        if ((is_symvec(a) || is_empty_gen(a)) && no_where(c) && q_env_ns_exists(name)) {
            ray_t* names = q_count(a) > 0 ? a : q_key_name(name);   /* no names: every member (ref/delete.md:122) */
            if (RAY_IS_ERR(names)) return names;
            ray_t* e = expunge_ns(name, names);
            if (names != a) ray_release(names);
            if (e) return e;
            ray_retain(tslot);
            return tslot;
        }
        src = q_env_handle_resolve(name);
        if (!src) return q_err(QE_NAME);
        if (RAY_IS_ERR(src)) return src;
    } else if (tslot) {
        ray_retain(src = tslot);
    } else {
        return q_err(QE_TYPE);
    }
    /* by name it would rebind the database's table as its in-memory copy */
    if (name >= 0 && q_splay_table_named(src)) { ray_release(src); return q_err(QE_PAR); }
    ray_t* mapped = q_splay_deferred_map(src, NULL);
    if (mapped) {
        ray_release(src);
        if (RAY_IS_ERR(mapped)) return mapped;
        src = mapped;
    }
    /* A mapped splay refuses schema changes and every write-back — BOTH delete
     * forms and the name form (kb/splayed-tables.md:350-354: `delete volume
     * from `trade` and `trade: delete volume from trade` are each 'splay).  A
     * value-form UPDATE is a plain query over the mapped columns. */
    if (q_splay_table_path(src)) {
        if (name >= 0 || !q_type_is_dict(a)) { ray_release(src); return q_err(QE_SPLAY); }
    }
    /* a provider carrier: by-NAME mutation is phase-2 ('nyi); by VALUE the
     * carrier materializes through the provider and updates locally */
    if (q_provider_carrier_is(src)) {
        if (name >= 0) { ray_release(src); return q_err(QE_NYI); }
        ray_t* m = q_provider_carrier_table(src);
        ray_release(src);
        if (!m || RAY_IS_ERR(m)) return m ? m : q_err(QE_TYPE);
        src = m;
    }
    ray_t* r;
    int64_t nk = 0;                 /* keyed source: re-key the result */
    if (q_type_is_dict(src) && !q_type_is_keyed(src)) {
        if (q_type_is_dict(a))      r = update_dict(a, b, c, src);
        else if ((is_symvec(a) || is_empty_gen(a)) && no_where(c)) r = dict_drop_keys(a, src);
        else                        r = q_err(QE_NYI);
    } else {
        ray_t* t = src;
        if (q_type_is_keyed(src)) {
            nk = ray_table_ncols(ray_dict_keys(src));
            t = q_bang_enkey(0, src);               /* law 24: unkey */
            if (!t || RAY_IS_ERR(t)) { ray_release(src); return t ? t : q_err(QE_TYPE); }
        } else if (q_type_is_table(src)) {
            ray_retain(t);
        } else {
            ray_release(src);
            return q_err(QE_TYPE);
        }
        if (is_symvec(a) && q_count(a) > 0 && no_where(c)) {
            r = entries_verb(a, t, 1);              /* law 18: cols ≡ a _ t */
            /* a table stripped of EVERY column has no domain (an emptied dict does) */
            if (r && !RAY_IS_ERR(r) && ray_table_ncols(r) == 0) {
                ray_release(r);
                r = q_err(QE_DOMAIN);
            }
            for (int64_t i = 0; i < nk; i++)
                if (q_eval_symvec_has(a, ray_table_col_name(t, i))) nk = 0;
            if (r && !RAY_IS_ERR(r) && ray_table_ncols(r) <= nk) nk = 0;
        } else {
            ray_t* idx = where_fold(c, t);
            if (RAY_IS_ERR(idx)) r = idx;
            else if (q_type_is_dict(a)) {           /* UPDATE */
                r = update_table(a, b, t, idx, !no_where(c));
                ray_release(idx);
            } else if (is_symvec(a) && q_count(a) == 0) {
                /* law 19: delete rows ≡ the complement select; () is no name list (funsql.md:570) */
                ray_t* full = til_count(t);
                ray_t* keep = RAY_IS_ERR(full) ? full : q_except_wrap(full, idx);
                if (full != keep && !RAY_IS_ERR(full)) ray_release(full);
                r = (keep && !RAY_IS_ERR(keep)) ? gather(t, keep) : keep;
                if (keep && !RAY_IS_ERR(keep) && r != keep) ray_release(keep);
                ray_release(idx);
            } else {
                ray_release(idx);
                r = q_err(QE_TYPE);
            }
        }
        if (nk > 0 && r && !RAY_IS_ERR(r)) {
            ray_t* rk = q_bang_enkey(nk, r);
            ray_release(r);
            r = rk;
        }
        ray_release(t);
    }
    ray_release(src);
    if (name >= 0 && r && !RAY_IS_ERR(r)) {
        /* name form (law 21): amend in place, hand back the name */
        ray_err_t e = q_env_handle_set(name, r);
        if (e != RAY_OK) { ray_release(r); return q_env_err(e); }
        ray_release(r);
        ray_retain(tslot);
        return tslot;
    }
    return r;
}


ray_t* q_funsql_ques_wrap(ray_t** args, int64_t n) {
    if (n == 2) return q_roll_wrap(args[0], args[1]);
    if (n == 3) {
        if (args[0] && (args[0]->type == RAY_BOOL || args[0]->type == -RAY_BOOL))
            return vec_cond(args[0], args[1], args[2]);
        return ques_simple_exec(args[0], args[1], args[2]);
    }
    if (n >= 4 && n <= 6) return ques_select(args, n);
    return q_err(QE_RANK);
}

ray_t* q_funsql_bang_wrap(ray_t** args, int64_t n) {
    if (n == 2) return q_bang(args[0], args[1]);
    if (n == 4) return bang_qsql(args);
    return q_err(QE_RANK);
}
