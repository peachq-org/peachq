// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* q_adverb — the native adverb engine (split from the apply module 2026-07-30):
 * the Scan/Over accumulators (ref/accumulators.md) and the maps — Each, Each
 * Left/Right, Each Prior, Case (ref/maps.md) — plus manifest monomorphization
 * off the Q_OPS[] mono column.  q_adverb_apply is the one entry (the walker's
 * adverb nodes and the apply module's derived-value/keyword-HOF arms both land
 * here); derived evaluations call back out through q_eval_apply.  Same
 * refcount contract: args borrowed, result owned. */
#include "qlang/q_count.h"
#include "qlang/eval/q_eval.h"
#include "qlang/eval/q_dbg.h"   /* q_dbg_stop — an interrupted scan suspends where it stopped */
#include "qlang/q_prim.h"
#include "qlang/eval/q_eval_internal.h"
#include "qlang/base/q_err.h"
#include "qlang/q_ops.h"       /* q_ops_find + manifest columns + the identity-table accessors */
#include "qlang/q_registry.h"  /* q_registry_row_of, q_registry_row_kernel */
#include "qlang/q_registry_internal.h" /* q_flip_wrap, q_join_wrap (tables Join Each column-wise); q_lj_wrap (`t,\:kt`);
                                         * xprev (Each Prior predecessors) */
#include "qlang/base/q_type.h"
#include "qlang/ops/q_index.h" /* q_index_elem_at — the one element accessor; q_index_amend_at */
#include "qlang/io/q_splay.h"  /* q_splay_contained — a result entering the list a map or scan assembles */
#include "qlang/ops/q_dollar.h"
#include "qlang/ops/q_vecop.h"  /* q_vecop_is_not — `~:` over symbols goes item by item */
#include "table/dict.h"
#include "ops/idxop.h"     /* ray_attr_drop_fn — Join Each sheds a shared column's letter on a copy */
#include "core/pardbg.h"   /* ray_pardbg_env: temporary scaffolding */
#include "qlang/q_env.h"   /* q_env_secondary_enter — Each Parallel's items as secondary tasks */
#include <string.h>

/* An iterated dict argument IS its values — for the maps, and for the
 * accumulators by ref/accumulators.md:414 ("Over ... reduces lists AND
 * DICTIONARIES to atoms").  A keyed table is a dict too: its values are a
 * table, whose own items are rows, so the two laws compose and it needs no
 * arm of its own. */
static ray_t* iter_dict_vals(ray_t* x) {
    return (x && x->type == RAY_DICT) ? ray_dict_vals(x) : NULL;
}

/* re-key a UNIFORM result (each, scan, prior) onto x's keys; consumes r.  An
 * aggregate (over) does NOT re-key — it has reduced to an atom. */
static ray_t* dict_rekey(ray_t* x, ray_t* r) {
    if (!r || RAY_IS_ERR(r)) return r;
    ray_t* k = ray_dict_keys(x);
    ray_retain(k);
    return ray_dict_new(k, r);
}

/* ----- accumulators: Scan and Over (ref/accumulators.md) -----------------
 * "They have the same syntax and perform the same computation.  But where the
 * Scan-derived functions return the result of each evaluation, those of Over
 * return only the last" (:37) — so ONE engine carries a `keep` flag and every
 * arm below is shared.  `acc_t` is that running result. */
typedef struct { int keep; ray_t* list; ray_t* last; } acc_t;

static void acc_init(acc_t* a, int keep) {
    a->keep = keep;
    a->list = keep ? ray_list_new(0) : NULL;
    a->last = NULL;
}

/* borrows v; returns an owned error when the append failed, else NULL */
static ray_t* acc_push(acc_t* a, ray_t* v) {
    if (a->last) ray_release(a->last);
    ray_retain(v);
    a->last = v;
    if (!a->keep) return NULL;
    ray_retain(v);
    v = q_splay_contained(v);
    if (RAY_IS_ERR(v)) return v;
    a->list = ray_list_append(a->list, v);
    ray_release(v);
    if (!RAY_IS_ERR(a->list)) return NULL;
    ray_t* e = a->list;
    a->list = NULL;
    return e;
}

/* the owned result; an owned `err` wins and the partials are dropped */
static ray_t* acc_finish(acc_t* a, ray_t* err) {
    ray_t* r = err;
    if (!r && a->keep) { r = q_eval_apply_collapse(a->list); a->list = NULL; }
    if (!r) { r = a->last; a->last = NULL; }
    if (a->list) ray_release(a->list);
    if (a->last) ray_release(a->last);
    return r ? r : q_err(QE_TYPE);
}

/* Converge: evaluate until two successive results match, or one matches x
 * (:97).  `~` is the match home, so tolerance is decided in one place. */
static ray_t* acc_converge(ray_t* fv, const q_op_t* frow, ray_t* x, int keep) {
    acc_t a;
    acc_init(&a, keep);
    ray_retain(x);
    ray_t* x0 = q_eval_apply_concrete(x);
    ray_t* cur = x0;
    ray_retain(cur);
    ray_t* err = acc_push(&a, cur);
    while (!err) {
        ray_t* nx = q_eval_apply(fv, frow, &cur, 1);
        if (RAY_IS_ERR(nx)) { err = nx; break; }
        int stop = q_eval_apply_truthy(q_match_wrap(nx, cur), &err) ||
                   (!err && q_eval_apply_truthy(q_match_wrap(nx, x0), &err));
        ray_release(cur);
        cur = nx;
        if (err || stop) break;
        err = acc_push(&a, cur);
    }
    ray_release(cur);
    ray_release(x0);
    return acc_finish(&a, err);
}

/* Do (:134) and While (:193): x is the first result, then `n` more, or one per
 * pass while the unary truth map `t` holds on the running result. */
static ray_t* acc_iterate(ray_t* fv, const q_op_t* frow, ray_t* t, int64_t n,
                          ray_t* x, int keep) {
    const q_op_t* trow = (t && q_eval_apply_is_fnval(t))
                             ? q_registry_row_of(t, Q_MONADIC) : NULL;
    acc_t a;
    acc_init(&a, keep);
    ray_retain(x);
    ray_t* cur = q_eval_apply_concrete(x);
    ray_t* err = acc_push(&a, cur);
    for (int64_t i = 0; !err && (t || i < n); i++) {
        if (t) {
            int go = q_eval_apply_truthy(q_eval_apply(t, trow, &cur, 1), &err);
            if (err || !go) break;
        }
        ray_t* nx = q_eval_apply(fv, frow, &cur, 1);
        ray_release(cur);
        if (RAY_IS_ERR(nx)) { cur = NULL; err = nx; break; }
        cur = nx;
        err = acc_push(&a, cur);
    }
    if (cur) ray_release(cur);
    return acc_finish(&a, err);
}

/* Empty right argument (:385), the value never evaluated.  Over reduces to the
 * left argument (:445), else the value's identity element (:420).  Scan is
 * uniform (:405) and never answers an identity: an empty list, the keyword's
 * own empty when the scan monomorphizes (`(+\)x` agrees with `sums x`, owner
 * ruling 2026-10-09).  Otherwise an empty of a list value's own type (:436),
 * else `()`.  NULL means "let the registered keyword answer". */
static ray_t* acc_empty(ray_t* fv, const q_op_t* frow, ray_t* seed, int keep,
                        int has_mono) {
    if (seed) {
        if (keep) return ray_list_new(0);
        ray_retain(seed);
        return seed;
    }
    ray_t* id = frow && !keep ? q_ops_identity(frow->name, QI_VALUE) : NULL;
    if (id) return id;
    return has_mono ? NULL : q_typed_empty_like(ray_list_new(0), fv);
}

/* item i of an iterated argument; a non-collection is held whole and
 * broadcast, as for the maps (`{x+y*z}\[1000 2000;5 10 15 20;3]`, :355) */
static ray_t* acc_item(ray_t* v, int64_t i) {
    if (!q_type_is_iter(v)) { ray_retain(v); return v; }
    return q_index_elem_at(v, i);
}

/* Binary and higher-rank values (:217, :322): the running left argument is
 * `seed`, or — applied as a unary with no known identity — the first item,
 * which is then the first result (:272).  it[0..nit) are the iterated
 * arguments, conforming lists (:331). */
static ray_t* acc_reduce(ray_t* fv, const q_op_t* frow, ray_t* seed,
                         ray_t** it, int64_t nit, int keep) {
    if (nit < 1 || nit + 1 > APPLY_MAX_ARGS) return q_err(QE_RANK);
    ray_t* iv[APPLY_MAX_ARGS] = {0};
    ray_t* av[APPLY_MAX_ARGS];
    ray_t* dk = NULL;                 /* first dict argument: the result's keys */
    int64_t len = -1;
    int ragged = 0;
    for (int64_t p = 0; p < nit; p++) {
        ray_retain(it[p]);
        iv[p] = q_eval_apply_concrete(it[p]);   /* an iterated DAG has no items */
        ray_t* dv = iter_dict_vals(iv[p]);
        if (dv) {                     /* iterate the VALUES, not the entries */
            ray_retain(dv);
            if (!dk) { dk = iv[p]; ray_retain(dk); }
            ray_release(iv[p]);
            iv[p] = dv;
        }
        if (!q_type_is_iter(iv[p])) continue;
        int64_t c = q_count(iv[p]);
        ragged |= len >= 0 && c != len;
        if (len < 0) len = c;
    }
    ray_t* r;
    if (ragged) {
        r = q_err(QE_LENGTH);
    } else if (len == 0) {
        r = acc_empty(fv, frow, seed, keep, 0);      /* :385, seeded branch */
    } else if (len < 0) {
        /* nothing to iterate over: one evaluation, and the result stays an
         * atom — the derived function is uniform */
        if (seed) {
            av[0] = seed;
            for (int64_t p = 0; p < nit; p++) av[p + 1] = iv[p];
            r = q_eval_apply(fv, frow, av, nit + 1);
        } else {
            ray_retain(iv[0]);
            r = iv[0];
        }
    } else {
        acc_t a;
        acc_init(&a, keep);
        ray_t* err = NULL;
        ray_t* cur;
        int64_t i0 = 0;
        int lam = q_eval_apply_carrier_kind(fv) == Q_EVAL_CAR_LAMBDA;
        if (seed) { ray_retain(seed); cur = seed; }
        else      { cur = acc_item(iv[0], 0); i0 = 1; err = acc_push(&a, cur); }
        for (int64_t i = i0; !err && i < len; i++) {
            /* Over's copy of the running result would make the amend below copy it every step */
            if (!keep && a.last) { ray_release(a.last); a.last = NULL; }
            av[0] = cur;
            for (int64_t p = 0; p < nit; p++) av[p + 1] = acc_item(iv[p], i);
            ray_t* nx = lam ? q_eval_apply_lambda_owned(fv, av, nit + 1) : q_eval_apply_amend_owned(fv, av, nit + 1, -1);
            if (!nx) {
                nx = q_eval_apply(fv, frow, av, nit + 1);
                ray_release(cur);
            }
            for (int64_t p = 0; p < nit; p++) ray_release(av[p + 1]);
            if (RAY_IS_ERR(nx)) { cur = NULL; err = nx; break; }
            cur = nx;
            err = acc_push(&a, cur);
        }
        if (cur) ray_release(cur);
        r = acc_finish(&a, err);
    }
    for (int64_t p = 0; p < nit; p++) ray_release(iv[p]);
    if (dk) {
        if (keep) r = dict_rekey(dk, r);
        ray_release(dk);
    }
    return r;
}

/* An accumulator's value may be a function, a list or a dictionary — the last
 * two being finite-state machines (:59) whose rank is their depth: a simple
 * vector maps one index, a list of lists two (`7 m\c`, :252). */
static int64_t acc_rank(ray_t* fv) {
    if (fv->type == RAY_LIST) {
        ray_t* it = q_count(fv) ? ((ray_t**)ray_data(fv))[0] : NULL;
        return (q_type_is_iter(it) && it->type != RAY_TABLE) ? 2 : 1;
    }
    if (fv->type == RAY_DICT || fv->type == RAY_TABLE || ray_is_vec(fv))
        return 1;
    return q_eval_apply_rank(fv);
}

/* The manifest mono column: `f/` of a registered dyad IS its aggregate kernel
 * — `+/` is `sum`, one threaded reduction, where a naive fold would go item by
 * item.  `\` reads its OWN column: `,` reduces to raze and scans to nothing,
 * so no spelling rule derives one from the other. */
static const char* acc_mono_name(const q_op_t* frow, int keep) {
    return !frow ? NULL : (keep ? frow->mono_scan : frow->mono);
}

static ray_t* acc_mono(const q_op_t* frow, int keep, const q_op_t** mrow) {
    const char* nm = acc_mono_name(frow, keep);
    const q_op_t* row = nm ? q_ops_find(nm, (int)strlen(nm)) : NULL;
    ray_t* mv = q_registry_row_kernel(row);
    *mrow = mv ? row : NULL;
    return mv;
}

/* Unary application of a non-unary value (:259): the seed is the value's
 * identity element when q knows one, else the first item — which is then the
 * first result. */
static ray_t* acc_unary(ray_t* fv, const q_op_t* frow, ray_t* x, int keep) {
    ray_retain(x);
    x = q_eval_apply_concrete(x);              /* materialize at the boundary */
    const q_op_t* mrow = NULL;
    ray_t* dv = iter_dict_vals(x);
    if (dv) {                    /* the values are the domain; Scan re-keys */
        ray_t* dr = acc_unary(fv, frow, dv, keep);
        if (keep) dr = dict_rekey(x, dr);
        ray_release(x);
        return dr;
    }
    ray_t* mv = acc_mono(frow, keep, &mrow);
    /* non-empty boxed lists take the native fold — the aggregate and running wrappers' boxed arms ride base call_fn plumbing
     * (finding 5).  `,`'s mono is the one structural row, and raze is the fold itself, so it takes them too */
    int structural = mv && q_registry_family(mrow) == Q_FAM_STRUCTURAL;
    if (mv && x->type == RAY_LIST && q_count(x) && !structural) mv = NULL;
    ray_t* r;
    /* raze owns its empties: `(,/)""` is `""` (owner 2026-10-04), so `,`'s identity `()` must not answer first */
    if (q_type_is_iter(x) && q_count(x) == 0 && !structural) {
        /* `()` has no type to name an identity, so it keeps none: `(+/)()` is `sum ()` and `(-/)()` is `()` (#87) */
        r = acc_empty(fv, x->type == RAY_LIST ? NULL : frow, NULL, keep, mv != NULL);
        if (!r) r = q_eval_apply(mv, mrow, &x, 1);
    } else if (mv)
        r = q_eval_apply(mv, mrow, &x, 1);
    else {
        /* only a two-sided identity may seed (accumulators.md Unary
         * application); right-only ones fold from the first item: `(%/)x`
         * is x[0]%x[1]%... (ref/divide.md), never (1%x[0])%... */
        ray_t* id = frow ? q_ops_identity(frow->name, QI_SEED) : NULL;
        r = acc_reduce(fv, frow, id, &x, 1, keep);
        if (id) ray_release(id);
    }
    ray_release(x);
    return r;
}

static ray_t* acc_apply(ray_t* fv, const q_op_t* frow, ray_t** args,
                        int64_t n, int keep);

/* `a b\c` with a float b IS `{z+x*y}\[a;b;c]` (accumulators.md:372, V3.1); the
 * loop only runs the shape whose answer it cannot change, the rest go to the lambda */
static ray_t* acc_float_scan(ray_t* a, ray_t* b, ray_t* c) {
    int64_t len = c->type == RAY_F64 ? q_count(c) : 0;
    int bv_vec = b->type == RAY_F64;
    if (a->type == -RAY_F64 && len > 0 && !ray_is_lazy(c) &&
        (!bv_vec || (!ray_is_lazy(b) && q_count(b) == len))) {
        ray_t* out = ray_vec_new(RAY_F64, len);
        if (RAY_IS_ERR(out)) return out;
        out->len = len;
        const double* cv = (const double*)ray_data(c);
        const double* bv = bv_vec ? (const double*)ray_data(b) : &b->f64;
        double* o = (double*)ray_data(out);
        double s = a->f64;
        for (int64_t i = 0; i < len; i++) {
            ray_t* stop = !(i & 0xffff) && q_eval_interrupt_take() ? q_dbg_stop() : NULL;
            if (stop) { ray_release(out); return stop; }
            volatile double p = s * bv[bv_vec ? i : 0];   /* no FMA: the lambda rounds x*y first */
            s = cv[i] + p;
            if (__builtin_isnan(s)) s = NULL_F64;   /* the arithmetic kernels' one NaN */
            o[i] = s;
        }
        return out;
    }
    ray_t* lam = q_eval_statement("{z+x*y}", NULL);
    if (RAY_IS_ERR(lam)) return lam;
    ray_t* r = acc_apply(lam, NULL, (ray_t*[]){ a, b, c }, 3, 1);
    ray_release(lam);
    return r;
}

/* Scan `\` and Over `/`: one classifier over the doc's own taxonomy — the
 * value's rank picks unary-value control flow (Converge / Do / While, :81)
 * or the reduction of a binary-or-higher value (:217, :322). */
static ray_t* acc_apply(ray_t* fv, const q_op_t* frow, ray_t** args,
                        int64_t n, int keep) {
    if (n < 1) return q_err(QE_RANK);
    /* the mono column is the ROW's property and is read before the value:
     * `|`'s dyad is a deferred cell, so its operand value is monadic `reverse`
     * and a rank test would read Converge where the manifest says max */
    if (n == 1 && acc_mono_name(frow, keep))
        return acc_unary(fv, frow, args[0], keep);
    /* a LIST value applied as a unary to an empty argument yields an empty of
     * the VALUE's own type, unevaluated (:436) — this outranks the rank test,
     * which would otherwise read a simple vector as a Converge machine */
    if (n == 1 && !q_eval_apply_is_fn(fv) && q_type_is_iter(args[0]) &&
        args[0]->type != RAY_TABLE && q_count(args[0]) == 0)
        return q_typed_empty_like(ray_list_new(0), fv);
    if (keep && n == 2 && (fv->type == RAY_F64 || fv->type == -RAY_F64))
        return acc_float_scan(args[0], fv, args[1]);
    int64_t rank = acc_rank(fv);
    if (rank < 0 && n <= 2 && q_eval_apply_fnv_matrix_row(frow)) rank = 2;   /* `(!/)x` reduces */
    /* a variadic value reads as the UNARY form in both binary shapes:
     * `5 enlist\1` (:151) is Do-5 of unary enlist, not enlist[5;1].  Past two
     * arguments there is no unary reading left and a variadic ternary
     * (`ssr\[s;x;y]`) reduces */
    if (rank == 1 || (rank < 0 && n <= 2)) {
        if (n == 1) return acc_converge(fv, frow, args[0], keep);
        if (n != 2) return q_err(QE_RANK);
        /* the left argument separates the two binary forms: an integer counts
         * the passes, a negative one none (KX ml utilities.q:38), anything else
         * is the unary truth map (:95) */
        if (!q_type_is_int_atom(args[0]))
            return acc_iterate(fv, frow, args[0], 0, args[1], keep);
        return acc_iterate(fv, frow, NULL, q_type_as_i64(args[0]), args[1], keep);
    }
    if (n == 1) return acc_unary(fv, frow, args[0], keep);
    if (rank >= 2 && n != rank) return q_err(QE_RANK);
    return acc_reduce(fv, frow, args[0], args + 1, n - 1, keep);
}

typedef struct { ray_t* fv; const q_op_t* frow; } map_zip_t;

static ray_t* map_zip(ray_t* fv, const q_op_t* frow, ray_t** args, int64_t n, uint64_t mask);

/* two dicts of differing keys under a dyad: the pair law aligns them, then Each runs over each aligned group */
static ray_t* map_zip_pair(void* c, ray_t* x, ray_t* y) {
    ray_t* av[2] = { x, y };
    return map_zip(((map_zip_t*)c)->fv, ((map_zip_t*)c)->frow, av, 2, 3);
}

/* A column as the row-by-row Join Each rebuilt it: cells collapsed, no attribute.  A vector column is shared with
 * the operands, so its letter is dropped on a copy (`` `# `` clears s in place); an enum's letter rides its domain
 * slot and a dict column's sits on its key, which the attribute verb's own arms clear. */
static ray_t* join_each_col(void* ctx, ray_t* col) {
    if (col->type == RAY_LIST) return q_list_collapse_atoms(col);
    if (col->type != RAY_STR) return ray_is_vec(col) ? ray_attr_drop_fn(col) : q_attr_set_letter(0, col);
    ray_t* l = q_list_uncollapse(col);
    if (!l || RAY_IS_ERR(l)) return l ? l : q_err(QE_OOM);
    ray_t* c = q_list_collapse_atoms(l);
    ray_release(l);
    return c;
}

/* Tables Join Each column-wise (ref/join.md:128): flip (flip x),flip y, so two empty ones keep both column sets */
static ray_t* join_each_tables(ray_t* x, ray_t* y, int64_t len) {
    ray_t* fx = q_flip_wrap(x);
    if (!fx || RAY_IS_ERR(fx)) return fx ? fx : q_err(QE_OOM);
    ray_t* fy = q_flip_wrap(y);
    ray_t* d = fy && !RAY_IS_ERR(fy) ? q_join_wrap(fx, fy) : fy;
    ray_release(fx);
    if (fy && !RAY_IS_ERR(fy)) ray_release(fy);
    if (!d || RAY_IS_ERR(d)) return d ? d : q_err(QE_OOM);
    ray_t* r = q_flip_wrap(d);
    ray_release(d);
    if (!len || !r || RAY_IS_ERR(r)) return r;
    ray_t* c = q_table_map_cols(join_each_col, NULL, r);
    ray_release(r);
    return c;
}

static int64_t g_no_replace;
static _Atomic(uint64_t) g_replaced;

void q_adverb_seam_init(void) { g_no_replace = ray_pardbg_env("PEACHQ_NO_REPLACE", 1, 0); }

uint64_t q_adverb_replaced(void) { return atomic_load_explicit(&g_replaced, memory_order_relaxed); }

/* Each of an atomic value over simple vectors of one length IS the value applied once (ref/maps.md:66, "Each is
 * redundant with atomic functions"): the lift maps the same items.  An Each result is built item by item, so the
 * attribute a kernel may carry over is dropped.  NULL: the items go one at a time.  `~:` over a symbol vector goes item
 * by item, each item a file name (hdel): not `a`b is 'type, hdel each `:a`:b deletes (Dzlyat). */
static ray_t* map_direct(ray_t* fv, const q_op_t* frow, ray_t** av, int64_t n, uint64_t iter, int64_t len) {
    const q_op_t* row;
    if (g_no_replace || len <= 0 || n > 2) return NULL;
    for (int64_t p = 0; p < n; p++)
        if (!(iter >> p & 1) || !ray_is_vec(av[p]) || av[p]->type == RAY_STR ||
            (av[p]->type == RAY_SYM && fv->type == RAY_UNARY && q_vecop_is_not((ray_unary_fn)(uintptr_t)fv->i64)))
            return NULL;
    if (!q_eval_apply_lifts_atomic_at(fv, frow, n, &row)) return NULL;
    atomic_fetch_add_explicit(&g_replaced, 1, memory_order_relaxed);
    ray_t* r = q_eval_apply(fv, row, av, n);
    if (!r || RAY_IS_ERR(r) || !ray_is_vec(r) || !q_attr_letter(r)) return r ? r : q_err(QE_TYPE);
    ray_t* b = q_attr_set_letter(0, r);
    ray_release(r);
    return b ? b : q_err(QE_OOM);
}

/* Each, Each Left and Each Right are ONE law (ref/maps.md: `x f\:y` is
 * `f[;y] each x`).  `mask` names the ITERATED positions — fixed by the
 * operator, never auto-detected — read at i; every other position is held
 * whole, and a non-collection in a masked slot leaves nothing to iterate.
 * An iterated dict is its values, re-keyed on the way out; two of them under
 * a dyad conform by key through the atomic law (:66 "Each is redundant with
 * atomic functions"), past a dyad their keys must match. */
static ray_t* map_zip(ray_t* fv, const q_op_t* frow, ray_t** args, int64_t n,
                      uint64_t mask) {
    if (n < 1 || n > APPLY_MAX_ARGS) return q_err(QE_RANK);
    ray_t* av[APPLY_MAX_ARGS];
    uint64_t iter = 0;
    int64_t len = -1;
    ray_t* dk = NULL;                 /* first iterated dict: the result's keys */
    ray_t* r = NULL;
    for (int64_t p = 0; p < n; p++) {
        ray_retain(args[p]);
        av[p] = q_eval_apply_concrete(args[p]);   /* an iterated DAG has no items */
        if (!(mask >> p & 1)) continue;
        ray_t* dv = iter_dict_vals(av[p]);
        if (dv) {
            if (!dk) { dk = av[p]; ray_retain(dk); }
            else if (!r && !q_match_rec(ray_dict_keys(dk), ray_dict_keys(av[p])))
                r = n == 2 ? q_eval_apply_dict_pair(frow, dk, av[p], map_zip_pair, &(map_zip_t){ fv, frow })
                           : q_err(QE_LENGTH);
            ray_retain(dv);
            ray_release(av[p]);
            av[p] = dv;
        }
        if (!q_type_is_iter(av[p])) continue;
        iter |= (uint64_t)1 << p;
        /* the scan must run to the end so every av[p] is populated for the
         * release below — so record the FIRST verdict only (an owned error
         * overwritten is an owned error leaked) */
        if (len < 0) len = q_count(av[p]);
        else if (len != q_count(av[p]) && !r) r = q_err(QE_LENGTH);
    }
    int whole = r != NULL;                 /* a whole answer or an error: nothing to re-key */
    if (!r && len < 0) r = q_eval_apply(fv, frow, av, n);
    if (!r && !dk) r = map_direct(fv, frow, av, n, iter, len);
    /* a map is uniform: an empty iterated side returns the GENERIC empty list
     * without an evaluation — `type (2*')til 0` is 0h, not 7h (ref/maps.md) — save that tables Join Each
     * column-wise (uqf test_superbook.q:236; SO 73139865) */
    int tables = n == 2 && iter == 3 && q_type_is_table(av[0]) && q_type_is_table(av[1])
                 && (len == 0 || (!q_splay_table_path(av[0]) && !q_splay_table_path(av[1])));
    if (!r && tables && frow && !strcmp(frow->name, ","))
        r = join_each_tables(av[0], av[1], len);
    if (!r && len == 0) r = ray_list_new(0);
    if (!r) {
        ray_t* l = NULL;
        ray_t* ev[APPLY_MAX_ARGS] = {0};
        for (int64_t i = 0; i < len; i++) {
            for (int64_t p = 0; p < n; p++)
                ev[p] = (iter >> p & 1) ? q_index_elem_next(av[p], i, ev[p]) : av[p];
            ray_t* e = q_splay_contained(q_eval_apply_concrete(q_eval_apply(fv, frow, ev, n)));
            if (RAY_IS_ERR(e)) { if (l) ray_release(l); l = e; break; }
            l = q_list_run_push(l, e, len);
            ray_release(e);
            if (RAY_IS_ERR(l)) break;
        }
        for (int64_t p = 0; p < n; p++)
            if (iter >> p & 1) ray_release(ev[p]);
        r = RAY_IS_ERR(l) ? l : q_eval_apply_collapse(l);
    }
    for (int64_t p = 0; p < n; p++) ray_release(av[p]);
    if (dk) {
        if (!whole) r = dict_rekey(dk, r);
        ray_release(dk);
    }
    return r;
}

/* Case (ref/maps.md "Case"): an INTEGER VECTOR at the `'` head is not a value
 * to apply — per index it picks WHICH argument to read, r[i] = args[sel[i]][i].
 * Atom arguments are infinitely repeated and extra arguments are not a rank
 * error, so the count comes from the selector alone. */
static ray_t* case_apply(ray_t* sel, ray_t** args, int64_t n) {
    if (n < 1 || n > APPLY_MAX_ARGS) return q_err(QE_RANK);
    ray_t* av[APPLY_MAX_ARGS];
    for (int64_t p = 0; p < n; p++) {
        ray_retain(args[p]);
        av[p] = q_eval_apply_concrete(args[p]);   /* a picked-from DAG has no items */
    }
    int64_t len = q_count(sel);
    ray_t* l = ray_list_new(len);
    for (int64_t i = 0; i < len && !RAY_IS_ERR(l); i++) {
        ray_t* si = q_index_elem_at(sel, i);
        int64_t k = q_type_is_int_atom(si) ? q_type_as_i64(si) : -1;
        ray_release(si);
        ray_t* e;
        if (k < 0 || k >= n || !av[k]) e = q_err(QE_INDEX);
        else if (q_type_is_iter(av[k]) && av[k]->type != RAY_TABLE)
            e = q_index_elem_at(av[k], i);
        else { ray_retain(av[k]); e = av[k]; }
        if (RAY_IS_ERR(e)) { ray_release(l); l = e; break; }
        l = ray_list_append(l, e);
        ray_release(e);
    }
    for (int64_t p = 0; p < n; p++) ray_release(av[p]);
    return RAY_IS_ERR(l) ? l : q_eval_apply_collapse(l);
}

/* v with y as its first item: in place on the v the caller alone holds, which it consumes */
static ray_t* prior_set_first(ray_t* v, ray_t* y) {
    if (RAY_IS_ERR(v)) return v;
    ray_t* lead = ray_i64(0);
    ray_t* a = q_index_amend_at(v, lead, NULL, y);
    ray_release(lead);
    if (!a || RAY_IS_ERR(a)) ray_release(v);          /* amend consumes v on success */
    return a ? a : q_err(QE_TYPE);
}

/* Each Prior of an atomic dyad over a typed vector IS the dyad applied once to x and its predecessors
 * (prev , -1_x: xprev's shift, prev set in its vacated lead) — one vector op where the item loop boxed
 * every pair.  `~` reads two same-typed atoms as `=` does, so it takes `=`'s kernel; an unseeded lead is a miss
 * whatever it reads (ref/differ.md:19).  An empty x has no pair, so the dyad applies to x itself and the
 * result keeps the type it would have (`deltas `float$()` is 9h).  NULL: not this shape. */
static ray_t* prior_vector(ray_t* fv, const q_op_t* frow, ray_t* prev, ray_t* x, bool lead_miss) {
    if (x->type < RAY_BOOL || x->type > RAY_TIME || !ray_is_atom(prev) || prev->type != -x->type)
        return NULL;
    if (frow && strcmp(frow->name, "~") == 0) {
        frow = q_ops_find("=", 1);
        fv = q_registry_row_value(frow, Q_DYADIC);
    }
    if (!q_eval_apply_lifts_atomic(fv, 2)) return NULL;
    if (q_count(x) == 0) {
        ray_t* av[2] = { x, x };
        return q_eval_apply(fv, frow, av, 2);
    }
    ray_t* one = ray_i64(1);
    ray_t* pred = q_xprev_wrap(one, x);
    if (!lead_miss) pred = prior_set_first(pred, prev);
    ray_release(one);
    if (RAY_IS_ERR(pred)) return pred;
    ray_t* av[2] = { x, pred };
    ray_t* r = q_eval_apply(fv, frow, av, 2);
    ray_release(pred);
    if (!lead_miss || RAY_IS_ERR(r)) return r;
    ray_t* miss = ray_bool(false);
    r = prior_set_first(q_eval_apply_concrete(r), miss);
    ray_release(miss);
    return r;
}

/* Each Prior: fv between each item and the one before it.  Applied as a
 * binary the left argument IS the seed; applied as a unary the seed is the
 * value's identity in x's type when its fold over an empty answers one, else
 * `first 0#x` (ref/maps.md:274). */
static ray_t* prior_each(ray_t* fv, const q_op_t* frow, ray_t* seed, ray_t* x) {
    ray_t* dv = iter_dict_vals(x);               /* prior is uniform: re-keys */
    if (dv) return dict_rekey(x, prior_each(fv, frow, seed, dv));
    ray_retain(x);
    x = q_eval_apply_concrete(x);
    /* unseeded `:':` IS prev, the unit shift `1 xprev x` (W-EXX-091), detected by name at this site, never a
     * manifest column (owner 2026-10-21): prev is a q.q builtin, so it keeps no manifest row */
    if (!seed && frow && strcmp(frow->name, ":") == 0) {
        const q_op_t* xrow = q_ops_find("xprev", 5);
        ray_t* av[2] = { ray_i64(1), x };
        ray_t* r = q_eval_apply(q_registry_row_value(xrow, Q_DYADIC), xrow, av, 2);
        ray_release(av[0]);
        ray_release(x);
        return r;
    }
    /* an atom has no prior: unary Each Prior answers it unchanged (``deltas `a`` is `a, KDB-X peachq#125); prev's is xprev's */
    if (!seed && x->type < 0 && !q_type_is_str_atom(x)) return x;
    ray_t* prev = seed;
    if (prev) ray_retain(prev);
    else {
        /* the seed is the fold of x's empty, the identity a typed empty keeps (`(&/)0#x` is x's own infinity); a
         * general x has no type, so it reads the fold at long.  Cast, because `-` and `%` answer a long:
         * `deltas 1 2h` is the uniform 1 1i (ref/deltas.md) */
        ray_t* none = ray_is_vec(x) ? q_typed_empty_like(ray_list_new(0), x) : ray_vec_new(RAY_I64, 0);
        prev = frow ? acc_unary(fv, frow, none, 0) : NULL;
        ray_release(none);
        if (prev && !RAY_IS_ERR(prev) && !ray_is_atom(prev)) { ray_release(prev); prev = NULL; }
        if (prev && !RAY_IS_ERR(prev) && ray_is_vec(x)) {
            /* kdb irregularity: a one-byte x seeds 0 where the fold answers another type than x's, so `(*':)101b`
             * is 0 0 0i and `(%':)"abac"` leads with 0w (IsItQ corpus/90_enumerated.q:13276, :13294) */
            if (ray_elem_size(x->type) == 1 && prev->type != -x->type) { ray_release(prev); prev = ray_i64(0); }
            ray_t* c = q_dollar_cast(x->type, prev);
            ray_release(prev);
            prev = c;
        }
        /* a seed that fails is the answer wherever there is an item to pair it with */
        if (prev && RAY_IS_ERR(prev) && q_count(x)) { ray_release(x); return prev; }
        /* a fold that answers no atom (`,` its empty, a verb with no identity `()`) leaves `first 0#x`, the
         * out-of-range read x[count x] (ref/apply.md Index) — the typed null, a table's null row, and for a
         * general list the null shaped like its first item, which is what makes basics/comparison.md:220's
         * mixed-atom `(>=) prior` answer 11111b where `()` would not */
        if (!prev && q_type_is_iter(x)) {
            ray_t* n = ray_i64(q_count(x));
            prev = q_index_at(x, &n, 1);
            ray_release(n);
        }
        if (!prev) { prev = RAY_NULL_OBJ; ray_retain(prev); }
    }
    /* unseeded `~':` and `=':` never match their first item (ref/differ.md:19; IsItQ `(=':)(0n;1.5)` is 00b); a
     * null seed would match a leading 0b or null */
    bool lead_miss = !seed && frow && (strcmp(frow->name, "~") == 0 || strcmp(frow->name, "=") == 0);
    ray_t* r = prior_vector(fv, frow, prev, x, lead_miss);
    if (!r && !q_type_is_iter(x)) {
        ray_t* av[2] = { x, prev };
        r = q_eval_apply(fv, frow, av, 2);
    } else if (!r) {
        int64_t len = q_count(x);
        ray_t* l = ray_list_new(len);
        const q_op_t* nrow = q_ops_find("~", 1);          /* monadic `~` is not */
        for (int64_t i = 0; i < len; i++) {
            ray_t* cur = q_index_elem_at(x, i);
            bool miss = i == 0 && lead_miss;      /* the miss is shaped by the item: it reads itself, negated */
            ray_t* av[2] = { cur, miss ? cur : prev };
            ray_t* e = q_splay_contained(q_eval_apply_concrete(q_eval_apply(fv, frow, av, 2)));
            if (miss && !RAY_IS_ERR(e)) {
                ray_t* hit = e;
                e = q_eval_apply(q_registry_row_value(nrow, Q_MONADIC), nrow, &hit, 1);
                ray_release(hit);
            }
            ray_release(prev);
            prev = cur;
            if (RAY_IS_ERR(e)) { ray_release(l); l = e; break; }
            l = ray_list_append(l, e);
            ray_release(e);
        }
        r = RAY_IS_ERR(l) ? l : q_eval_apply_collapse(l);
    }
    ray_release(prev);
    ray_release(x);
    return r;
}

ray_t* q_adverb_each(ray_t* fv, const q_op_t* frow, ray_t** args, int64_t n) {
    return map_zip(fv, frow, args, n, ~(uint64_t)0);
}

ray_t* q_adverb_apply(int adv, ray_t* fv, const q_op_t* frow,
                           ray_t** args, int64_t n) {
    if (!fv) return q_err(QE_TYPE);
    /* an elided argument projects the DERIVED value, not the underlying one:
     * `2*'` is Each on a projection of `*`, and only the empty case tells them
     * apart (`type (2*')til 0` is 0h where `type (2*)til 0` is 7h) */
    for (int64_t i = 0; i < n; i++) {
        if (args[i]) continue;
        ray_t* d = q_eval_apply_deriv_new(adv, fv, frow);
        if (RAY_IS_ERR(d)) return d;
        ray_t* p = q_eval_apply_proj_new(d, NULL, args, n, n);
        ray_release(d);
        return p;
    }
    if (adv == 1 || adv == 2) return acc_apply(fv, frow, args, n, adv == 2);
    if (adv == 0) {                                        /* `'` each */
        if (q_type_is_int_vec(fv)) return case_apply(fv, args, n);
        return q_adverb_each(fv, frow, args, n);
    }
    if (adv == 3) {                                        /* `':` */
        /* a rank-1 value makes `':` Each Parallel, a rank-2 one Each Prior (ref/maps.md); the parallel items run on
         * this thread under the secondary mark */
        if (n == 1 && q_eval_apply_rank(fv) == 1) {
            int was = q_env_secondary_enter(args[0]);
            ray_t* r = map_zip(fv, frow, args, 1, 1);
            if (was >= 0) q_env_secondary_set(was);
            return r;
        }
        if (n == 1) return prior_each(fv, frow, NULL, args[0]);
        if (n == 2) return prior_each(fv, frow, args[0], args[1]);
        return q_err(QE_RANK);
    }
    if (adv == 4 && n == 2) return map_zip(fv, frow, args, 2, 2);   /* /: right */
    if (adv == 5 && n == 2) {                                     /* \: left  */
        /* `t,\:kt` IS `t lj kt` (basics/joins.md:48; ref/lj.md:102) */
        if (frow && !strcmp(frow->name, ",") && q_type_is_table(args[0]) && q_type_is_keyed(args[1]))
            return q_lj_wrap(args[0], args[1]);
        return map_zip(fv, frow, args, 2, 1);
    }
    return q_err(QE_NYI);                    /* the vs/sv unary forms: later */
}

/* keyword-HOF row (each/peach/over/scan/prior): adverb_hof -> adv id */
int q_adverb_hof_id(const char* hof) {
    if (strcmp(hof, "map") == 0 || strcmp(hof, "parallel") == 0) return 0;
    if (strcmp(hof, "fold") == 0)  return 1;
    if (strcmp(hof, "scan") == 0)  return 2;
    if (strcmp(hof, "prior") == 0) return 3;
    return -1;
}
