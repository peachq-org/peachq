// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* q_eval_apply — the apply module, THE one dispatch home (see q_eval.h).
 * Owns valence/rank, projections, composition, RAY_QFN carriers, the L1-L4
 * family lifts (manifest family column), kernel invocation and result
 * construction; the native adverb/accumulator engine it dispatches into lives
 * in q_adverb.c (shared seam: q_eval_internal.h).  The atomic vector maps are
 * transcribed from the carve-eval quarry (base eval.c atomic_map_*): kept
 * empty-input probe, typed-output probe, int-width promotion,
 * boxed fallback, error-trim.  Kernel-library extraction of the base
 * atomic_map internals is pending; this q-side copy is the recorded choice.
 * Refcount contract: args borrowed, results owned; born rc=1, append
 * retains, release local. */
#define _POSIX_C_SOURCE 200809L

#include "qlang/q_count.h"
#include "qlang/eval/q_eval.h"
#include "qlang/q_ctx.h"          /* q_ctx_callback_begin — a callback's entry: no stale SIGINT, Ctrl-C live */
#include "qlang/eval/q_profile.h"
#include "qlang/eval/q_dbg.h"  /* frame list + the error seams (basics/debug.md) */
#include "qlang/q_prim.h"
#include "qlang/q_builtins.h"  /* q_dotq_s_fn (a deferred table reaching `.Q.s`); q_builtins_type_num */
#include "qlang/parse/q_parse.h"  /* q_parse_lang_tree — the char-atom language arm */
#include "qlang/eval/q_eval_internal.h"
#include "qlang/eval/q_pattern.h"
#include "qlang/eval/q_view.h"     /* view carriers apply as their value */
#include "qlang/eval/q_funsql.h"  /* the `?`/`!` matrix entry points (fnv_matrix_value) */
#include "qlang/base/q_err.h"
#include <ctype.h>            /* isalpha — the char-atom language arm */
#include "qlang/q_ops.h"
#include "qlang/q_registry.h"
#include "qlang/base/q_type.h"     /* q_type_is_keyed — the type axis home */
#include "qlang/io/q_handles.h"
#include "qlang/io/q_io.h"     /* q_io_set, q_io_set_dir — `:` on a file target */
#include "qlang/io/q_kapi.h"   /* q_kapi_invoke — the 112h (`2:`-loaded) arm */
#include "qlang/io/q_provider.h"  /* q_provider_carrier_is — a bound table is given to no kernel */
#include "qlang/io/q_splay.h"  /* q_splay_fault_pending; a mapped global refuses by-name amends */
#include "qlang/net/q_wire.h"      /* q_wire_keyword_lambda — a keyword builtin's kdb type */
#include "qlang/net/q_wirefile.h"  /* q_wirefile_append, q_wirefile_amend — amend on a file */
#include "qlang/ops/q_bang.h"
#include "qlang/ops/q_dollar.h"
#include "qlang/ops/q_index.h"
#include "qlang/ops/q_vecop.h"  /* the typed elementwise path the two maps probe first */
#include "qlang/q_env.h"
#include "lang/eval.h"
#include "lang/internal.h"   /* call_lambda — bare engine-lambda application */
#include "table/sym.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ===== RAY_QFN carriers ================================================== */

/* kind lives in aux[0] — the i64 union slot IS len for the slot count */
static ray_t* car_new(q_car_kind_t kind, int64_t nslots) {
    ray_t* c = ray_alloc((size_t)nslots * sizeof(ray_t*));
    if (!c) return q_err(QE_OOM);
    c->type = RAY_QFN;
    c->attrs = 0;
    c->len = nslots;
    c->aux[0] = (uint8_t)kind;
    memset(ray_data(c), 0, (size_t)nslots * sizeof(ray_t*));
    return c;
}

q_car_kind_t q_eval_apply_carrier_kind(const ray_t* v) {
    return (v && v->type == RAY_QFN) ? (q_car_kind_t)v->aux[0] : Q_EVAL_CAR_NONE;
}

static ray_t** car_slots(ray_t* c) { return (ray_t**)ray_data(c); }

/* a built carrier's facts are written here */
static ray_t* car_done(ray_t* c) {
    if (!RAY_IS_ERR(c)) q_eval_apply_facts_stamp(c);
    return c;
}

/* a structure built once is applied many times, so its registry twin is found here rather than per call */
static ray_t* car_intern(ray_t* c) {
    c = car_done(c);
    ray_t* k = RAY_IS_ERR(c) ? NULL : q_registry_intern_carrier(c, c->aux[0], car_slots(c)[0]);
    if (!k) return c;
    ray_release(c);
    ray_retain(k);
    return k;
}

/* manifest rows are static-storage; boxed as an i64 atom slot */
static ray_t* row_box(const q_op_t* row) {
    return row ? ray_i64((int64_t)(uintptr_t)row) : NULL;
}

static const q_op_t* row_unbox(ray_t* slot) {
    return slot ? (const q_op_t*)(uintptr_t)slot->i64 : NULL;
}

/* store a freshly built child into slot i; on a NULL/error child, unwind
 * the carrier and hand back one owned error (errors must not sit in slots:
 * the heap release walk skips them, which would leak) */
static ray_t* car_put(ray_t* c, int64_t i, ray_t* child) {
    if (child && !RAY_IS_ERR(child)) { car_slots(c)[i] = child; return c; }
    ray_release(c);
    if (child) return child;
    return q_err(QE_OOM);
}

/* lambda carrier: [params symvec, body list, src string, defining `\d` context,
 * n name charv, f file sym, l line
 * i64, locals symvec (q_eval_lambda_locals, params excluded), caret table i64vec
 * (the parser's node -> head-token offset pairs, NULL when none), slot patterns list (the pattern tree of a slot
 * that is more than a name, the generic null on a plain slot; NULL when every slot is plain), boot mark (non-NULL:
 * parsed by the always-on bootstrap), statement spans, the frame's name -> slot table (q_env_frame_slots_new)] — 4..6 are the
 * ref/value.md provenance slots, NULL until stamped: f/l by the parser
 * (q_eval_apply_lambda_origin), n by the first global assignment
 * (q_eval_apply_lambda_name).
 * The context is captured HERE, at parse time, because a lambda's unqualified
 * globals belong to the namespace it was written in, not the one it is called
 * from (ref/value.md: the globals list of `.test.f` reads `` `test`d`e ``).
 * NULL slot = root. */
enum { LAM_NAME = 4, LAM_FILE = 5, LAM_LINE = 6, LAM_LOCALS = 7, LAM_POS = 8, LAM_PATS = 9, LAM_BOOT = 10, LAM_SPANS = 11, LAM_SLOT_TABLE = 12, LAM_SLOTS = 13 };

typedef struct { ray_t *params, *locals; } lam_names_t;

/* a slot pattern's names are locals, but for the one its own slot is known by (`a:`j`) */
static void lam_local_add(int64_t sym, void* ctx) {
    lam_names_t* s = ctx;
    if (!s->locals || RAY_IS_ERR(s->locals) || q_eval_symvec_has(s->locals, sym) || q_eval_symvec_has(s->params, sym)) return;
    s->locals = ray_vec_append(s->locals, &sym);
}

ray_t* q_eval_apply_lambda_new(ray_t* params, ray_t** body, int64_t nbody,
                               ray_t* src, ray_t* pats, ray_t* pos, ray_t* spans) {
    ray_t* b = ray_list_new(nbody > 0 ? nbody : 1);
    for (int64_t i = 0; i < nbody; i++)
        b = ray_list_append(b, body[i]);
    if (!b || RAY_IS_ERR(b)) return b ? b : q_err(QE_OOM);
    ray_t* c = car_new(Q_EVAL_CAR_LAMBDA, LAM_SLOTS);
    if (RAY_IS_ERR(c)) { ray_release(b); return c; }
    ray_t** s = car_slots(c);
    if (params) ray_retain(params);
    s[0] = params;
    s[1] = b;
    if (src) ray_retain(src);
    s[2] = src;
    if (pos) {
        ray_retain(pos);
        s[LAM_POS] = pos;
    }
    if (spans) {
        ray_retain(spans);
        s[LAM_SPANS] = spans;
    }
    if (pats) {
        ray_retain(pats);
        s[LAM_PATS] = pats;
    }
    int64_t ctx = q_env_scope_ctx();
    if (ctx) c = car_put(c, 3, ray_sym(ctx));
    if (RAY_IS_ERR(c)) return c;
    lam_names_t names = { params, q_eval_lambda_locals(params, b) };
    for (int64_t i = 0, n = pats ? q_count(pats) : 0; i < n; i++)
        q_pattern_names(ray_list_get(pats, i), lam_local_add, &names);
    c = car_put(c, LAM_LOCALS, names.locals);
    return car_done(RAY_IS_ERR(c) ? c : car_put(c, LAM_SLOT_TABLE, q_env_frame_slots_new(params, names.locals)));
}

static void owned_drop(ray_t* x) {
    if (!x) return;
    if (RAY_IS_ERR(x)) ray_error_free(x); else ray_release(x);
}

static void lam_stamp(ray_t* v, const char* name, int64_t nn) {
    ray_t** s = car_slots(v);
    if (s[LAM_NAME]) return;                    /* the FIRST assignment wins */
    ray_t* nm = ray_charv(name, nn);
    if (!nm || RAY_IS_ERR(nm)) { owned_drop(nm); return; }
    s[LAM_NAME] = nm;
}

/* inner lambdas take the ENCLOSING function's name + "@", one more per
 * nesting level (basics/debug.md, ref/value.md `n`) */
static void lam_stamp_inner(ray_t* node, const char* name, int64_t nn) {
    if (!node) return;
    if (q_eval_apply_carrier_kind(node) == Q_EVAL_CAR_LAMBDA) {
        char* nm = (char*)ray_alloc_raw((size_t)nn + 1);
        if (!nm) return;
        memcpy(nm, name, (size_t)nn);
        nm[nn] = '@';
        lam_stamp(node, nm, nn + 1);
        lam_stamp_inner(car_slots(node)[1], nm, nn + 1);
        ray_free_raw(nm);
        return;
    }
    if (node->type != RAY_LIST) return;
    ray_t** e = (ray_t**)ray_data(node);
    for (int64_t i = 0, k = q_count(node); i < k; i++)
        lam_stamp_inner(e[i], name, nn);
}

void q_eval_apply_lambda_name(ray_t* v, const char* name, int64_t nn) {
    if (q_eval_apply_carrier_kind(v) != Q_EVAL_CAR_LAMBDA ||
        car_slots(v)[LAM_NAME] || nn <= 0)
        return;
    lam_stamp(v, name, nn);
    lam_stamp_inner(car_slots(v)[1], name, nn);
}

void q_eval_apply_lambda_origin(ray_t* v, int64_t file_sym, int64_t line) {
    if (q_eval_apply_carrier_kind(v) != Q_EVAL_CAR_LAMBDA || !file_sym) return;
    ray_t** s = car_slots(v);
    if (s[LAM_FILE]) return;
    ray_t* f = ray_sym(file_sym);
    ray_t* l = ray_i64(line);
    if (!f || RAY_IS_ERR(f) || !l || RAY_IS_ERR(l)) { owned_drop(f); owned_drop(l); return; }
    s[LAM_FILE] = f;
    s[LAM_LINE] = l;
}

ray_t* q_eval_apply_lambda_pos(ray_t* v) {
    return q_eval_apply_carrier_kind(v) == Q_EVAL_CAR_LAMBDA ? car_slots(v)[LAM_POS] : NULL;
}

void q_eval_apply_lambda_span(ray_t* v, int64_t index, int64_t* col, int64_t* start, int64_t* end) {
    if (q_eval_apply_carrier_kind(v) != Q_EVAL_CAR_LAMBDA) return;
    ray_t* spans = car_slots(v)[LAM_SPANS];
    if (!spans || index < 0 || index >= (q_count(spans) - 1) / 2) return;
    const int64_t* offsets = ray_data(spans);
    *col = offsets[0];
    *start = offsets[2 * index + 1];
    *end = offsets[2 * index + 2];
}

void q_eval_apply_lambda_boot(ray_t* v) {
    if (q_eval_apply_carrier_kind(v) == Q_EVAL_CAR_LAMBDA && !car_slots(v)[LAM_BOOT]) car_slots(v)[LAM_BOOT] = ray_i64(1);
}

int q_eval_apply_lambda_is_boot(ray_t* v) {
    return q_eval_apply_carrier_kind(v) == Q_EVAL_CAR_LAMBDA && car_slots(v)[LAM_BOOT];
}

int q_eval_apply_lambda_prov(ray_t* v, ray_t** name, int64_t* file_sym,
                             int64_t* line) {
    if (q_eval_apply_carrier_kind(v) != Q_EVAL_CAR_LAMBDA) return 0;
    ray_t** s = car_slots(v);
    if (name)     *name     = s[LAM_NAME];
    if (file_sym) *file_sym = s[LAM_FILE] ? s[LAM_FILE]->i64 : 0;
    if (line)     *line     = s[LAM_LINE] ? s[LAM_LINE]->i64 : -1;
    return 1;
}

/* deriv carrier: [F, F-row box, adv atom] */
ray_t* q_eval_apply_deriv_new(int adv, ray_t* fv, const q_op_t* frow) {
    ray_t* c = car_new(Q_EVAL_CAR_DERIV, 3);
    if (RAY_IS_ERR(c)) return c;
    if (fv) ray_retain(fv);
    car_slots(c)[0] = fv;
    if (frow) {
        c = car_put(c, 1, row_box(frow));
        if (RAY_IS_ERR(c)) return c;
    }
    return car_intern(car_put(c, 2, ray_i64(adv)));
}

/* kfn carrier: [fn ptr boxed i64, rank i64, lib sym, symbol sym] — a `2:`-loaded C function */
enum { KFN_PTR = 0, KFN_RANK = 1, KFN_LIB = 2, KFN_SYM = 3, KFN_SLOTS = 4 };

ray_t* q_eval_apply_kfn_new(void* fn, int64_t rank, int64_t lib_sym, int64_t sym) {
    ray_t* c = car_new(Q_EVAL_CAR_KFN, KFN_SLOTS);
    if (RAY_IS_ERR(c)) return c;
    c = car_put(c, KFN_PTR, ray_i64((int64_t)(uintptr_t)fn));
    if (RAY_IS_ERR(c)) return c;
    c = car_put(c, KFN_RANK, ray_i64(rank));
    if (RAY_IS_ERR(c)) return c;
    c = car_put(c, KFN_LIB, ray_sym(lib_sym));
    if (RAY_IS_ERR(c)) return c;
    return car_done(car_put(c, KFN_SYM, ray_sym(sym)));
}

int q_eval_apply_kfn_parts(ray_t* v, void** fn, int64_t* rank, int64_t* lib_sym, int64_t* sym) {
    if (q_eval_apply_carrier_kind(v) != Q_EVAL_CAR_KFN) return 0;
    ray_t** s = car_slots(v);
    if (fn)      *fn      = (void*)(uintptr_t)s[KFN_PTR]->i64;
    if (rank)    *rank    = s[KFN_RANK]->i64;
    if (lib_sym) *lib_sym = s[KFN_LIB]->i64;
    if (sym)     *sym     = s[KFN_SYM]->i64;
    return 1;
}

/* foreign carrier: [opaque pointer boxed i64] — an extension's 112h object.  The pointer is BOXED
 * because the heap's RAY_QFN release walk reads every slot as a ray_t*. */
ray_t* q_eval_apply_foreign_new(void* obj) {
    ray_t* c = car_new(Q_EVAL_CAR_FOREIGN, 1);
    if (RAY_IS_ERR(c)) return c;
    return car_done(car_put(c, 0, ray_i64((int64_t)(uintptr_t)obj)));
}

int q_eval_apply_foreign_parts(ray_t* v, void** obj) {
    if (q_eval_apply_carrier_kind(v) != Q_EVAL_CAR_FOREIGN) return 0;
    /* the finalizer reaches a carrier car_put is UNWINDING, whose slot is still C-NULL */
    ray_t* slot = car_slots(v)[0];
    if (!slot) return 0;
    if (obj) *obj = (void*)(uintptr_t)slot->i64;
    return 1;
}

/* iterator carrier: [adv atom] — the operand-less iterator value (103h) */
ray_t* q_eval_apply_iter_new(int adv) {
    ray_t* c = car_new(Q_EVAL_CAR_ITER, 1);
    if (RAY_IS_ERR(c)) return c;
    return car_done(car_put(c, 0, ray_i64(adv)));
}

int q_eval_apply_iter_id(ray_t* v) {
    return q_eval_apply_carrier_kind(v) == Q_EVAL_CAR_ITER
               ? (int)car_slots(v)[0]->i64 : -1;
}

/* an open slot: a written hole or unwritten padding */
static int slot_open(ray_t* s) { return !s || Q_IS_HOLE(s); }

/* projection carrier: [fv, fv-row box, slot0..slotR-1].  args[0..n) are the WRITTEN slots — a C NULL there is
 * an elision and is stored as the hole VALUE (kx's 101h 0xff, which `value` and the wire read back); the slots
 * from n to the rank are unwritten padding (`+[2]` reads out as (+;2)) and stay C NULL.  Whatever the head, a
 * written hole is kept: kdb writes `+[1;]` as three items (Pulse's c.java witness) as it keeps `{x+y}[1;]`'s
 * (owner 2026-09-30), and a paren literal's written slots ARE its rank (`(value(1;))2` is the hole, q2b.q:6). */
ray_t* q_eval_apply_proj_new(ray_t* fv, const q_op_t* row, ray_t** args,
                             int64_t n, int64_t rank) {
    int64_t slots = rank > n ? rank : n;
    ray_t* c = car_new(Q_EVAL_CAR_PROJ, slots + 2);
    if (RAY_IS_ERR(c)) return c;
    ray_t** s = car_slots(c);
    if (fv) ray_retain(fv);
    s[0] = fv;
    if (row) {
        c = car_put(c, 1, row_box(row));
        if (RAY_IS_ERR(c)) return c;
        s = car_slots(c);
    }
    for (int64_t i = 0; i < n; i++) {
        if (args[i]) ray_retain(args[i]);
        s[2 + i] = args[i] ? args[i] : Q_HOLE_OBJ;
    }
    return car_intern(c);
}

/* view carrier: [body tree, deps symvec, text charv, cached|NULL, its debug frame|NULL]; the
 * pending/in-recalc flags live in aux[1], owned by q_view.c */
ray_t* q_eval_apply_view_new(ray_t* body, ray_t* deps, ray_t* text) {
    ray_t* c = car_new(Q_EVAL_CAR_VIEW, 5);
    if (RAY_IS_ERR(c)) return c;
    c->aux[1] = 0;
    ray_retain(body); car_slots(c)[0] = body;
    ray_retain(deps); car_slots(c)[1] = deps;
    ray_retain(text); car_slots(c)[2] = text;
    return car_done(c);
}

ray_t** q_eval_apply_view_slots(ray_t* v) {
    return q_eval_apply_carrier_kind(v) == Q_EVAL_CAR_VIEW
               ? car_slots(v) : NULL;
}

/* composition carrier (ref/apply.md Composition): [u, g] — u applied to g's result */
static ray_t* comp_new(ray_t* u, ray_t* g) {
    ray_t* c = car_new(Q_EVAL_CAR_COMP, 2);
    if (RAY_IS_ERR(c)) return c;
    ray_retain(u);
    car_slots(c)[0] = u;
    ray_retain(g);
    car_slots(c)[1] = g;
    return car_intern(c);
}

/* ===== small helpers ===================================================== */

int q_eval_apply_is_fnval(ray_t* v) {
    return v && (v->type == RAY_UNARY || v->type == RAY_BINARY ||
                 v->type == RAY_VARY);
}

static int is_coll(ray_t* v) {
    return v && !RAY_IS_ERR(v) && (v->type == RAY_LIST || ray_is_vec(v)) &&
           v->type != RAY_STR;
}

static int is_container(ray_t* v) {
    return v && (v->type == RAY_DICT || v->type == RAY_TABLE);
}

/* the FNV overload matrices (`?` `!` `@` `.`): QR_FNV-recipe VARY values
 * (FNV = fn-at-vary-arity, not the hash) whose classic reading is the DYAD —
 * they project below rank 2 and fold/scan as dyads */
int q_eval_apply_fnv_matrix_row(const struct q_op* r) {
    return r && r->dyad.kind == QK_FN && r->dyad.arity == 0;
}

/* value-side twin, by entry-point identity — O(1) where a registry row_of
 * scan on every monadic VARY apply (enlist!) would tax the hot path */
static int fnv_matrix_value(const ray_t* fv) {
    uintptr_t f = (uintptr_t)fv->i64;
    return f == (uintptr_t)q_funsql_ques_wrap ||
           f == (uintptr_t)q_funsql_bang_wrap ||
           f == (uintptr_t)q_eval_at_wrap ||
           f == (uintptr_t)q_eval_dot_wrap;
}

ray_t* q_eval_apply_collapse(ray_t* l) {          /* consumes l, returns owned */
    ray_t* c = q_list_collapse(l);
    ray_release(l);
    return c;
}

/* THE force home (materialization phase 1): the ONLY site that turns a lazy
 * DAG handle into a concrete value (ray_lazy_materialize CONSUMES its input and
 * is a no-op on a concrete value).  Errors/NULL pass through. */
ray_t* q_eval_apply_concrete(ray_t* r) {
    if (r && ray_is_lazy(r)) return ray_lazy_materialize(r);
    return r;
}

#ifdef DEBUG
void q_eval_apply_assert_concrete(ray_t* v) {
    assert(!ray_is_lazy(v));
}
#endif

/* ===== result construction (carve-eval quarry: internal.h trims) ========= */

static int64_t qe_elem_i64(ray_t* e) {
    if (e->type == -RAY_I64 || RAY_IS_TEMPORAL64(-e->type) ||
        RAY_IS_TEMPORAL32(-e->type) || e->type == -RAY_SYM) return e->i64;
    if (e->type == -RAY_I32) return (int64_t)e->i32;
    if (e->type == -RAY_I16) return (int64_t)e->i16;
    if (ray_is_bytelike(-e->type)) return (int64_t)e->u8;
    if (e->type == -RAY_F64 || RAY_IS_TEMPORALF(-e->type)) return (int64_t)e->f64;
    return e->i64;
}

int q_eval_apply_store_elem(ray_t* vec, int64_t i, ray_t* e) {
    if (vec->type == RAY_GUID) {     /* a foreign null, or a view ray_cow kept shared, goes to the caller's splice */
        if (e->type != -RAY_GUID || (vec->attrs & (RAY_ATTR_SLICE | RAY_ATTR_ARENA))) return -1;
        memcpy((uint8_t*)ray_data(vec) + i * 16, ray_guid_bytes(e), 16);
        if (RAY_ATOM_IS_NULL(e)) ray_vec_set_null(vec, i, true);
        return 0;
    }
    if (vec->type == RAY_CHARV) {
        ((uint8_t*)ray_data(vec))[i] =
            RAY_ATOM_IS_NULL(e) ? 0x20 : (uint8_t)qe_elem_i64(e);
        return 0;
    }
    if (RAY_ATOM_IS_NULL(e)) {
        switch (vec->type) {
            case RAY_F64: RAY_TEMPORALF_CASES:
                ((double*)ray_data(vec))[i] = NULL_F64; break;
            case RAY_F32:
                ((float*)ray_data(vec))[i] = NULL_F32; break;
            case RAY_I64: RAY_TEMPORAL64_CASES:
                ((int64_t*)ray_data(vec))[i] = NULL_I64; break;
            case RAY_I32: case RAY_DATE: case RAY_TIME: case RAY_MONTH:
            case RAY_MINUTE: case RAY_SECOND:
                ((int32_t*)ray_data(vec))[i] = NULL_I32; break;
            case RAY_I16:
                ((int16_t*)ray_data(vec))[i] = NULL_I16; break;
            case RAY_BOOL:
                ((bool*)ray_data(vec))[i] = false; break;
            case RAY_BYTE_ONLY:
                ((uint8_t*)ray_data(vec))[i] = 0; break;
            default: return -1;
        }
        ray_vec_set_null(vec, i, true);
        return 0;
    }
    switch (vec->type) {
        case RAY_I64: RAY_TEMPORAL64_CASES:
            ((int64_t*)ray_data(vec))[i] = qe_elem_i64(e); return 0;
        case RAY_F64:
            ((double*)ray_data(vec))[i] =
                (e->type == -RAY_F64) ? e->f64 : (double)qe_elem_i64(e); return 0;
        case RAY_F32:                                /* a real atom holds its value in the f64 slot */
            ((float*)ray_data(vec))[i] = (float)((e->type == -RAY_F64 || e->type == -RAY_F32)
                                                     ? e->f64 : (double)qe_elem_i64(e)); return 0;
        case RAY_DATETIME:
            ((double*)ray_data(vec))[i] =
                (e->type == -RAY_F64 || e->type == -RAY_DATETIME)
                    ? e->f64 : (double)qe_elem_i64(e); return 0;
        case RAY_I32: case RAY_DATE: case RAY_TIME: case RAY_MONTH:
        case RAY_MINUTE: case RAY_SECOND:
            ((int32_t*)ray_data(vec))[i] = (int32_t)qe_elem_i64(e); return 0;
        case RAY_I16:
            ((int16_t*)ray_data(vec))[i] = (int16_t)qe_elem_i64(e); return 0;
        case RAY_BOOL:
            ((bool*)ray_data(vec))[i] = e->b8; return 0;
        case RAY_BYTE_ONLY:
            ((uint8_t*)ray_data(vec))[i] = (uint8_t)qe_elem_i64(e); return 0;
        case RAY_SYM:                                /* the atom's id is the RUNTIME domain's: only such a vector takes it */
            if (e->type != -RAY_SYM || ray_sym_vec_domain(vec) != ray_sym_runtime_domain() ||
                ray_sym_dict_width(e->i64 + 1) > (vec->attrs & RAY_SYM_W_MASK)) return -1;
            ray_write_sym(ray_data(vec), i, (uint64_t)e->i64, RAY_SYM, vec->attrs); return 0;
        default: return -1;
    }
}

int q_eval_apply_store_elem_ok(int8_t t) {
    return t == RAY_I64 || t == RAY_F64 || t == RAY_F32 || t == RAY_I32 || t == RAY_I16 ||
           t == RAY_BOOL || t == RAY_BYTE_ONLY || t == RAY_CHARV ||
           RAY_IS_TEMPORAL32(t) || RAY_IS_TEMPORAL64(t) || RAY_IS_TEMPORALF(t);
}

static int probe_ok(ray_t* a) { return a && !RAY_IS_ERR(a) && ray_is_atom(a); }

static void probe_drop(ray_t* a) {
    if (a && RAY_IS_ERR(a)) ray_error_free(a);
    else if (a) ray_release(a);
}

/* a typed argument's stand-in (the empty-input output-type probe, the mismatch check): it carries the
 * argument's OWN type, so the kernel takes its normal path for that type instead of answering for a
 * fabricated long.  It must be a ZERO, not a typed null: `neg` shortcuts a null
 * to itself ("a null has no sign", ref/neg.md) and would skip the b->i
 * promotion its domain/range table sets.  q_dollar_cast is the one conversion
 * home; the types it cannot reach from a long (sym, guid) have no zero but do
 * have a canonical empty VALUE, which is what ray_typed_null returns for them. */
static ray_t* probe_atom(ray_t* coll) {
    ray_t* z = ray_i64(0);
    if (!coll || !ray_is_vec(coll) || coll->type == RAY_STR) return z;
    ray_t* a = q_dollar_cast(coll->type, z);
    if (!probe_ok(a)) { probe_drop(a); a = ray_typed_null((int8_t)-coll->type); }
    if (probe_ok(a)) { ray_release(z); return a; }
    probe_drop(a);
    return z;
}

/* ===== atomic vector maps (carved from base atomic_map_unary/_binary) ==== */

static ray_t* atomic1(ray_unary_fn f, ray_t* x);
/* the manifest row travels down the L2 lift (as it does with an adverb
 * operand, #443): its spelling keys the dict pair's fill (q_ops_identity, QI_FILL) */
static ray_t* atomic2(ray_binary_fn f, const q_op_t* row, ray_t* x, ray_t* y);

/* Drops the caller's ref on e once r, the answer computed from it, is in hand.  A kernel that answers its argument
 * (`abs 0n`, `0|1`) has retained it, so e is released whatever r is; only an error e that rode out as r is kept. */
static void elem_drop(ray_t* e, ray_t* r) {
    if (!RAY_IS_ERR(e)) ray_release(e);
    else if (e != r) ray_error_free(e);
}

static ray_t* unary_elem(ray_unary_fn fn, ray_t* e) {
    if (RAY_IS_ERR(e)) return e;
    if (is_coll(e) || is_container(e) || q_enum_is(e)) return atomic1(fn, e);
    return fn(e);
}

static ray_t* unary_one(ray_t* e, void* fn) { return ((ray_unary_fn)(uintptr_t)fn)(e); }

/* The kernels of the atomic monads that answer for a symbol by its text alone: the symbol-domain law is taken for
 * these only, since an atomic monad may act per item (`~:` of a file symbol deletes it). */
static ray_unary_fn g_text_units[3];

/* Two lists of different lengths answer 'length, but these verbs refuse a bad argument first (IsItQ on
 * q 5.0.20260723): `-` a right argument `neg` refuses, and mod, div and xexp a typed vector their kernel refuses
 * beside both a long and a float zero. */
static ray_binary_fn g_sub, g_domain_first[3];
static ray_unary_fn g_neg;

void q_eval_apply_registry_ready(void) {
    static const char* const units[3] = { "string", "upper", "lower" };
    for (int i = 0; i < 3; i++) {
        ray_t* v = q_registry_row_value(q_ops_find(units[i], (int)strlen(units[i])), Q_MONADIC);
        g_text_units[i] = v && v->type == RAY_UNARY ? (ray_unary_fn)(uintptr_t)v->i64 : NULL;
    }
    static const char* const firsts[3] = { "mod", "div", "xexp" };
    for (int i = 0; i < 3; i++) {
        ray_t* v = q_registry_row_value(q_ops_find(firsts[i], (int)strlen(firsts[i])), Q_DYADIC);
        g_domain_first[i] = v && v->type == RAY_BINARY ? (ray_binary_fn)(uintptr_t)v->i64 : NULL;
    }
    const q_op_t* minus = q_ops_find("-", 1);
    ray_t* d = q_registry_row_value(minus, Q_DYADIC);
    ray_t* m = q_registry_row_value(minus, Q_MONADIC);
    g_sub = d && d->type == RAY_BINARY ? (ray_binary_fn)(uintptr_t)d->i64 : NULL;
    g_neg = m && m->type == RAY_UNARY ? (ray_unary_fn)(uintptr_t)m->i64 : NULL;
}

/* the symbol-domain law at the atomic lift; NULL = not taken */
static ray_t* map_unary_per_sym(ray_unary_fn fn, ray_t* arg) {
    int unit = fn == g_text_units[0] || fn == g_text_units[1] || fn == g_text_units[2];
    ray_t* r = unit ? q_str_sym_domain_map(arg, unary_one, (void*)(uintptr_t)fn) : NULL;
    return !r || RAY_IS_ERR(r) ? r : q_eval_apply_collapse(r);
}

static ray_t* map_unary(ray_unary_fn fn, ray_t* arg) {
    ray_t* fast = q_vecop_unary(fn, arg);
    if (!fast) fast = map_unary_per_sym(fn, arg);
    if (fast) return fast;
    int64_t len = q_count(arg);
    int is_boxed = (arg->type == RAY_LIST);

    if (len == 0) {
        /* An empty's type is carried by its container, not derived from elements it has none of: the probe
         * below reads a TYPED empty's type off a stand-in, but the untyped () has no type to read, and a probe
         * that accepts a fabricated long manufactures one — `neg ()` is () (basics/atomic.md:75). */
        if (arg->type == RAY_LIST) return ray_list_new(0);
        ray_t* z = probe_atom(arg);
        ray_t* probe = (z && !RAY_IS_ERR(z)) ? fn(z) : NULL;
        if (z) ray_release(z);
        /* the verb's domain admits a type whatever the count: type before length */
        if (probe && RAY_IS_ERR(probe)) return probe;
        if (probe && probe->type < 0) {
            int8_t t = (int8_t)(-probe->type);
            ray_release(probe);
            return ray_vec_new(t, 0);
        }
        /* A probe answering a LIST per element (`string `a` is ,"a") makes the
         * empty result the empty GENERAL list — no typed vector can hold lists,
         * so `type string `symbol$()` is 0h, not 7h (ref/string.md). */
        if (probe) {
            ray_release(probe);
            return ray_list_new(0);
        }
        return ray_vec_new(RAY_I64, 0);
    }

    ray_t* e0_in = q_index_elem_at(arg, 0);
    ray_t* e0 = unary_elem(fn, e0_in);
    elem_drop(e0_in, e0);
    if (RAY_IS_ERR(e0)) return e0;

    int8_t out_type = (int8_t)(-e0->type);
    if (!is_boxed && ray_is_atom(e0) && q_eval_apply_store_elem_ok(out_type)) {
        ray_t* vec = ray_vec_new(out_type, len);
        if (RAY_IS_ERR(vec)) { ray_release(e0); return vec; }
        vec->len = len;
        q_eval_apply_store_elem(vec, 0, e0);
        ray_release(e0);
        for (int64_t i = 1; i < len; i++) {
            ray_t* stop = (i & 0xFFF) == 0 && q_eval_interrupt_take() ? q_dbg_stop() : NULL;
            if (stop) { ray_release(vec); return stop; }
            ray_t* e = q_index_elem_at(arg, i);
            ray_t* r = RAY_IS_ERR(e) ? e : fn(e);
            elem_drop(e, r);
            if (RAY_IS_ERR(r)) { ray_release(vec); return r; }
            if (q_eval_apply_store_elem(vec, i, r) != 0) {
                ray_release(r); ray_release(vec);
                return q_err(QE_TYPE);
            }
            ray_release(r);
        }
        return vec;
    }

    ray_t* out = ray_list_new(len);
    out = ray_list_append(out, e0);
    ray_release(e0);
    for (int64_t i = 1; i < len; i++) {
        ray_t* e = q_index_elem_at(arg, i);
        ray_t* r = unary_elem(fn, e);
        elem_drop(e, r);
        if (RAY_IS_ERR(r)) { ray_release(out); return r; }
        out = ray_list_append(out, r);
        ray_release(r);
    }
    return q_eval_apply_collapse(out);
}

static ray_t* map_binary(ray_binary_fn fn, const q_op_t* row, ray_t* l, ray_t* r);

static ray_t* binary_elem(ray_binary_fn fn, const q_op_t* row, ray_t* a, ray_t* b) {
    if (RAY_IS_ERR(a)) return a;
    if (RAY_IS_ERR(b)) return b;
    if (is_coll(a) || is_coll(b) || is_container(a) || is_container(b) || q_enum_is(a) || q_enum_is(b))
        return atomic2(fn, row, a, b);
    return map_binary(fn, row, a, b);
}

/* an answer kept only as its error: NULL = admitted */
static ray_t* step_err(ray_t* e) {
    if (RAY_IS_ERR(e)) return e;
    ray_release(e);
    return NULL;
}

/* a typed vector's stand-in refused by fn beside both a long and a float zero; NULL = admitted */
static ray_t* domain_step(ray_binary_fn fn, ray_t* v, int right) {
    ray_t* a = probe_atom(v);
    ray_t* e = NULL;
    for (int f = 0; f < 2; f++) {
        ray_t* z = f ? ray_f64(0) : ray_i64(0);
        if (e) ray_error_free(e);
        e = step_err(right ? fn(z, a) : fn(a, z));
        ray_release(z);
        if (!e) break;
    }
    ray_release(a);
    return e;
}

/* x-y is x+neg y: where no pair can speak (a length mismatch, an empty general list) neg's refusal of y is
 * the answer; NULL = admitted */
static ray_t* neg_step(ray_binary_fn fn, ray_t* r) {
    if (fn != g_sub) return NULL;
    ray_t* a = ray_is_vec(r) ? probe_atom(r) : r;
    ray_t* e = step_err(atomic1(g_neg, a));
    if (a != r) ray_release(a);
    return e;
}

/* the error two lists of different lengths answer: a refused argument, else 'length */
static ray_t* mismatch_err(ray_binary_fn fn, ray_t* l, ray_t* r) {
    ray_t* e = neg_step(fn, r);
    if (e) return e;
    if ((fn == g_domain_first[0] || fn == g_domain_first[1] || fn == g_domain_first[2]) &&
               l->type != RAY_LIST && r->type != RAY_LIST) {
        e = domain_step(fn, l, 0);
        if (!e) e = domain_step(fn, r, 1);
    }
    return e ? e : q_err(QE_LENGTH);
}

static ray_t* map_binary(ray_binary_fn fn, const q_op_t* row, ray_t* l, ray_t* r) {
    int lc = is_coll(l), rc = is_coll(r);
    if (lc && rc && q_count(l) != q_count(r)) return mismatch_err(fn, l, r);
    int8_t to_l = 0, to_r = 0;
    if (l->type != r->type && q_vecop_is_compare(fn)) {   /* only unlike types pair, and only under a comparison */
        int8_t lt = (int8_t)-q_type_elem_tag(l), rt = (int8_t)-q_type_elem_tag(r);
        if (q_type_cmp_refuses(lt, rt)) return q_err(QE_TYPE);
        to_l = q_type_cmp_as(lt, rt);
        to_r = to_l ? 0 : q_type_cmp_as(rt, lt);
    }
    if (to_l || to_r) {
        /* the date-bearing side is cast whole, never per element (basics/comparison.md:132) */
        ray_t* c = to_l ? q_dollar_cast(to_l, l) : q_dollar_cast(to_r, r);
        if (!c || RAY_IS_ERR(c)) return c ? c : q_err(QE_TYPE);
        ray_t* res = to_l ? map_binary(fn, row, c, r) : map_binary(fn, row, l, c);
        ray_release(c);
        return res;
    }
    if (!lc && !rc) return fn(l, r);
    ray_t* fast = q_vecop_binary(fn, l, r);
    if (fast) return fast;
    int64_t len = lc ? q_count(l) : q_count(r);

    if (len == 0) {
        /* the same carried-type law as map_unary: a generic () on either side is () (`2+()`, `\`ab+()`), once
         * the verb's unary step admits y (`()-\`ab` is 'type, IsItQ) */
        if ((lc && l->type == RAY_LIST) || (rc && r->type == RAY_LIST)) {
            ray_t* e = neg_step(fn, r);
            return e ? e : ray_list_new(0);
        }
        ray_t* la = lc ? probe_atom(l) : l;
        ray_t* ra = rc ? probe_atom(r) : r;
        ray_t* probe = (la && ra) ? fn(la, ra) : NULL;
        if (lc && la) ray_release(la);
        if (rc && ra) ray_release(ra);
        if (probe && RAY_IS_ERR(probe)) return probe;   /* type before length, as map_unary */
        if (probe && probe->type < 0) {
            int8_t t = (int8_t)(-probe->type);
            ray_release(probe);
            return ray_vec_new(t, 0);
        }
        if (probe) ray_release(probe);
        return ray_vec_new(RAY_I64, 0);
    }

    ray_t* a0 = lc ? q_index_elem_at(l, 0) : l;
    ray_t* b0 = rc ? q_index_elem_at(r, 0) : r;
    ray_t* e0 = binary_elem(fn, row, a0, b0);
    if (lc) elem_drop(a0, e0);
    if (rc) elem_drop(b0, e0);
    if (RAY_IS_ERR(e0)) return e0;

    int8_t out_type = (int8_t)(-e0->type);
    int force_boxed = (lc && l->type == RAY_LIST) || (rc && r->type == RAY_LIST);
    int e0_null = ray_is_atom(e0) && RAY_ATOM_IS_NULL(e0);
    int e0_bool = (e0->type == -RAY_BOOL);

    /* kept from the carve: integer width follows the wider vector operand */
    #define INTT(t) ((t)==RAY_I64||(t)==RAY_I32||(t)==RAY_I16||(t)==RAY_BYTE_ONLY)
    if (!e0_null && !e0_bool && INTT(out_type)) {
        int8_t w = out_type;
        if (lc && ray_is_vec(l) && INTT(l->type) && l->type > w) w = l->type;
        if (rc && ray_is_vec(r) && INTT(r->type) && r->type > w) w = r->type;
        if (!lc && ray_is_atom(l) && INTT((int8_t)-l->type) && (int8_t)-l->type > w) w = (int8_t)-l->type;
        if (!rc && ray_is_atom(r) && INTT((int8_t)-r->type) && (int8_t)-r->type > w) w = (int8_t)-r->type;
        out_type = w;
    }
    #undef INTT

    if (!force_boxed && ray_is_atom(e0) && q_eval_apply_store_elem_ok(out_type)) {
        ray_t* vec = ray_vec_new(out_type, len);
        if (RAY_IS_ERR(vec)) { ray_release(e0); return vec; }
        vec->len = len;
        q_eval_apply_store_elem(vec, 0, e0);
        ray_release(e0);
        for (int64_t i = 1; i < len; i++) {
            ray_t* stop = (i & 0xFFF) == 0 && q_eval_interrupt_take() ? q_dbg_stop() : NULL;
            if (stop) { ray_release(vec); return stop; }
            ray_t* a = lc ? q_index_elem_at(l, i) : l;
            ray_t* b = rc ? q_index_elem_at(r, i) : r;
            ray_t* e = (RAY_IS_ERR(a) || RAY_IS_ERR(b)) ? q_err(QE_TYPE)
                                                        : fn(a, b);
            if (lc) elem_drop(a, e);
            if (rc) elem_drop(b, e);
            if (RAY_IS_ERR(e)) { ray_release(vec); return e; }
            if (q_eval_apply_store_elem(vec, i, e) != 0) {
                ray_release(e); ray_release(vec);
                return q_err(QE_TYPE);
            }
            ray_release(e);
        }
        return vec;
    }

    ray_t* out = ray_list_new(len);
    out = ray_list_append(out, e0);
    ray_release(e0);
    for (int64_t i = 1; i < len; i++) {
        ray_t* a = lc ? q_index_elem_at(l, i) : l;
        ray_t* b = rc ? q_index_elem_at(r, i) : r;
        ray_t* e = binary_elem(fn, row, a, b);
        if (lc) elem_drop(a, e);
        if (rc) elem_drop(b, e);
        if (RAY_IS_ERR(e)) { ray_release(out); return e; }
        out = ray_list_append(out, e);
        ray_release(e);
    }
    return q_eval_apply_collapse(out);
}

/* ===== L1/L2 atomic lifts over containers ================================ */

/* the per-column walk lives in the table home (q_table_map_cols); these colfns
 * force each column at the container-append boundary (q_eval_apply_concrete). */
static ray_t* atomic1_col(void* ctx, ray_t* col) {
    return q_eval_apply_concrete(atomic1((ray_unary_fn)(uintptr_t)ctx, col));
}

static ray_t* atomic1(ray_unary_fn f, ray_t* x) {
    if (!x) return q_err(QE_TYPE);
    if (q_enum_is(x)) {                                    /* an atomic monad reads values: a text unit per symbol */
        ray_t* r = map_unary_per_sym(f, x);
        if (r) return r;
        ray_t* v = q_enum_decay(x);
        r = !v || RAY_IS_ERR(v) ? v : atomic1(f, v);
        if (v) elem_drop(v, r);
        return r ? r : q_err(QE_TYPE);
    }
    if (x->type == RAY_DICT) {
        ray_t* nv = atomic1(f, ray_dict_vals(x));
        if (RAY_IS_ERR(nv)) return nv;
        ray_t* k = ray_dict_keys(x);
        ray_retain(k);
        return ray_dict_new(k, nv);                        /* consumes both */
    }
    if (x->type == RAY_TABLE)
        return q_table_map_cols(atomic1_col, (void*)(uintptr_t)f, x);
    /* a named kdb irregularity (IsItQ 90_enumerated.q:412, owner 2026-12-09 Dzlyat): not of a symbol vector is 'type
     * at any depth, though not of each symbol item is hdel's 'nyi or a delete */
    if (x->type == RAY_SYM && q_vecop_is_not(f)) return q_err(QE_TYPE);
    if (is_coll(x)) return map_unary(f, x);
    return f(x);
}

/* `flip x` and `x,y` through the manifest value — the two primitives the container laws are spelled with */
static ray_t* apply_named(const char* name, ray_t** a, int64_t n) {
    const q_op_t* row = NULL;
    ray_t* fv = q_eval_apply_manifest_value(q_ops_find(name, (int)strlen(name)), n == 1 ? Q_MONADIC : Q_DYADIC, &row);
    return fv ? q_eval_apply(fv, row, a, n) : q_err(QE_TYPE);
}

static ray_t* flip_of(ray_t* x) { return apply_named("flip", &x, 1); }      /* ragged input 'length here */

/* x,y consuming both (an error on either side is the answer) */
static ray_t* join_owned(ray_t* x, ray_t* y) {
    ray_t* a[2] = { x, y };
    ray_t* r = !x || RAY_IS_ERR(x) ? x : !y || RAY_IS_ERR(y) ? y : apply_named(",", a, 2);
    if (x && r != x) ray_release(x);
    if (y && r != y) ray_release(y);
    return r ? r : q_err(QE_TYPE);
}

/* v at positions p[0..n) — one gather through the index home (a table value gathers rows); owned */
static ray_t* gather(ray_t* v, const int64_t* p, int64_t n) {
    ray_t* ix = ray_vec_new(RAY_I64, n > 0 ? n : 1);
    if (!ix || RAY_IS_ERR(ix)) return ix ? ix : q_err(QE_OOM);
    ix->len = n;
    memcpy(ray_data(ix), p, (size_t)n * sizeof(int64_t));
    ray_t* r = q_index_at(v, &ix, 1);
    ray_release(ix);
    return r;
}

/* The values of keys on one side only (g, consumed): a verb whose fill is null meets as many of the other side's
 * nulls (its values read past their end, so a table gives null rows of its own columns), another meets its fill
 * identity where it has one, else g is kept. */
static ray_t* dict_pair_unmatched(q_eval_zip_fn f, void* ctx, ray_t* id, int nulls, ray_t* other, ray_t* g,
                                  int g_left) {
    if (RAY_IS_ERR(g)) return g;
    ray_t* fill = id;
    if (nulls) {
        ray_t* ta[2] = { ray_i64(q_count(g)), ray_i64(q_count(other)) };
        ray_t* ix = apply_named("#", ta, 2);
        ray_release(ta[0]);
        ray_release(ta[1]);
        fill = RAY_IS_ERR(ix) ? ix : q_index_at(other, &ix, 1);
        if (!RAY_IS_ERR(ix)) ray_release(ix);
        if (RAY_IS_ERR(fill)) { ray_release(g); return fill; }
    }
    if (!fill) return g;
    ray_t* r = g_left ? f(ctx, g, fill) : f(ctx, fill, g);
    if (fill != id) elem_drop(fill, r);
    elem_drop(g, r);
    return r;
}

typedef struct { q_eval_zip_fn f; void* ctx; } swap_ctx;

static ray_t* swap_zip(void* vctx, ray_t* y, ray_t* x) { return ((swap_ctx*)vctx)->f(((swap_ctx*)vctx)->ctx, x, y); }

static ray_t* dict_pair(const q_op_t* row, ray_t* x, ray_t* y, q_eval_zip_fn f, void* ctx, int nulls);

/* keyed table d with the value columns only `other` has added as typed null columns, its own kept as they are:
 * `key[d]!value[d] uj 0#(cols[o] except cols value d)#o` for o the value of `other` (owned) */
static ray_t* cols_union(ray_t* d, ray_t* other) {
    ray_t* v = ray_dict_vals(d);
    ray_t* o = ray_dict_vals(other);
    ray_t* ca[2] = { q_cols_fn(o), q_cols_fn(v) };
    ray_t* miss = RAY_IS_ERR(ca[0]) ? ca[0] : RAY_IS_ERR(ca[1]) ? ca[1] : apply_named("except", ca, 2);
    for (int i = 0; i < 2; i++) if (ca[i] != miss && !RAY_IS_ERR(ca[i])) ray_release(ca[i]);
    if (RAY_IS_ERR(miss) || q_count(miss) == 0) {
        if (RAY_IS_ERR(miss)) return miss;
        ray_release(miss);
        ray_retain(d);
        return d;
    }
    ray_t* sa[2] = { miss, o };
    ray_t* sub = apply_named("#", sa, 2);
    ray_release(miss);
    if (RAY_IS_ERR(sub)) return sub;
    ray_t* zero = ray_i64(0);
    ray_t* ta[2] = { zero, sub };
    ray_t* empty = apply_named("#", ta, 2);
    ray_release(zero);
    ray_release(sub);
    if (RAY_IS_ERR(empty)) return empty;
    ray_t* ua[2] = { v, empty };
    ray_t* u = apply_named("uj", ua, 2);
    ray_release(empty);
    if (RAY_IS_ERR(u)) return u;
    ray_retain(ray_dict_keys(d));
    return ray_dict_new(ray_dict_keys(d), u);
}

/* THE dict-pair law (owner ruling 2026-09-23): the keys align through the index home's one Find
 * (q_index_dict_align) and the verb runs ONCE per aligned group — the shared keys' two gathers, an x-only group
 * against the row's fill identity where it has one (`d1-d2` is 0-y, ref/subtract.md) else kept, a y-only group
 * likewise else appended (ref/divide.md), a comparison's against the other side's nulls — then the x half goes back
 * to x's key order by one gather.  A flipping verb runs with y's keys first (x>y is y<x).  `f` sees
 * collections, so a keyed pair's gathered ROWS meet the table law inside it: a keyed table is a dict here. */
ray_t* q_eval_apply_dict_pair(const q_op_t* row, ray_t* x, ray_t* y, q_eval_zip_fn f, void* ctx) {
    int nulls = row && q_ops_fill_is_null(row->name);
    ray_t* cx = nulls && ray_dict_vals(x)->type == RAY_TABLE && ray_dict_vals(y)->type == RAY_TABLE
                    ? cols_union(x, y) : NULL;
    ray_t* cy = cx && !RAY_IS_ERR(cx) ? cols_union(y, x) : NULL;
    if (cx && RAY_IS_ERR(cx)) return cx;
    if (cy && RAY_IS_ERR(cy)) { ray_release(cx); return cy; }
    ray_t* ux = cx ? cx : x;
    ray_t* uy = cy ? cy : y;
    ray_t* r = row && q_ops_pair_flips(row->name) ? dict_pair(row, uy, ux, swap_zip, &(swap_ctx){ f, ctx }, nulls)
                                                   : dict_pair(row, ux, uy, f, ctx, nulls);
    if (cx) ray_release(cx);
    if (cy) ray_release(cy);
    return r;
}

static ray_t* dict_pair(const q_op_t* row, ray_t* x, ray_t* y, q_eval_zip_fn f, void* ctx, int nulls) {
    ray_t* xk = ray_dict_keys(x); ray_t* xv = ray_dict_vals(x);
    ray_t* yk = ray_dict_keys(y); ray_t* yv = ray_dict_vals(y);
    ray_t* al = q_index_dict_align(x, yk);
    if (!al || RAY_IS_ERR(al)) return al ? al : q_err(QE_TYPE);
    int64_t nx = q_count(xk), ny = q_count(yk), n = q_count(al), nh = 0, same = n == nx && ny == nx;
    const int64_t* iy = (const int64_t*)ray_data(al);
    for (int64_t r = 0; r < nx; r++) { nh += iy[r] < ny; same = same && iy[r] == r; }
    int64_t* s = (int64_t*)malloc((size_t)(3 * nx + 1) * sizeof(int64_t));
    if (!s) { ray_release(al); return q_err(QE_WSFULL); }
    int64_t *hx = s, *hy = s + nh, *xo = s + 2 * nh, *perm = s + nx + nh;
    for (int64_t r = 0, a = 0, b = 0; r < nx; r++)
        if (iy[r] < ny) { hx[a] = r; hy[a] = iy[r]; perm[r] = a++; }
        else            { xo[b] = r; perm[r] = nh + b++; }
    ray_t* id = row ? q_ops_identity(row->name, QI_FILL) : NULL;
    ray_t* part = NULL;
    if (same) part = f(ctx, xv, yv);                                  /* one key order: no gather at all */
    else if (nh > 0) {
        ray_t* gx = gather(xv, hx, nh);
        ray_t* gy = RAY_IS_ERR(gx) ? NULL : gather(yv, hy, nh);
        part = RAY_IS_ERR(gx) ? gx : RAY_IS_ERR(gy) ? gy : f(ctx, gx, gy);
        elem_drop(gx, part);
        if (gy) elem_drop(gy, part);
    }
    if (!same && nh < nx && (!part || !RAY_IS_ERR(part))) {
        ray_t* g = dict_pair_unmatched(f, ctx, id, nulls, yv, gather(xv, xo, nx - nh), 1);
        part = part ? join_owned(part, g) : g;
        if (nh > 0 && !RAY_IS_ERR(part)) { ray_t* o = gather(part, perm, nx); ray_release(part); part = o; }
    }
    if (n > nx && (!part || !RAY_IS_ERR(part))) {
        ray_t* g = dict_pair_unmatched(f, ctx, id, nulls, xv, gather(yv, iy + nx, n - nx), 0);
        part = part ? join_owned(part, g) : g;
    }
    ray_t* keys = xk;
    ray_retain(xk);
    if (n > nx && part && !RAY_IS_ERR(part)) keys = join_owned(xk, gather(yk, iy + nx, n - nx));
    free(s);
    ray_release(al);
    if (id) ray_release(id);
    if (!part || RAY_IS_ERR(part)) { ray_release(keys); return part ? part : q_err(QE_TYPE); }
    if (RAY_IS_ERR(keys)) { ray_release(part); return keys; }
    return ray_dict_new(keys, part);
}

typedef struct { ray_binary_fn f; const q_op_t* row; ray_t* other; int other_left; } a2ctx;

static ray_t* atomic2_col(void* vctx, ray_t* col) {
    a2ctx* c = (a2ctx*)vctx;
    return q_eval_apply_concrete(c->other_left ? atomic2(c->f, c->row, c->other, col)
                                   : atomic2(c->f, c->row, col, c->other));
}

static ray_t* atomic2_zip(void* vctx, ray_t* x, ray_t* y) {
    return binary_elem(((a2ctx*)vctx)->f, ((a2ctx*)vctx)->row, x, y);
}

/* two tables pair column by column: the dict-pair law over their column dicts, flipped back (`t+t`, owner ruling
 * 2026-09-23), without the comparisons' null fill and flip, which belong to keyed pairs; each side's dict is owned
 * here and released once the pair has answered */
static ray_t* table_pair(const q_op_t* row, ray_t* x, ray_t* y, q_eval_zip_fn f, void* ctx) {
    ray_t* cx = flip_of(x);
    ray_t* cy = RAY_IS_ERR(cx) ? NULL : flip_of(y);
    ray_t* r = RAY_IS_ERR(cx) ? cx : RAY_IS_ERR(cy) ? cy : dict_pair(row, cx, cy, f, ctx, 0);
    elem_drop(cx, r);
    if (cy) elem_drop(cy, r);
    return r;
}

static ray_t* atomic2(ray_binary_fn f, const q_op_t* row, ray_t* x, ray_t* y) {
    if (!x || !y) return q_err(QE_TYPE);
    if (q_enum_is(x) || q_enum_is(y)) {                    /* it reads values, unless it picks within one domain */
        int keep = q_vecop_picks(f) && q_enum_is(x) && q_enum_is(y) && q_enum_domain(x) == q_enum_domain(y);
        ray_t* m[2];
        ray_t* r = q_enum_meet(x, y, !keep, m);
        if (r) return r;
        r = atomic2(f, row, m[0], m[1]);
        ray_release(m[0]);
        ray_release(m[1]);
        return keep ? q_enum_stamp(r, q_enum_domain(x)) : r;
    }
    int xd = x->type == RAY_DICT, yd = y->type == RAY_DICT;
    a2ctx c = { f, row, NULL, 0 };
    if (xd && yd) return q_eval_apply_dict_pair(row, x, y, atomic2_zip, &c);
    if (xd || yd) {
        ray_t* d = xd ? x : y;
        ray_t* o = xd ? y : x;
        if (o->type == RAY_TABLE) return q_err(QE_NYI);
        ray_t* nv = xd ? atomic2(f, row, ray_dict_vals(d), o)
                       : atomic2(f, row, o, ray_dict_vals(d));
        if (RAY_IS_ERR(nv)) return nv;
        ray_t* k = ray_dict_keys(d);
        ray_retain(k);
        return ray_dict_new(k, nv);
    }
    int xt = x->type == RAY_TABLE, yt = y->type == RAY_TABLE;
    if (xt && yt) {
        ray_t* d = table_pair(row, x, y, atomic2_zip, &c);
        ray_t* t = RAY_IS_ERR(d) ? d : flip_of(d);
        elem_drop(d, t);
        return t;
    }
    if (xt || yt) {
        ray_t* t = xt ? x : y;
        ray_t* o = xt ? y : x;
        if (is_coll(o)) return q_err(QE_TYPE);            /* in a pair a table is no list of rows (owner 2026-09-23) */
        a2ctx ctx = { f, row, o, !xt };
        return q_table_map_cols(atomic2_col, &ctx, t);
    }
    return map_binary(f, row, x, y);
}

/* ===== L3 aggregate lift ================================================= */

/* a manifest row's registry value at one valence (borrowed) + its row */
ray_t* q_eval_apply_manifest_value(const q_op_t* r, q_valence_t v,
                                   const q_op_t** out) {
    ray_t* val = q_registry_row_value(r, v);
    if (out) *out = val ? r : NULL;
    return val;
}

/* `f each flip x` — literally: the 4.1t traverse-columns law (ref/dev.md,
 * ref/var.md), spelled with the same two primitives the docs spell it with; an
 * optional held LEFT makes it `l f' flip x` for the dyadic m-window verbs */
static ray_t* each_flip(ray_t* fv, const q_op_t* row, ray_t* l, ray_t* x) {
    ray_t* f = flip_of(x);
    if (!f || RAY_IS_ERR(f)) return f ? f : q_err(QE_TYPE);
    ray_t* a[2] = { l, f };
    ray_t* r = l ? q_adverb_apply(0 /* `'` each */, fv, row, a, 2)
                 : q_adverb_apply(0 /* `'` each */, fv, row, &f, 1);
    ray_release(f);
    return r;
}

/* whether a unary aggregate's rank-2 law takes x: one holding a nested item, and for a columns row every
 * general list — flip owns its shape, so `var ()` is `()` and a list of mixed atoms is 'rank (IsItQ) */
static int agg_rank2(const q_op_t* row, ray_t* x) {
    return row && row->nested &&
           (q_index_any_nested_item(x) || (row->nested == QNEST_COLUMNS && x->type == RAY_LIST));
}

/* THE rank-2 arm.  The fold group reduces the OUTER axis with its atomic dyad,
 * so null propagation is the DYAD's (basics/math.md "Aggregating nulls");
 * QNEST_MEAN scales that fold by the outer count (ref/avg.md). */
static ray_t* agg_nested(ray_t* fv, const q_op_t* row, ray_t* x) {
    if (row->nested == QNEST_COLUMNS) return each_flip(fv, row, NULL, x);
    const q_op_t* drow = NULL;
    ray_t* dv = q_eval_apply_manifest_value(q_ops_nested_dyad(row), Q_DYADIC, &drow);
    if (!dv) return q_err(QE_TYPE);
    int64_t n = q_count(x);
    ray_t* r = q_index_elem_at(x, 0);
    for (int64_t i = 1; i < n && r && !RAY_IS_ERR(r); i++) {
        ray_t* e = q_index_elem_at(x, i);
        ray_t* a[2] = { r, e };
        ray_t* t = q_eval_apply(dv, drow, a, 2);
        ray_release(r);
        ray_release(e);
        r = t;
    }
    if (row->nested != QNEST_MEAN || !r || RAY_IS_ERR(r))
        return r ? r : q_err(QE_TYPE);
    const q_op_t* prow = NULL;
    ray_t* pv = q_eval_apply_manifest_value(q_ops_find("%", 1), Q_DYADIC, &prow);
    ray_t* cnt = ray_i64(n);
    ray_t* a[2] = { r, cnt };
    ray_t* m = pv ? q_eval_apply(pv, prow, a, 2) : q_err(QE_TYPE);
    ray_release(r);
    ray_release(cnt);
    return m;
}

/* a reduction over a table is one per column, colname!result (ref/sum.md; `wavg[2;] t`, owner ruling 2026-09-23):
 * `other`, when held, rides whole into every column on the side it came from */
static ray_t* reduce_cols(ray_t* fv, const q_op_t* row, ray_t* t, ray_t* other, int other_left) {
    int64_t nc = ray_table_ncols(t);
    ray_t* ks = ray_sym_vec_new(RAY_SYM_W64, nc > 0 ? nc : 1);
    ray_t* vs = ray_list_new(nc > 0 ? nc : 1);
    for (int64_t c = 0; c < nc; c++) {
        ray_t* col = ray_table_get_col_idx(t, c);      /* borrowed */
        ray_t* a[2] = { other_left ? other : col, other_left ? col : other };
        ray_t* r = q_eval_apply_concrete(q_eval_apply(fv, row, other ? a : &col, other ? 2 : 1));
        if (RAY_IS_ERR(r)) { ray_release(ks); ray_release(vs); return r; }
        int64_t nm = ray_table_col_name(t, c);
        ks = ray_vec_append(ks, &nm);
        vs = ray_list_append(vs, r);
        ray_release(r);
    }
    return ray_dict_new(ks, q_eval_apply_collapse(vs));
}

typedef struct { ray_t* fv; const q_op_t* row; } fnctx;

/* the pair callback of a NON-atomic verb: the verb each over the aligned groups */
static ray_t* each_pair(void* c, ray_t* x, ray_t* y) {
    ray_t* a[2] = { x, y };
    return q_adverb_apply(0 /* `'` each */, ((fnctx*)c)->fv, ((fnctx*)c)->row, a, 2);
}

/* THE dyadic rank-2 arm, spelled by ref/avg.md's own annotation on
 * `(1 2;3 4) wavg (500 400;300 200)`: "this is (1 3 wavg 500 300; 2 4 wavg
 * 400 200)" — the two args' COLUMNS zipped, a flat arg riding whole into
 * every column (`1 2 wavg d`, same page).  A dict reduces by its value (the
 * keys drop; a keyed table's value is a table), a table by its columns. */
static ray_t* agg2(ray_t* fv, const q_op_t* row, ray_t* x, ray_t* y) {
    if (x->type == RAY_DICT) return agg2(fv, row, ray_dict_vals(x), y);
    if (y->type == RAY_DICT) return agg2(fv, row, x, ray_dict_vals(y));
    if (x->type == RAY_TABLE && y->type == RAY_TABLE) return table_pair(row, x, y, each_pair, &(fnctx){ fv, row });
    if (y->type == RAY_TABLE) return reduce_cols(fv, row, y, x, 1);
    if (x->type == RAY_TABLE) return reduce_cols(fv, row, x, y, 0);
    ray_t* fx = q_index_any_nested_item(x) ? flip_of(x) : NULL;
    if (fx && RAY_IS_ERR(fx)) return fx;
    ray_t* fy = q_index_any_nested_item(y) ? flip_of(y) : NULL;
    if (fy && RAY_IS_ERR(fy)) { ray_release(fx); return fy; }
    if (!fx && !fy) { ray_t* a[2] = { x, y }; return q_eval_apply(fv, row, a, 2); }
    if (fx && fy && q_count(fx) != q_count(fy)) {
        ray_release(fx); ray_release(fy);
        return q_err(QE_LENGTH);
    }
    int64_t n = q_count(fx ? fx : fy);
    ray_t* out = ray_list_new(n > 0 ? n : 1);
    for (int64_t i = 0; i < n; i++) {
        ray_t* xi = fx ? q_index_elem_at(fx, i) : x;
        ray_t* yi = fy ? q_index_elem_at(fy, i) : y;
        ray_t* a[2] = { xi, yi };
        ray_t* r = q_eval_apply(fv, row, a, 2);
        if (fx) ray_release(xi);
        if (fy) ray_release(yi);
        if (RAY_IS_ERR(r)) {
            ray_release(out); ray_release(fx); ray_release(fy);
            return r;
        }
        out = ray_list_append(out, r);
        ray_release(r);
    }
    ray_release(fx);
    ray_release(fy);
    return q_eval_apply_collapse(out);
}

static ray_t* agg1(ray_t* fv, const q_op_t* row, ray_t* x) {
    if (x && x->type == RAY_DICT) {
        if (q_type_is_keyed(x)) return agg1(fv, row, ray_dict_vals(x));
        ray_t* v = ray_dict_vals(x);
        return q_eval_apply(fv, row, &v, 1);
    }
    if (x && x->type == RAY_TABLE) return reduce_cols(fv, row, x, NULL, 0);
    if (agg_rank2(row, x)) return agg_nested(fv, row, x);
    return q_err(QE_TYPE);
}

/* ===== L2 map lift ======================================================= */

static ray_t* map1(ray_t* fv, const q_op_t* row, ray_t* l, ray_t* x) {
    if (x && x->type == RAY_DICT) {
        ray_t* v = ray_dict_vals(x);
        ray_t* a[2] = { l, v };                /* l, when held, rides along */
        ray_t* nv;
        if (q_type_is_keyed(x)) nv = map1(fv, row, l, v);
        else                     nv = q_eval_apply_concrete(
                                     q_eval_apply(fv, row, l ? a : &v, l ? 2 : 1));
        if (RAY_IS_ERR(nv)) return nv;
        ray_t* k = ray_dict_keys(x);
        ray_retain(k);
        return ray_dict_new(k, nv);
    }
    if (x && x->type == RAY_TABLE) {
        int64_t nc = ray_table_ncols(x);
        ray_t* out = ray_table_new(nc);
        for (int64_t c = 0; c < nc; c++) {
            ray_t* col = ray_table_get_col_idx(x, c);
            ray_t* a[2] = { l, col };
            ray_t* r = q_eval_apply_concrete(
                q_eval_apply(fv, row, l ? a : &col, l ? 2 : 1));
            if (RAY_IS_ERR(r)) { ray_release(out); return r; }
            out = ray_table_add_col(out, ray_table_col_name(x, c), r);
            ray_release(r);
        }
        return out;
    }
    /* THE map-family rank-2 law: `flip f each flip x` — scan the OUTER axis
     * (ref/sum.md sums list-of-lists, ref/max.md maxs over a dict); single and
     * uniform across the roster, so no manifest column carries it */
    if (q_index_any_nested_item(x)) {
        ray_t* r = each_flip(fv, row, l, x);
        if (!r || RAY_IS_ERR(r)) return r ? r : q_err(QE_TYPE);
        ray_t* out = flip_of(r);
        ray_release(r);
        return out;
    }
    return q_err(QE_TYPE);
}

/* ===== kernel invocation ================================================= */

/* boundary seam + wrapper-entry tripwire (materialization phase 1): a wrapper
 * body receives ONLY concrete args, so force here and assert the postcondition
 * (ASan-enforced — a phase-2 leak trips it).  A lazy-AWARE kernel (sum et al.)
 * is the exception: it takes the handle to chain the DAG, and is the one
 * RAY_FN_LAZY_AWARE reader. */
static ray_t* force_arg(ray_t* fv, ray_t* a, int* owned) {
    *owned = 0;
    if (fv->attrs & RAY_FN_LAZY_AWARE) return a;
    if (a && ray_is_lazy(a)) {
        ray_retain(a);
        a = q_eval_apply_concrete(a);
        *owned = 1;
    }
    Q_ASSERT_CONCRETE(a);
    return a;
}

static ray_t* call_kernel(ray_t* fv, ray_t** args, int64_t n) {
    if (fv->attrs & RAY_FN_SPECIAL_FORM) return q_err(QE_NYI);
    if (fv->type == RAY_UNARY) {
        if (n != 1) return q_err(QE_RANK);
        int o;
        ray_t* a = force_arg(fv, args[0], &o);
        if (!a || RAY_IS_ERR(a)) return a ? a : q_err(QE_TYPE);
        ray_t* r = ((ray_unary_fn)(uintptr_t)fv->i64)(a);
        if (o) ray_release(a);
        return r ? r : q_err(QE_TYPE);
    }
    if (fv->type == RAY_BINARY) {
        if (n != 2) return q_err(QE_RANK);
        int oa, ob;
        ray_t* a = force_arg(fv, args[0], &oa);
        if (!a || RAY_IS_ERR(a)) return a ? a : q_err(QE_TYPE);
        ray_t* b = force_arg(fv, args[1], &ob);
        if (!b || RAY_IS_ERR(b)) {
            if (oa) ray_release(a);
            return b ? b : q_err(QE_TYPE);
        }
        ray_t* r = ((ray_binary_fn)(uintptr_t)fv->i64)(a, b);
        if (oa) ray_release(a);
        if (ob) ray_release(b);
        return r ? r : q_err(QE_TYPE);
    }
    if (fv->type == RAY_VARY) {
        ray_t* r = ((ray_vary_fn)(uintptr_t)fv->i64)(args, n);
        return r ? r : q_err(QE_TYPE);
    }
    return q_err(QE_TYPE);
}

/* ===== L4 index lift: op x = x @ op til count x (ONE gather) =============
 * A dictionary is ENTRIES — domain!range — and a keyed table is the same law
 * with a TABLE in each slot (basics/dictsandtables.md), so one index derived
 * from the DOMAIN's count drives both halves and the container is rebuilt
 * from them. */

/* gather x at idx through the one index home; an empty selection keeps x's
 * element type (`` type key `a _ `a!1 `` is 11h, not 0h) */
static ray_t* gather_at(ray_t* x, ray_t* idx) {
    ray_t* g = q_eval_apply_concrete(q_index_at(x, &idx, 1));
    return q_typed_empty_like(g, x);
}

/* a null index VACATES a slot; a dict has no entry to put there, so the
 * domain stays and only the range shifts (`next d` keeps its keys) */
static int idx_vacates(ray_t* idx) {
    int64_t n = ray_is_vec(idx) ? q_count(idx) : 0;
    for (int64_t i = 0; i < n; i++)
        if (q_type_vec_is_null(idx, i)) return 1;
    return 0;
}

static ray_t* index_lift(ray_t* fv, ray_t** args, int64_t n) {
    ray_t* x = (n == 2) ? args[1] : args[0];
    ray_t* dom = (x->type == RAY_DICT) ? ray_dict_keys(x) : NULL;
    int64_t n_ent = q_count(dom ? dom : x);   /* q count, one home */
    if (n_ent < 0) return q_err(QE_TYPE);
    ray_t* nrv = ray_i64(n_ent);
    ray_t* til = ray_til_fn(nrv);
    ray_release(nrv);
    if (!til || RAY_IS_ERR(til)) return til ? til : q_err(QE_TYPE);
    ray_t* iargs[2];
    if (n == 2) { iargs[0] = args[0]; iargs[1] = til; }
    else        { iargs[0] = til; }
    /* the index is a VALUE the gather consumes, never a chain link */
    ray_t* idx = q_eval_apply_concrete(call_kernel(fv, iargs, n));
    ray_release(til);
    if (!idx || RAY_IS_ERR(idx)) return idx ? idx : q_err(QE_TYPE);
    ray_t* r;
    if (dom && idx_vacates(idx)) { ray_retain(dom); r = dom; }
    else r = gather_at(dom ? dom : x, idx);
    if (dom && r && !RAY_IS_ERR(r)) {
        ray_t* nv = gather_at(ray_dict_vals(x), idx);
        /* rebuild through the `!` home, so a lifted slice is representationally
         * the dict `(op key d)!(op value d)` builds — the L4 law is `~`-true */
        ray_t* nd = (nv && !RAY_IS_ERR(nv)) ? q_bang(r, nv) : nv;
        ray_release(r);
        if (nv) ray_release(nv);
        r = nd;
    }
    ray_release(idx);
    return r ? r : q_err(QE_TYPE);
}

/* ===== lambda application: frames over the engine scope stack ============ */

static _Thread_local int g_frame_depth;
static _Thread_local int g_frame_floor;

/* Effective depth = frames above the FLOOR.  A script load raises the floor to
 * the live depth (q_ctx.c ctx_run_script) so its statements bind globally, while
 * push/pop stay on the REAL depth — a lambda the script calls still gets locals.
 * Zeroing g_frame_depth instead would push that call into the caller's slot. */
int q_eval_apply_frame_depth(void) {
    int d = g_frame_depth - g_frame_floor;
    return d > 0 ? d : 0;
}

int q_eval_apply_frame_floor(int floor) {
    int prev = g_frame_floor;
    g_frame_floor = floor < 0 ? g_frame_depth : floor;
    return prev;
}

ray_t* q_eval_apply_lambda_src(ray_t* v) {
    if (q_eval_apply_carrier_kind(v) != Q_EVAL_CAR_LAMBDA) return NULL;
    ray_t* src = car_slots(v)[2];
    return (src && src->type == -RAY_STR) ? src : NULL;
}

ray_t* q_eval_apply_lambda_locals(ray_t* v) {
    return q_eval_apply_carrier_kind(v) == Q_EVAL_CAR_LAMBDA ? car_slots(v)[LAM_LOCALS] : NULL;
}

/* `value` on a lambda reads the same slots (ref/value.md `## Lambda`); the
 * layout stays opaque, the scope analysis over body belongs to q_eval. */
int q_eval_apply_lambda_parts(ray_t* v, ray_t** params, ray_t** body,
                              ray_t** ctx) {
    if (q_eval_apply_carrier_kind(v) != Q_EVAL_CAR_LAMBDA) return 0;
    ray_t** c = car_slots(v);
    if (params) *params = c[0];
    if (body)   *body   = c[1];
    if (ctx)    *ctx    = c[3];
    return 1;
}

/* The slots that are more than a name (basics/pattern.md:32) match whole, then bind.  It runs in the callee's frame
 * and namespace, so a filter's names resolve as the body's do.  The generic null, or the owned error. */
static ray_t* lam_match(ray_t* pats, ray_t** args, int64_t n) {
    ray_t* binds = ray_list_new(4);
    if (!binds || RAY_IS_ERR(binds)) return binds ? binds : q_err(QE_OOM);
    ray_t* r = RAY_NULL_OBJ;
    for (int64_t i = 0, np = q_count(pats); i < n && i < np && !RAY_IS_ERR(r); i++) {
        ray_t* pat = ray_list_get(pats, i);
        if (RAY_IS_NULL(pat)) continue;
        r = q_pattern_collect(pat, args[i], &binds);
        if (RAY_IS_ERR(r)) break;
        ray_release(r);
        r = RAY_NULL_OBJ;
    }
    ray_t** b = (ray_t**)ray_data(binds);
    for (int64_t i = 0, nb = q_count(binds); i < nb && !RAY_IS_ERR(r); i += 2)
        if (q_env_local_set(b[i]->i64, b[i + 1]) != RAY_OK) r = q_err(QE_WSFULL);
    ray_release(binds);
    return r;
}

/* own: args[0] is the call's, so the frame's reference to the first parameter is the only one this call adds.  A
 * call that fails hands back what the frame still holds of it, or `::` once the body has let it go.  Inlined per
 * caller so the borrowed call carries none of it. */
RAY_INLINE ray_t* lambda_run(ray_t* lam, ray_t** args, int64_t n, int own) {
    ray_t** c = car_slots(lam);
    ray_t* params = c[0];
    ray_t* body = c[1];
    /* barrier frame: strictly-local resolution (function-notation.md) —
     * the body sees its params/locals and globals, never a caller frame */
    if (RAY_UNLIKELY(q_eval_stack_low())) return q_err(QE_STACK);
    /* every local starts as () (function-notation.md:155) or the call fails: one left unseeded would read the global */
    ray_err_t pe = q_env_frame_push_slots(c[LAM_SLOT_TABLE], args, n);
    if (pe != RAY_OK) return q_err(pe == RAY_ERR_LIMIT ? QE_STACK : QE_WSFULL);
    int64_t first = own ? ray_read_sym(ray_data(params), 0, RAY_SYM, params->attrs) : 0;
    if (own) ray_release(args[0]);
    g_frame_depth++;
    q_dbg_frame_push(lam);
    /* the body resolves in the namespace the lambda was DEFINED in (q_eval_apply_lambda_new); the session `\d`
     * is untouched, so an explicit `\d` in the body is a session directive that outlives the call */
    int64_t caller_scope = q_env_scope(c[3] ? c[3]->i64 : 0);
    ray_t* r = c[LAM_PATS] ? lam_match(c[LAM_PATS], args, n) : RAY_NULL_OBJ;
    int64_t nb = q_count(body);
    ray_t** bs = (ray_t**)ray_data(body);
    q_profile_call_t call;
    bool profiling = RAY_UNLIKELY(q_profile_active != NULL);
    if (profiling) q_profile_call_begin(&call, lam, nb);
    for (int64_t i = 0; i < nb && !RAY_IS_ERR(r); i++) {
        if (profiling) q_profile_stmt_begin(&call);
        ray_release(r);                     /* first: a statement's value is no second owner of what it assigned */
        r = q_eval(bs[i]);
        if (profiling) q_profile_stmt_end(&call, i);
        /* the lambda-boundary error seam: locals still live; a `:r` resume
         * substitutes the statement's result and the body continues */
        if (RAY_IS_ERR(r)) r = q_dbg_lambda_filter(r);
    }
    /* explicit return `:x`: the QE_RETURN sentinel unwinds to HERE, the
     * lambda boundary, and becomes the ordinary successful result */
    if (RAY_IS_ERR(r) && q_err_is(r, QE_RETURN)) {
        ray_error_free(r);
        r = q_err_take();
        if (!r) { ray_retain(RAY_NULL_OBJ); r = RAY_NULL_OBJ; }
    }
    if (profiling) q_profile_call_end(&call);
    q_env_scope(caller_scope);
    q_dbg_frame_pop();
    g_frame_depth--;
    if (own && RAY_IS_ERR(r)) {
        if (q_env_local_get(first) == args[0]) ray_retain(args[0]);
        else args[0] = RAY_NULL_OBJ;
    }
    q_env_frame_pop();
    return r;
}

static ray_t* lambda_call(ray_t* lam, ray_t** args, int64_t n) { return lambda_run(lam, args, n, 0); }

/* ===== projections ======================================================= */

/* A keyword whose value is a projection keeps its row through partial application (`upsert[`t;]` is kdb's
 * `.[`t;();,;]`), so once full, the values in the keyword's own holes are its kernel's arguments.  NULL when row
 * is no such keyword. */
static ray_t* cover_fill(ray_t* fv, const q_op_t* row, ray_t** merged, int64_t rank) {
    for (q_valence_t v = Q_MONADIC; v <= Q_DYADIC; v++) {
        ray_t* k = q_registry_row_kernel_at(row, v);
        ray_t* cv = q_registry_row_value(row, v);
        if (!k || q_eval_apply_carrier_kind(cv) != Q_EVAL_CAR_PROJ || car_slots(cv)[0] != fv ||
            ray_block_len(cv) - 2 != rank)
            continue;
        ray_t* ka[2];
        int64_t nk = 0;
        for (int64_t i = 0; i < rank; i++)
            if (slot_open(car_slots(cv)[2 + i]) && nk++ < 2) ka[nk - 1] = merged[i];
        if (nk == (int64_t)v) return q_eval_apply(k, row, ka, nk);
    }
    return NULL;
}

static ray_t* proj_call(ray_t* proj, ray_t** args, int64_t n) {
    ray_t** c = car_slots(proj);
    ray_t* fv = c[0];
    const q_op_t* row = q_registry_operand_row(proj);
    if (!row) row = row_unbox(c[1]);
    int64_t slots = ray_block_len(proj) - 2, rank = slots;
    ray_t* merged[APPLY_MAX_ARGS];
    int64_t ai = 0, holes = 0, fn_rank = 0, written = 0;
    if (rank > APPLY_MAX_ARGS) return q_err(QE_RANK);
    for (int64_t i = 0; i < slots; i++) {
        int open = slot_open(c[2 + i]), filled = open && ai < n;
        if (open) fn_rank++;
        merged[i] = filled ? args[ai++] : c[2 + i];
        if (filled ? !merged[i] : open) holes++;   /* a hole VALUE given as an argument fills its slot */
        if (filled || c[2 + i]) written = i + 1;
    }
    /* arguments past the slots extend them: with an elision among them the call projects again
     * (`{[a;b] a+b}[1][;2]`), unchecked against the function's rank; without one it is 'rank */
    for (; ai < n && rank < APPLY_MAX_ARGS; ai++, written = ++rank)
        if (!(merged[rank] = args[ai])) holes++;
    if (ai < n || (rank > slots && !holes)) return q_err(QE_RANK);
    if (holes > 0) {
        /* a part-filled paren literal projects OVER the list, never into the hidden ctor's slots, so
         * `get` reads back as (list;arg…) and a marker list stays recognisable by identity */
        if (n > 0 && fv == q_registry_list_value())
            return q_eval_apply_proj_new(proj, NULL, args, n, fn_rank);
        return q_eval_apply_proj_new(fv, row, merged, written, rank);
    }
    ray_t* r = cover_fill(fv, row, merged, rank);
    /* the keyword's row only reaches its kernel; the projected value applies under its own (`eval` is `-6!`) */
    return r ? r : q_eval_apply(fv, row_unbox(c[1]), merged, rank);
}

/* ===== noun-head application ============================================
 * APPLICATION concerns only (identity, handles, sym heads, elided lists, the string
 * boundary) — all DATA indexing is ops/q_index.c, the one index/amend home;
 * results cross into q-space through q_str_charv_out. */

/* Symbol-handle application: a `` `:… `` handle delegates wholly to
 * q_handles_sym_apply (the sole handle authority); otherwise q4m3 §12
 * symbol-as-global indexing. */
static ray_t* sym_head_apply(ray_t* head, ray_t** args, int64_t n) {
    if (q_handles_sym_kind(head) != Q_SYM_NAME)
        return q_handles_sym_apply(head, args, n);
    ray_t* v = q_env_handle_resolve(head->i64);      /* owned or NULL; a symbol head is a handle */
    if (!v) v = q_eval_dot_cast(head->i64);
    if (!v) return q_err_name_sym(head->i64);
    if (RAY_IS_ERR(v)) return v;
    if (v->type == -RAY_SYM) { ray_release(v); return q_err(QE_TYPE); }
    ray_t* r = q_eval_apply_value(v, args, n);
    ray_release(v);
    return r;
}

/* the container gate of noun application; an enum vector indexes like any vector (q_index_at's enum arm keeps 20h) */
static int indexable(ray_t* v) {
    return v->type == RAY_DICT || v->type == RAY_TABLE || v->type == RAY_ENUM || ray_is_vec(v) ||
           v->type == RAY_LIST;
}

static ray_t* noun_index(ray_t* v, ray_t** args, int64_t n) {
    if (n < 1) return q_err(QE_RANK);
    if ((RAY_IS_NULL(v) || Q_IS_HOLE(v)) && n == 1 && args[0]) {   /* Identity: (::) x, ::[x], (::)@x (ref/identity.md) */
        ray_retain(args[0]);
        return args[0];
    }
    /* handle-as-verb (`h x`): console/file/fifo/socket dispatch lives wholly
     * in q_handles_apply (the sole handle authority) */
    if ((v->type == -RAY_I64 || v->type == -RAY_I32) && n == 1 && args[0])
        return q_handles_apply(v, args[0]);
    if (v->type == -RAY_SYM) return sym_head_apply(v, args, n);
    if (v->type == -RAY_STR) {           /* stray physical string: convert, retry */
        ray_t* cv = q_str_charv_of_str(v);
        if (!cv || RAY_IS_ERR(cv)) return cv;
        ray_t* r = noun_index(cv, args, n);
        ray_release(cv);
        return r;
    }
    /* char-atom application IS the language dispatch: `"q" "til 3"` -> value,
     * `"g" "4"` -> `.g.e "4"` (owner-ruled 2026-08-07; one tree with the
     * statement seam, q_parse_lang_tree) */
    if (v->type == -RAY_CHARV && n == 1 && args[0] &&
        isalpha((unsigned char)v->u8)) {
        const char* tp; int64_t tn;
        if (!q_str_text_bytes(args[0], &tp, &tn)) return q_err(QE_TYPE);
        ray_t* t = q_parse_lang_tree((char)v->u8, tp, tn);
        ray_t* r = q_eval(t);
        ray_release(t);
        return r;
    }
    if (!indexable(v)) return q_err(QE_TYPE);
    if (n > APPLY_MAX_ARGS) return q_err(QE_RANK);
    ray_t* r = q_index_at(v, args, n);               /* the ONE index home */
    if (!r || RAY_IS_ERR(r)) return r ? r : q_err(QE_TYPE);
    return q_str_charv_out(r);     /* boundary-out: charv, never physical STR */
}

/* ===== q_eval_apply: the single entry ==================================== */

static uint8_t* facts_at(const ray_t* v) {
    _Static_assert(sizeof(q_fn_facts_t) <= RAY_FN_EXT_BYTES && sizeof(q_fn_facts_t) <= 8, "facts fit their bytes");
    if (!v) return NULL;
    if (v->type == RAY_QFN) return (uint8_t*)(uintptr_t)(v->aux + 8);
    return v->type >= RAY_UNARY && v->type <= RAY_VARY ? (uint8_t*)(uintptr_t)v->data : NULL;
}

/* a builtin no registry or bind stamped is what its C signature says */
q_fn_facts_t q_eval_apply_facts(const ray_t* v) {
    q_fn_facts_t f = { 0, -1, { 0, 0 }, { 0, 0 } };
    const uint8_t* at = facts_at(v);
    if (at) memcpy(&f, at, sizeof f);
    if (at && !f.ktype) {
        f.ktype = v->type == RAY_UNARY ? 101 : 102;
        f.rank = v->type == RAY_UNARY ? 1 : v->type == RAY_BINARY ? 2 : -1;
    } else if (v && v->type == RAY_LAMBDA) f.ktype = 100;
    return f;
}

void q_eval_apply_facts_set(ray_t* v, q_fn_facts_t f) {
    uint8_t* at = facts_at(v);
    if (at) memcpy(at, &f, sizeof f);
}

static int64_t rank_of(ray_t* fv) { return q_eval_apply_facts(fv).rank; }

static int64_t fact_rank(ray_t* fv, int64_t bound) {
    if (fv->type == RAY_UNARY) return 1;
    if (fv->type == RAY_BINARY) return 2;
    switch (q_eval_apply_carrier_kind(fv)) {
    case Q_EVAL_CAR_LAMBDA:
        return car_slots(fv)[0] ? q_count(car_slots(fv)[0]) : 0;
    /* a projection's rank is the slots it still wants; a composition's is its
     * inner value's (`mmu[;b]` is unary, so `':` reads it as Each Parallel) */
    case Q_EVAL_CAR_PROJ: {
        int64_t slots = ray_block_len(fv) - 2, holes = 0;
        for (int64_t i = 0; i < slots; i++)
            if (slot_open(car_slots(fv)[2 + i])) holes++;
        return holes;
    }
    case Q_EVAL_CAR_COMP: {                 /* basics/glossary.md "Rank": a vector has rank 1 */
        ray_t* inner = car_slots(fv)[1];
        return ray_is_vec(inner) ? 1 : rank_of(inner);
    }
    case Q_EVAL_CAR_ITER: return 1;  /* exactly one operand */
    case Q_EVAL_CAR_KFN: return car_slots(fv)[KFN_RANK]->i64;   /* `2:` declared it */
    case Q_EVAL_CAR_DERIV: {
        /* ref/maps.md:11-16: Each keeps its operand's rank, `\:` `/:` are binary, `':` is Each Parallel on a unary */
        int adv = (int)car_slots(fv)[2]->i64;
        if (adv == 4 || adv == 5) return 2;
        ray_t* op = car_slots(fv)[0];
        int64_t r = op ? rank_of(op) : -1;
        if (adv == 0) return r;
        if (adv == 3 && r == 1) return 1;
        /* accumulators.md "Ternary values": past two, Over and Scan keep the operand's rank */
        if ((adv == 1 || adv == 2) && r >= 3) return r;
        return -1;
    }
    /* a native is bound with its rank (basics/glossary.md "Rank") */
    case Q_EVAL_CAR_NONE: return bound > 0 ? bound : -1;
    case Q_EVAL_CAR_VIEW: case Q_EVAL_CAR_FOREIGN: break;
    }
    return -1;                              /* view/foreign: no fixed rank */
}

/* basics/datatypes.md: 100h lambda (a keyword with no wire code too), 101h/102h primitive (a q.q-hosted one, `wsum`,
 * included), 103h iterator, 104h projection, 106h+adv derived, 112h dynamic load (`2:`) or foreign */
static uint8_t fact_ktype(ray_t* x) {
    q_valence_t val = Q_DYADIC;
    switch (q_eval_apply_carrier_kind(x)) {
    case Q_EVAL_CAR_LAMBDA: return q_registry_kdb_op_of(x, &val) < 0 ? 100 : val == Q_MONADIC ? 101 : 102;
    case Q_EVAL_CAR_PROJ:   return 104;
    case Q_EVAL_CAR_ITER:   return 103;
    case Q_EVAL_CAR_KFN:
    case Q_EVAL_CAR_FOREIGN: return 112;
    case Q_EVAL_CAR_DERIV: {
        int adv = car_slots(x)[2] ? (int)car_slots(x)[2]->i64 : 0;
        return (uint8_t)(106 + (adv >= 0 && adv < 6 ? adv : 0));
    }
    case Q_EVAL_CAR_COMP: case Q_EVAL_CAR_VIEW: return RAY_QFN;
    case Q_EVAL_CAR_NONE: break;
    }
    char kw[Q_WIRE_KW_LAMBDA_CAP];
    if (q_wire_keyword_lambda(x, kw, sizeof kw)) return 100;
    if (x->type == RAY_UNARY) return 101;
    if (x->type == RAY_VARY) return q_registry_kdb_op_of(x, &val) >= 0 && val == Q_MONADIC ? 101 : 102;
    return 102;
}

void q_eval_apply_facts_stamp(ray_t* v) {
    if (!facts_at(v)) return;
    q_fn_facts_t f = q_eval_apply_facts(v);
    f.rank = (int8_t)fact_rank(v, f.rank);
    f.ktype = fact_ktype(v);
    q_eval_apply_facts_set(v, f);
}

int64_t q_eval_apply_rank(ray_t* fv) { return rank_of(fv); }

/* rank sets are bitmasks, bit r for rank r */
#define RANK_BIT(r) (UINT64_C(1) << (r))
#define RANKS_UPTO(n) ((RANK_BIT((n) + 1) - 1) & ~RANK_BIT(0))

/* ref/overloads.md tabulates each variadic operator's forms in its rank column, keyed here by kdb code: `!` 16, `?` 17,
 * `@` 18 and `.` 19 at the dyad; enlist, 41, takes any count (ref/enlist.md) */
static uint64_t vary_ranks(const q_op_t* row, q_valence_t val) {
    int code = row ? q_ops_kdb_op(row) : -1;
    if (val == Q_MONADIC) return code == 41 ? RANKS_UPTO(APPLY_MAX_ARGS) : 0;
    switch (code) {
    case 18: case 19: return RANKS_UPTO(4) & ~RANK_BIT(1);
    case 17: return RANKS_UPTO(6) & ~RANK_BIT(1);
    case 16: return RANK_BIT(2) | RANK_BIT(4);
    default: return 0;
    }
}

/* a glyph's unary form counts (basics/exposed-infrastructure.md "Unary forms"): `-` is ranks 1 and 2 */
static uint64_t fnval_ranks(ray_t* v) {
    if (v->type == RAY_UNARY) return RANK_BIT(1);
    const q_op_t* row = q_registry_row_of(v, Q_DYADIC);
    uint64_t unary = row && row->mon.kind != QK_NONE ? RANK_BIT(1) : 0;
    if (v->type == RAY_BINARY) return unary | RANK_BIT(2);
    return row ? unary | vary_ranks(row, Q_DYADIC) : vary_ranks(q_registry_row_of(v, Q_MONADIC), Q_MONADIC);
}

/* ref/maps.md "Case": `int'` has rank max[int]+1, and extra arguments are no rank error */
static uint64_t case_ranks(ray_t* sel) {
    ray_t* m = ray_max_fn(sel);
    int64_t top = m && !RAY_IS_ERR(m) && q_type_is_int_atom(m) ? q_type_as_i64(m) : -1;
    ray_release(m);
    if (top >= APPLY_MAX_ARGS) return 0;
    return RANKS_UPTO(APPLY_MAX_ARGS) & ~(top < 0 ? 0 : RANKS_UPTO(top));
}

/* ref/maps.md, ref/accumulators.md: what each iterator derives from an operand of each rank */
static uint64_t deriv_ranks(int adv, uint64_t op) {
    if (adv == 0) return op;
    if (adv == 4 || adv == 5) return RANK_BIT(2);
    uint64_t r = 0;
    if (adv == 3) {
        if (op & RANK_BIT(1)) r |= RANK_BIT(1);
        if (op & RANK_BIT(2)) r |= RANK_BIT(1) | RANK_BIT(2);
        return r;
    }
    if (op & (RANK_BIT(1) | RANK_BIT(2))) r |= RANK_BIT(1) | RANK_BIT(2);
    return r | (op & ~RANKS_UPTO(2));
}

static uint64_t rank_set(ray_t* v) {
    if (RAY_IS_NULL(v)) return RANK_BIT(1);
    if (!q_eval_apply_is_fn(v)) {
        if (ray_is_atom(v) && !q_type_is_str_atom(v)) return 0;
        int depth = q_index_rank(v);
        return RANKS_UPTO(depth < APPLY_MAX_ARGS ? depth : APPLY_MAX_ARGS);
    }
    if (v->type == RAY_LAMBDA) return RANK_BIT(q_count(LAMBDA_PARAMS(v)));   /* call_lambda takes exactly these */
    if (v->type == RAY_VARY && rank_of(v) > 0) return RANK_BIT(rank_of(v));
    if (q_eval_apply_is_fnval(v)) return fnval_ranks(v);
    switch (q_eval_apply_carrier_kind(v)) {
    case Q_EVAL_CAR_COMP: {
        ray_t* inner = car_slots(v)[1];
        return q_eval_apply_is_fn(inner) ? rank_set(inner) : RANK_BIT(1);
    }
    case Q_EVAL_CAR_DERIV: {
        ray_t* op = car_slots(v)[0];
        int adv = (int)car_slots(v)[2]->i64;
        if (adv == 0 && op && q_type_is_int_vec(op)) return case_ranks(op);
        if (adv == 2 && op && op->type == -RAY_F64) return RANK_BIT(2);   /* `a b\c`, ref/accumulators.md:372 */
        /* acc_rank and `':` read data as a unary map, never deeper (glossary.md "Unary function") */
        if (adv != 0 && op && !q_eval_apply_is_fn(op)) return adv >= 4 ? RANK_BIT(2) : RANK_BIT(1) | RANK_BIT(2);
        return deriv_ranks(adv, op ? rank_set(op) : 0);
    }
    case Q_EVAL_CAR_ITER:      /* `'` also composes two or more values (ref/compose.md) */
        return q_eval_apply_iter_id(v) == 0 ? RANKS_UPTO(APPLY_MAX_ARGS) : RANK_BIT(1);
    default: break;
    }
    int64_t r = rank_of(v);
    return r >= 0 && r < 64 ? RANK_BIT(r) : 0;
}

ray_t* q_eval_apply_ranks(ray_t* v) {
    uint64_t set = v ? rank_set(v) : 0;
    ray_t* out = ray_vec_new(RAY_I64, 64);
    for (int64_t r = 0; r < 64 && out && !RAY_IS_ERR(out); r++)
        if (set & RANK_BIT(r)) out = ray_vec_append(out, &r);
    return out;
}

static ray_t* comp_call(ray_t* comp, ray_t** args, int64_t n) {
    ray_t** c = car_slots(comp);
    ray_t* inner = q_eval_apply(c[1], NULL, args, n);
    if (RAY_IS_ERR(inner)) return inner;
    ray_t* r = q_eval_apply(c[0], q_registry_row_of(c[0], Q_MONADIC),
                            &inner, 1);
    ray_release(inner);
    return r;
}

/* An iterator value applied to its one operand IS the derived function —
 * `(/)[+]`, `+/` and the literal `(/;+)` are all this one call.  `(')` applied to 2+ values composes
 * as `'[f;ff]` does (ref/compose.md:16-23; qchk qchk_tests.q:238). */
static ray_t* iter_call(ray_t* it, ray_t** args, int64_t n) {
    if (n >= 2 && q_eval_apply_iter_id(it) == 0)
        return q_eval_apply(q_registry_compose_value(), NULL, args, n);
    if (n != 1) return q_err(QE_RANK);
    if (!args[0]) return q_eval_apply_proj_new(it, NULL, args, n, 1);
    const q_op_t* frow = q_eval_apply_is_fnval(args[0])
                             ? q_registry_operand_row(args[0]) : NULL;
    return q_eval_apply_deriv_new(q_eval_apply_iter_id(it), args[0], frow);
}

static ray_t* apply_valence_sibling(ray_t* head, int64_t n, const q_op_t** row);

/* `'` in BRACKET form with VALUES (ref/compose.md): one value derives Each
 * (`'[count]` is `count'`), two or more COMPOSE — right to left, each outer
 * value any applicable value (a handle: `'[-1;f]`, kdb-common require.q:288)
 * applied to one argument through comp_call's seam, so a function of higher rank projects;
 * the derived rank is the innermost value's. */
static ray_t* compose_apply(ray_t** args, int64_t n) {
    if (n < 1) return q_err(QE_RANK);
    /* the innermost value may be a list or dict, an applicable value of rank 1 (ref/compose.md:21-23) */
    if (!q_eval_apply_is_fn(args[n - 1]) && !(n >= 2 && indexable(args[n - 1]))) return q_err(QE_TYPE);
    if (n == 1)
        return q_eval_apply_deriv_new(0, args[0],
                                      q_eval_apply_is_fnval(args[0])
                                          ? q_registry_row_of(args[0], Q_MONADIC)
                                          : NULL);
    ray_t* r = args[n - 1];
    ray_retain(r);
    for (int64_t i = n - 2; i >= 0; i--) {
        ray_t* c = comp_new(args[i], r);
        ray_release(r);
        if (RAY_IS_ERR(c)) return c;
        r = c;
    }
    return r;
}

/* ===== enumerations (exception catalogue): an enum decays only where a verb reads its values ==========
 * A 20h arg reaches every verb as itself, so a verb that moves items moves them through the element-read and gather
 * home, which keeps the domain.  The atomic lifts and the order, string and cast homes read values and decay it
 * themselves (ref/enumerate.md is the resolution law); Find and the equality verbs ask position space first. */

static ray_t* apply_inner(ray_t* fv, const q_op_t* row, ray_t** args, int64_t n);

/* The arguments through the verb as they MEET (q_enum_meet): one domain's enums as positions unless matched by
 * order, anything else by value; a monad meets its argument with itself. */
static ray_t* enum_meet_apply(ray_t* fv, const q_op_t* row, ray_t** args, int64_t n, int ordered) {
    ray_t* side[2];
    ray_t* r = q_enum_meet(args[0], args[n - 1], ordered, side);
    if (r) return r;
    r = q_eval_apply_concrete(apply_inner(fv, row, side, n));
    ray_release(side[0]);
    ray_release(side[1]);
    return r;
}

/* `=`/`<>`/`in` against an enum ride POSITION SPACE (owner amendment
 * 2026-08-22): a sym constant translates to its position and the stored
 * positions scan in place (q_enum_cmp — no gather, no materialization);
 * every other pairing meets as the pair law says. */
static ray_t* enum_cmp_route(ray_t* fv, const q_op_t* row, ray_t** args, int op) {
    int ex = q_enum_is(args[0]), ey = q_enum_is(args[1]);
    ray_t* r = ex && ey ? NULL
             : op <= 1  ? q_enum_cmp(ex ? args[0] : args[1], ex ? args[1] : args[0], op)   /* =/<> commute */
             : ex       ? q_enum_cmp(args[0], args[1], 2)                                  /* e in set */
                        : q_enum_cmp(args[1], args[0], 3);                                 /* y in e   */
    return r ? r : enum_meet_apply(fv, row, args, 2, 0);
}

static ray_t* enum_route(ray_t* fv, const q_op_t* row, ray_t** args) {
    const char* t = row->dyad.target;
    if (!t) return NULL;
    if (row == q_ops_find("?", 1) && !q_type_is_int_atom(args[0])) {   /* Find; an atom x (Enum Extend) reads values */
        ray_t* r = args[0]->type == RAY_ENUM ? q_enum_find(args[0], args[1]) : NULL;   /* an indexed enum by position */
        return r ? r : enum_meet_apply(fv, row, args, 2, ray_is_atom(args[0]));
    }
    int ne = row == q_ops_find("<>", 2);    /* its target names its parts, not a kernel */
    if (!strcmp(t, "==") || ne || !strcmp(t, "in"))
        return enum_cmp_route(fv, row, args, !strcmp(t, "==") ? 0 : ne ? 1 : 2);
    return NULL;
}

/* kx's magic value: a hole in a WRITTEN argument list is an elision — a value of rank > 1, or an index into a
 * container, projects on that slot (`mv+10` is `+[;10]`, `1 2[mv]` is 1 2); a unary receives it as data (`null mv`,
 * `enlist mv`), and so do the identity and a symbol head — owner 2026-09-30, lodash.q:74.
 * Writes the elided copy to out and answers 1 when there was a hole to elide. */
static int hole_args(ray_t* fv, ray_t** args, int64_t n, ray_t** out) {
    int64_t holes = 0;
    for (int64_t i = 0; i < n; i++)
        if (Q_IS_HOLE(args[i])) holes++;
    if (!holes) return 0;
    if (q_eval_apply_is_fn(fv)) {
        /* a projection reads at its head's rank: `~[(::)]mv` stays open (lodash.q:74) */
        int64_t rank = q_eval_apply_carrier_kind(fv) == Q_EVAL_CAR_PROJ ? q_eval_apply_proj_nslots(fv) : rank_of(fv);
        if ((rank < 0 ? n : rank) < 2) return 0;
    } else if (!indexable(fv)) {
        return 0;
    }
    for (int64_t i = 0; i < n; i++)
        out[i] = Q_IS_HOLE(args[i]) ? NULL : args[i];
    return 1;
}

static int amend_head(ray_t* d);

/* The unary verbs that read a table's shape and none of its cells, by name at this one site: 1 for `type`, `cols`
 * and `flip`, which map nothing, and `meta`, which maps what it reads itself (a partitioned table's most recent
 * partition); 2 for `count`, a column's count (kdb's count of a splay is one column's). */
static int shape_verb(const q_op_t* row, int64_t n) {
    const char* nm = row && n == 1 ? row->name : NULL;
    if (!nm) return 0;
    if (!strcmp(nm, "type") || !strcmp(nm, "@") || !strcmp(nm, "cols") || !strcmp(nm, "meta")) return 1;
    if (!strcmp(nm, "flip") || !strcmp(nm, "+")) return 1;
    return !strcmp(nm, "count") || !strcmp(nm, "#") ? 2 : 0;
}

static ray_t* count_mapped(ray_t* t) {
    ray_t* first = ray_table_ncols(t) ? ray_sym(ray_table_col_name(t, 0)) : NULL;
    ray_t* m = q_splay_deferred_map(t, first);
    if (first) ray_release(first);
    return m;
}

/* The verbs that read a run of rows off one end of a table, by name at this one site — `first t`, `last t`, `n#t`:
 * the owned plain table of just those rows of deferred argument i (q_splay_deferred_rows reads the rows alone).
 * NULL for any other application, and where the rows are not all there (`n` past the count): it maps as before. */
static ray_t* rows_mapped(const q_op_t* row, ray_t** args, int64_t n, int64_t i) {
    const char* nm = row ? row->name : NULL;
    if (!nm || i != n - 1) return NULL;
    if (n == 1 && (!strcmp(nm, "first") || !strcmp(nm, "*"))) return q_splay_deferred_rows(args[0], NULL, 0, 1);
    if (n == 1 && !strcmp(nm, "last")) return q_splay_deferred_rows(args[0], NULL, -1, 1);
    /* Take is not supported for a partitioned table, rows or columns (ref/take.md:239,260) */
    if (n == 2 && !strcmp(nm, "#") && q_splay_table_named(args[1])) return q_err(QE_PAR);
    int64_t c = 0;
    int8_t ct = n == 2 && args[0] ? args[0]->type : 0;
    if ((ct != -RAY_I64 && ct != -RAY_I32 && ct != -RAY_I16) || strcmp(nm, "#")) return NULL;
    if (!q_type_strict_i64(args[0], &c) || c < -INT64_MAX) return NULL;
    return c < 0 ? q_splay_deferred_rows(args[1], NULL, c, -c) : q_splay_deferred_rows(args[1], NULL, 0, c);
}

/* The applications that pass a partitioned table on as the reference it is, by name at this one site: `show` and
 * `.Q.s` (the display reads its first partition, q_splay_deferred_shown), the internal functions (`-3!`, `-8!`,
 * `0N!`) and `set` of a name — the k-repr and the wire show it as its flip (ref/dotq.md:303), and a name bound to it
 * is bound to the reference.  A file takes the table. */
static int passes_named(ray_t* fv, const q_op_t* row, ray_t** args, int64_t n) {
    const char* nm = row ? row->name : NULL;
    int64_t c = 0;
    if (n == 1 && fv->type == RAY_UNARY && (ray_unary_fn)(uintptr_t)fv->i64 == q_dotq_s_fn) return 1;
    if (!nm) return 0;
    if (n == 2 && !strcmp(nm, "!")) return args[0] && q_type_strict_i64(args[0], &c) && c < 0;
    return (n == 1 && !strcmp(nm, "show")) || (n == 2 && !strcmp(nm, "set") && !q_io_is_fsym(args[0]));
}

/* The applications that meet a deferred table as the path it holds, not its rows (kdbx kdb-files.md:394-411): `-3!`
 * shows it as cols!`:dir/, and `~` compares it so, never matching the table that was set (qlings ts16 on q 5f). */
static int passes_deferred(const q_op_t* row, ray_t** args, int64_t n) {
    const char* nm = row ? row->name : NULL;
    int64_t c = 0;
    if (!nm || n != 2) return 0;
    return !strcmp(nm, "~") || (!strcmp(nm, "!") && args[0] && q_type_strict_i64(args[0], &c) && c == -3);
}

/* Does this application read its arguments' cells?  One that projects reads none; a lambda, projection or
 * composition only passes them on, as do Apply and Trap; the index home and functional qSQL map the columns they
 * name. */
static int reads_args(ray_t* fv, const q_op_t* row, q_car_kind_t kind, ray_t** args, int64_t n) {
    if (kind == Q_EVAL_CAR_LAMBDA || kind == Q_EVAL_CAR_PROJ || kind == Q_EVAL_CAR_COMP) return 0;
    if (shape_verb(row, n) == 1 && q_splay_table_deferred(args[0])) return 0;
    for (int64_t i = 0; i < n; i++)
        if (!args[i]) return 0;
    if (kind == Q_EVAL_CAR_NONE && fv->type == RAY_VARY) {
        ray_vary_fn f = (ray_vary_fn)(uintptr_t)fv->i64;
        if (n < 2 && fnv_matrix_value(fv)) return 0;
        if (f == q_eval_at_wrap || f == q_eval_dot_wrap) return n > 3 || (n == 3 && amend_head(args[0]));
        if (f == q_funsql_ques_wrap || f == q_funsql_bang_wrap) return n < 4;
    }
    int64_t rank = q_eval_apply_is_fn(fv) ? rank_of(fv) : -1;
    return rank < 0 || n >= rank;
}

/* An application that reads a deferred argument (ref/get.md:29; kb/file-compression.md:150): `out` is args with
 * each deferred table replaced by its owned mapped one, for this application alone.  Only an argument ITSELF is
 * asked here: a container holds a splay mapped and a partitioned table unread (q_splay_contained), which
 * apply_inner maps in a list it hands a verb that reads items (items_role).  The count replaced, or -1 with *err. */
static int64_t map_deferred(ray_t* fv, const q_op_t* row, q_car_kind_t kind, ray_t** args, int64_t n, ray_t** out,
                            ray_t** err) {
    int64_t k = 0;
    for (int64_t i = 0; i < n && !k; i++) k = args[i] && args[i]->type == RAY_TABLE && q_splay_table_deferred(args[i]);
    if (!k || !reads_args(fv, row, kind, args, n)) return 0;
    if (passes_named(fv, row, args, n) && q_splay_table_named(args[n - 1])) return 0;
    if (passes_deferred(row, args, n)) return 0;
    int one = shape_verb(row, n) == 2 && q_splay_table_deferred(args[0]);
    k = 0;
    for (int64_t i = 0; i < n; i++) {
        ray_t* m = one ? count_mapped(args[0]) : rows_mapped(row, args, n, i);
        if (!m && !one) m = q_splay_deferred_map(args[i], NULL);
        if (m && !RAY_IS_ERR(m) && !k++) memcpy(out, args, (size_t)n * sizeof *out);
        if (m && RAY_IS_ERR(m)) {
            for (int64_t j = 0; k && j < i; j++) if (out[j] != args[j]) ray_release(out[j]);
            *err = m;
            return -1;
        }
        if (m) out[i] = m;
    }
    return k;
}

/* How a verb meets a list's items, by name at this one site.  ITEMS_MOVED: it builds, takes apart, indexes, counts,
 * types, shows or writes a container, so a partitioned table it holds passes as the reference it is; a positional
 * mover handed a dict is ITEMS_KEYS, since it looks the keys up.  ITEMS_READ: any other verb's kernel may read items
 * as values, which a held reference is not, so it meets them mapped. */
enum { ITEMS_READ, ITEMS_MOVED, ITEMS_KEYS };
static int items_role(const q_op_t* row, ray_t** args, int64_t n) {
    static const char* const any[] = { "enlist", "first", "last", "reverse", "rotate", "next", "prev", "value", "get",
                                       "key", "type", "count", "cols", "flip", "attr", "::", "set", "show" };
    static const char* const at[] = { ",", "!", "#", "_", "@", "." };
    static const char* const monad[] = { "*", "+", "|" };
    for (size_t i = 0; i < sizeof any / sizeof *any; i++) if (!strcmp(row->name, any[i])) return ITEMS_MOVED;
    for (size_t i = 0; n == 1 && i < sizeof monad / sizeof *monad; i++)
        if (!strcmp(row->name, monad[i])) return ITEMS_MOVED;
    for (size_t i = 0; i < sizeof at / sizeof *at; i++) {
        if (strcmp(row->name, at[i])) continue;
        for (int64_t j = 0; j < n; j++) if (args[j]->type == RAY_DICT) return ITEMS_KEYS;
        return ITEMS_MOVED;
    }
    return ITEMS_READ;
}

/* x with every partitioned table it holds, at any depth of general lists and dicts, mapped (owned); NULL when it
 * holds none, or a RAY_ERROR from a map.  A table's cells are its own verbs' (qSQL reads the columns it names), so
 * a general column holding one is not walked. */
static ray_t* items_mapped(ray_t* x) {
    if (!x) return NULL;
    if (q_splay_table_named(x)) return q_splay_named_map(x, NULL, NULL);
    if (x->type == RAY_DICT) {
        ray_t* k = items_mapped(ray_dict_keys(x));
        ray_t* v = k && RAY_IS_ERR(k) ? NULL : items_mapped(ray_dict_vals(x));
        if (v && RAY_IS_ERR(v)) { if (k) ray_release(k); return v; }
        if (!k && !v) return NULL;
        if (k && RAY_IS_ERR(k)) return k;
        if (!k) { k = ray_dict_keys(x); ray_retain(k); }
        if (!v) { v = ray_dict_vals(x); ray_retain(v); }
        return ray_dict_new(k, v);
    }
    if (x->type != RAY_LIST) return NULL;
    int64_t n = q_count(x);
    ray_t** e = (ray_t**)ray_data(x);
    ray_t* out = NULL;
    for (int64_t i = 0; i < n; i++) {
        ray_t* m = items_mapped(e[i]);
        if (m && RAY_IS_ERR(m)) { if (out) ray_release(out); return m; }
        if (!m && !out) continue;
        if (!out) {
            out = ray_list_new(n);
            for (int64_t j = 0; j < i && out && !RAY_IS_ERR(out); j++) out = ray_list_append(out, e[j]);
        }
        if (out && !RAY_IS_ERR(out)) out = ray_list_append(out, m ? m : e[i]);
        if (m) ray_release(m);
        if (!out || RAY_IS_ERR(out)) return out ? out : q_err(QE_OOM);
    }
    return out;
}

/* A dict whose keys hold partitioned tables, those mapped (owned); NULL when they hold none, or a RAY_ERROR. */
static ray_t* keys_mapped(ray_t* d) {
    ray_t* k = d->type == RAY_DICT ? items_mapped(ray_dict_keys(d)) : NULL;
    if (!k || RAY_IS_ERR(k)) return k;
    ray_t* v = ray_dict_vals(d);
    ray_retain(v);
    return ray_dict_new(k, v);
}

/* An argument that is a general list or a dict */
static int holds_items(ray_t** args, int64_t n) {
    for (int64_t i = 0; i < n; i++) if (args[i] && (args[i]->type == RAY_LIST || args[i]->type == RAY_DICT)) return 1;
    return 0;
}

/* Does fv at n arguments take the atomic lift?  On a TWO-VALENCE row `family` describes the DYAD (q_ops.c FAMILY
 * AUDIT, the `+` row note): a monad atomic in its own right (`-:` neg, `~:` not under Match's aggregate row) says
 * so on ITS recipe (QR_FN1A), and the monadic sibling of an atomic dyad (`+:` flip, `<:` iasc) reaches the kernel
 * whole — only a one-valence row lifts by family. */
static int lifts_atomic(const ray_t* fv, const q_op_t* row, int64_t n) {
    if (!row) return 0;
    int fam = q_registry_family(row) == Q_FAM_ATOMIC;
    if (n == 1) return fv->type == RAY_UNARY && (row->mon.atomic || (fam && row->dyad.kind == QK_NONE));
    return n == 2 && fv->type == RAY_BINARY && fam;
}

/* A projection no keyword owns (apply_inner's kernel probe, cover_fill) reaches its dyad through proj_call; filled
 * with what it holds, it lifts as the dyad does only while every bound value is a plain atom. */
static int proj_lifts_atomic(ray_t* fv, int64_t n) {
    ray_t** c = car_slots(fv);
    if (ray_block_len(fv) - 2 != 2 || q_registry_operand_row(fv)) return 0;
    int64_t open = 0;
    for (int64_t i = 0; i < 2; i++) {
        ray_t* s = c[2 + i];
        if (slot_open(s)) open++;
        else if (s->type >= 0 || s->type == -RAY_ENUM || s->type == -RAY_STR) return 0;
    }
    return open == n && lifts_atomic(c[0], row_unbox(c[1]), 2);
}

int q_eval_apply_lifts_atomic_at(ray_t* fv, const q_op_t* row, int64_t n, const q_op_t** out) {
    if (!fv || (n != 1 && n != 2)) return 0;
    *out = row;
    if (q_eval_apply_carrier_kind(fv) == Q_EVAL_CAR_PROJ) return proj_lifts_atomic(fv, n);
    if (!row) *out = q_registry_row_of(fv, n == 1 ? Q_MONADIC : Q_DYADIC);
    return lifts_atomic(fv, *out, n);
}

int q_eval_apply_lifts_atomic(ray_t* fv, int64_t n) {
    const q_op_t* row;
    return q_eval_apply_is_fnval(fv) && q_eval_apply_lifts_atomic_at(fv, NULL, n, &row);
}

/* A builtin applied to all its arguments: an enum pair's position space, then its family's lift, then the kernel. */
static ray_t* verb_apply(ray_t* fv, const q_op_t* row, ray_t** args, int64_t n) {
    /* a named kdb irregularity (IsItQ on q 5.0.20260723): Fill refuses a list x with an atom y */
    if (n == 2 && fv->type == RAY_BINARY && q_vecop_picks((ray_binary_fn)(uintptr_t)fv->i64) &&
        (is_coll(args[0]) || args[0]->type == RAY_ENUM) && ray_is_atom(args[1]))
        return q_err(QE_NYI);
    if (row && n == 2 && (q_enum_is(args[0]) || q_enum_is(args[1]))) {
        ray_t* er = enum_route(fv, row, args);
        if (er) return er;
    }

    if (lifts_atomic(fv, row, n))
        return n == 1 ? atomic1((ray_unary_fn)(uintptr_t)fv->i64, args[0])
                      : atomic2((ray_binary_fn)(uintptr_t)fv->i64, row, args[0], args[1]);

    q_family_t fam = q_registry_family(row);
    if (fam != Q_FAM_UNSET) {
        if (fam == Q_FAM_AGGREGATE) {
            /* a mean or a deviation reads values (ref/avg.md, ref/var.md), so it meets an enum as its symbols; a
             * fold of one item is that item */
            int means = row->nested == QNEST_MEAN || row->nested == QNEST_COLUMNS;
            if (means && (q_enum_is(args[0]) || q_enum_is(args[n - 1]))) return enum_meet_apply(fv, row, args, n, 1);
            /* the fold group folds `()` to `()`: a list with no type has no identity (owner ruling 2026-11-05,
             * #87); avg keeps `avg 0#0`, its SQL-compat 0n */
            if (n == 1 && row->nested == QNEST_FOLD && q_type_is_empty_list(args[0])) return ray_list_new(0);
            if (n == 1 && row->nested == QNEST_MEAN && q_type_is_empty_list(args[0])) {
                ray_t* e = q_type_empty(RAY_I64);
                ray_t* r = q_eval_apply(fv, row, &e, 1);
                ray_release(e);
                return r;
            }
            if (n == 1 && (is_container(args[0]) || agg_rank2(row, args[0])))
                return agg1(fv, row, args[0]);
            if (n == 2 && (is_container(args[0]) || is_container(args[1]) ||
                           (row->nested && (q_index_any_nested_item(args[0]) || q_index_any_nested_item(args[1])))))
                return agg2(fv, row, args[0], args[1]);
        } else if (fam == Q_FAM_MAP) {
            /* a map is uniform (maps.md:390): `sums ()` is `()` */
            if (n == 1 && q_type_is_empty_list(args[0])) return ray_list_new(0);
            if (n == 1 && (is_container(args[0]) ||
                           q_index_any_nested_item(args[0])))
                return map1(fv, row, NULL, args[0]);
            /* the dyadic m-window rows are window-then-data: lift on the DATA
             * with the window/decay ATOM held (`2 mmax d`, ref/max.md) */
            if (n == 2 && args[0]->type < 0 &&
                (is_container(args[1]) || q_index_any_nested_item(args[1])))
                return map1(fv, row, args[0], args[1]);
        } else if (fam == Q_FAM_INDEX) {
            /* as for `atomic`, a two-valence row's family describes the DYAD —
             * the monadic sibling (`#:` count, `_:` floor) derives no index */
            if (n == 1 && row->dyad.kind == QK_NONE && (is_container(args[0]) || args[0]->type == RAY_ENUM))
                return index_lift(fv, args, 1);
            if (n == 2 && (is_container(args[1]) || args[1]->type == RAY_ENUM) && q_type_is_int_atom(args[0]))
                return index_lift(fv, args, 2);
        }
    } else if (fv->attrs & RAY_FN_ATOMIC) {
        /* row-less atomic value (e.g. an each-operand): attr-driven lift */
        if (n == 1 && fv->type == RAY_UNARY &&
            (is_coll(args[0]) || is_container(args[0])))
            return atomic1((ray_unary_fn)(uintptr_t)fv->i64, args[0]);
        if (n == 2 && fv->type == RAY_BINARY &&
            (is_coll(args[0]) || is_coll(args[1]) ||
             is_container(args[0]) || is_container(args[1])))
            return atomic2((ray_binary_fn)(uintptr_t)fv->i64, row,
                           args[0], args[1]);
    }
    return call_kernel(fv, args, n);
}

static int all_given(ray_t** args, int64_t n) {
    for (int64_t i = 0; i < n; i++)
        if (!args[i]) return 0;
    return 1;
}

static int any_table(ray_t** args, int64_t n) {
    for (int64_t i = 0; i < n; i++)
        if (args[i]->type == RAY_TABLE) return 1;
    return 0;
}

/* a unary or binary builtin at its own rank, the iterator keywords' rows apart */
static int fixed_verb(ray_t* fv, const q_op_t* row, int64_t n) {
    return (fv->type == RAY_UNARY && n == 1) || (fv->type == RAY_BINARY && n == 2 && !(row && row->adverb_hof));
}

/* The keyword-HOF row a binary application routes to the native adverb arms by (finding 3): the row's and not its
 * q.q lambda value's, however the lambda was reached (infix, `.`, a variable).  NULL for any other application. */
static inline const q_op_t* hof_row(ray_t* fv, const q_op_t* row, q_car_kind_t kind, int64_t n) {
    if (n != 2) return NULL;
    /* a keyword-HOF lambda is q.q's, so boot-marked (asserted at registration): a user lambda skips the probe */
    if (!row && kind == Q_EVAL_CAR_LAMBDA && q_eval_apply_lambda_is_boot(fv)) row = q_registry_row_of(fv, Q_DYADIC);
    return row && row->adverb_hof && row->lex == QLEX_KW ? row : NULL;
}

/* two scalar atoms under an atomic dyad: no enum to route, no container to lift over */
static int atomic_scalars(const ray_t* fv, const q_op_t* row, ray_t** a, int64_t n) {
    return n == 2 && lifts_atomic(fv, row, 2) && a[0]->type < 0 && a[1]->type < 0 && a[0]->type != -RAY_ENUM &&
           a[1]->type != -RAY_ENUM;
}

static ray_t* apply_inner(ray_t* fv, const q_op_t* row, ray_t** args, int64_t n) {
    if (!fv || RAY_IS_ERR(fv)) return q_err(QE_TYPE);
    if (q_eval_interrupt_take()) {
        ray_t* stop = q_dbg_stop();
        if (stop) return stop;
    }
    if (n < 0 || n > APPLY_MAX_ARGS) return q_err(QE_RANK);
    q_car_kind_t kind = q_eval_apply_carrier_kind(fv);
    /* The commonest applications meet none of the laws below, so they leave here.  A lambda given exactly its
     * parameters, none elided, neither projects nor maps (an iterator keyword keeps the long way to its row); a
     * unary or binary builtin given every argument, no table among them, has no hole, projection or deferred
     * table to answer for and goes to its family's lift, or past it for two scalars. */
    if (kind == Q_EVAL_CAR_LAMBDA && n == rank_of(fv) && all_given(args, n) && !hof_row(fv, row, kind, n))
        return lambda_call(fv, args, n);
    if (fixed_verb(fv, row, n) && all_given(args, n) && !any_table(args, n) && !(q_splay_any_held() && holds_items(args, n))) {
        if (atomic_scalars(fv, row, args, n))
            return map_binary((ray_binary_fn)(uintptr_t)fv->i64, row, args[0], args[1]);
        return verb_apply(fv, row, args, n);
    }
    /* a keyword whose value is a composition or projection runs its row's kernel: recognised by the value, one index
     * probe (a derived function's is the adverb engine's own, by its operand's mono/mono_scan) */
    if ((kind == Q_EVAL_CAR_COMP || kind == Q_EVAL_CAR_PROJ) &&
        (n == 1 || n == 2) && args[0] && args[n - 1]) {
        q_valence_t val = n == 1 ? Q_MONADIC : Q_DYADIC;
        const q_op_t* krow = q_registry_row_of(fv, val);
        ray_t* k = q_registry_row_kernel_at(krow, val);
        if (k) {
            fv = k;
            row = krow;
            kind = Q_EVAL_CAR_NONE;
        }
    }
    int role = q_splay_any_held() && kind == Q_EVAL_CAR_NONE && row && all_given(args, n) && holds_items(args, n) ?
        items_role(row, args, n) : ITEMS_MOVED;
    if (role != ITEMS_MOVED) {
        ray_t* held[APPLY_MAX_ARGS];
        int64_t k = 0;
        for (int64_t i = 0; i < n; i++) {
            ray_t* m = role == ITEMS_KEYS ? keys_mapped(args[i]) : items_mapped(args[i]);
            if (m && RAY_IS_ERR(m)) {
                for (int64_t j = 0; j < i; j++) if (held[j] != args[j]) ray_release(held[j]);
                return m;
            }
            held[i] = m ? (k++, m) : args[i];
        }
        if (k) {
            ray_t* r = q_eval_apply_concrete(apply_inner(fv, row, held, n));
            for (int64_t i = 0; i < n; i++) if (held[i] != args[i]) ray_release(held[i]);
            return r;
        }
    }
    if (kind == Q_EVAL_CAR_NONE && shape_verb(row, n) == 2 && q_splay_table_named(args[0]))
        return q_splay_named_count(args[0]);         /* the partition counts .Q.pn caches (loading-db.md:306-317) */
    ray_t* mapped[APPLY_MAX_ARGS];
    ray_t* bad = NULL;
    int64_t nmapped = map_deferred(fv, row, kind, args, n, mapped, &bad);
    if (nmapped < 0) return bad;
    if (nmapped) {
        ray_t* r = q_eval_apply_concrete(apply_inner(fv, row, mapped, n));
        for (int64_t i = 0; i < n; i++) if (mapped[i] != args[i]) ray_release(mapped[i]);
        return r;
    }
    switch (kind) {
    case Q_EVAL_CAR_FOREIGN: return q_err(QE_TYPE);   /* 112h, but opaque: never callable */
    case Q_EVAL_CAR_ITER: return iter_call(fv, args, n);
    case Q_EVAL_CAR_PROJ: return proj_call(fv, args, n);
    case Q_EVAL_CAR_DERIV: {
        ray_t** c = car_slots(fv);
        /* a derived function has its map's rank (ref/maps.md), and any value applied short projects
         * (basics/application.md); an ambivalent Over/Scan/Each Prior reads -1 and keeps its unary form, and a
         * data operand is no map (`" "/:` is sv, `0x0\:` vs) */
        int64_t rank = q_eval_apply_is_fn(c[0]) ? rank_of(fv) : -1;
        if (rank >= 2 && n < rank) return q_eval_apply_proj_new(fv, NULL, args, n, rank);
        return q_adverb_apply((int)c[2]->i64, c[0], row_unbox(c[1]),
                                   args, n);
    }
    case Q_EVAL_CAR_NONE:
        if (!q_eval_apply_is_fnval(fv)) {
            /* bare ENGINE lambda (rayfall-defined .rfl values): base call */
            if (fv->type == RAY_LAMBDA) return call_lambda(fv, args, n);
            return noun_index(fv, args, n);
        }
        break;
    /* the rank/hole laws below run first for these; an elided or short composition projects ITSELF (pushed down
     * into the inner value it raised 'type) */
    case Q_EVAL_CAR_LAMBDA: case Q_EVAL_CAR_KFN: case Q_EVAL_CAR_VIEW: case Q_EVAL_CAR_COMP: break;
    }

    int64_t rank = rank_of(fv), holes = 0;
    /* basics/application.md:421: a lambda or foreign function (as q types it, so `til` too) given more than its
     * rank is 'rank, elided or not */
    if (rank >= 0 && n > rank && (q_builtins_type_num(fv) == 100 || q_builtins_type_num(fv) == 112))
        return q_err(QE_RANK);
    for (int64_t i = 0; i < n; i++)
        if (!args[i]) holes++;
    if (holes > 0) {
        if (rank < 0) rank = n;   /* vary/deriv: project at the called rank */
        return q_eval_apply_proj_new(fv, row, args, n, rank);
    }
    if (fv == q_registry_compose_value()) return compose_apply(args, n);
    if (rank >= 0 && n < rank) return q_eval_apply_proj_new(fv, row, args, n, rank);
    if (rank >= 0 && n > rank && fv->type != RAY_VARY) return q_err(QE_RANK);   /* a native's body answers for more */
    if (kind == Q_EVAL_CAR_COMP) return comp_call(fv, args, n);
    /* a manifest FNV overload matrix applied below its minimum rank PROJECTS
     * like any operator (kdb `?[x]` is `?[x;]`) */
    if (fv->type == RAY_VARY && n < 2 && fnv_matrix_value(fv)) {
        const q_op_t* vrow = row ? row : q_registry_row_of(fv, Q_DYADIC);
        return q_eval_apply_proj_new(fv, vrow, args, n, 2);
    }

    const q_op_t* hof = hof_row(fv, row, kind, n);
    if (hof) {
        int adv = q_adverb_hof_id(hof->adverb_hof);
        if (adv >= 0) {
            /* a list under the keyword is a unary value indexed item by item, never Case, which is the glyph's
             * `int'[…]` alone (owner witness 2026-10-09: `0 0 0 each til 3` is `0 0 0`; qcheck qc.q:533) */
            if (adv == 0 && args[1] && q_type_is_iter(args[0]))
                return q_adverb_each(args[0], NULL, args + 1, 1);
            const q_op_t* frow = NULL;
            if (q_eval_apply_is_fnval(args[0]))
                frow = q_registry_operand_row(args[0]);
            /* `f over x` IS `(f/) x` (ref/accumulators.md "Keywords scan and over"): derive, then apply */
            ray_t* d = q_eval_apply_deriv_new(adv, args[0], frow);
            if (RAY_IS_ERR(d)) return d;
            int was = strcmp(hof->adverb_hof, "parallel") ? -1 : q_env_secondary_enter(args[1]);
            ray_t* r = q_eval_apply(d, NULL, args + 1, 1);
            if (was >= 0) q_env_secondary_set(was);
            ray_release(d);
            return r;
        }
    }

    switch (kind) {
    case Q_EVAL_CAR_LAMBDA: return lambda_call(fv, args, n);
    case Q_EVAL_CAR_KFN: return q_kapi_invoke(fv, args, n);
    case Q_EVAL_CAR_NONE: case Q_EVAL_CAR_PROJ: case Q_EVAL_CAR_DERIV:
    case Q_EVAL_CAR_COMP: case Q_EVAL_CAR_ITER: case Q_EVAL_CAR_VIEW:
    case Q_EVAL_CAR_FOREIGN: break;   /* foreign answered 'type at the head */
    }

    return verb_apply(fv, row, args, n);
}

/* THE materialization dial (Future A default, materialization phase 1): every
 * verb/kernel application funnels through here, so forcing the result is what
 * makes phase 1 FULL materialization — no lazy handle ever becomes a q value.
 * Deleting the q_eval_apply_concrete call is exactly the phase-2 / Future B (partial
 * fusion) flip; the boundary seams then catch lazy at each observable edge. */
/* the ONE dispatch exit: the deepest apply to produce an error snapshots the
 * live frames here (and, under `\e 1`, suspends into the debugger) */
/* a polling kernel — a builtin, never a lambda or a derived function, whose body might have had effects — that saw
 * the signal bails with its own 'stop or the base's 'stop/'cancel and keeps no partial state */
static int abandoned(ray_t* fv, ray_t* r) {
    if (!q_eval_apply_is_fnval(fv) || !RAY_IS_ERR(r)) return 0;
    const char* c = q_err_class(r);
    return q_err_is(r, QE_STOP) || (c && !strcmp(c, "cancel")) || (c && !strcmp(c, "stop") && !q_err_is(r, QE_SIGNAL));
}

/* A kernel that ran through the signal stops here, while its frame is live: resuming keeps what it answered, or
 * re-runs the application a polling kernel abandoned (its arguments are intact). */
ray_t* q_eval_apply(ray_t* fv, const q_op_t* row, ray_t** args, int64_t n) {
    ray_t* r;
    for (;;) {
        r = q_eval_apply_concrete(apply_inner(fv, row, args, n));
        if (q_splay_fault_pending() && r && !RAY_IS_ERR(r)) {   /* a torn zip block, or a p# index its column denies */
            ray_release(r);
            r = q_err(QE_CORRUPT);
        }
        if (!q_eval_interrupt_take()) break;
        ray_t* stop = q_dbg_stop();
        if (!stop && !(r && abandoned(fv, r))) break;
        owned_drop(r);
        if (stop) { r = stop; break; }
    }
    if (r && RAY_IS_ERR(r)) return q_dbg_filter(r, fv, args, n);
    return r;
}

/* Only here is a hole an elision: an iterator, `.`/`@` and a callback hand theirs on as the value it is
 * (`(::)~/:1_value {x+y}[;1]` is 10b, kx-auth init.q:337). */
ray_t* q_eval_apply_written(ray_t* fv, const q_op_t* row, ray_t** args, int64_t n) {
    ray_t* elided[APPLY_MAX_ARGS];
    if (n <= APPLY_MAX_ARGS && hole_args(fv, args, n, elided)) args = elided;
    return q_eval_apply(fv, row, args, n);
}

/* ===== the public value-apply seam ======================================= */

int q_eval_apply_is_fn(ray_t* v) {
    q_car_kind_t kind = q_eval_apply_carrier_kind(v);
    return q_eval_apply_is_fnval(v) || v->type == RAY_LAMBDA ||
           (kind != Q_EVAL_CAR_NONE && kind != Q_EVAL_CAR_VIEW &&
            kind != Q_EVAL_CAR_FOREIGN);
}

/* Ambivalent-operator promotion for value-apply: a bare operator resolves to
 * its MONADIC registry value, so `("+";2;3)` hands the rank-1 head 2 args.
 * Swap to the same-spelling DYADIC sibling — but ONLY for wrapper values, whose
 * provenance is exact; a shared pass-through (monadic `#`==`count`) carries only
 * its first alias and could mis-route, so those (and monadic-only verbs) 'rank. */
static ray_t* apply_valence_sibling(ray_t* head, int64_t n, const q_op_t** row) {
    if (head->type == RAY_UNARY && n == 2) {
        q_provenance_t pv;
        if (q_registry_provenance(head, &pv) && pv.is_wrapper && pv.spelling) {
            ray_t* sib = q_registry_lookup_row(
                ray_sym_intern_runtime(pv.spelling, strlen(pv.spelling)),
                Q_DYADIC, row);
            if (sib && q_eval_apply_is_fnval(sib)) return sib;
        }
    }
    *row = q_registry_row_of(head, n == 1 ? Q_MONADIC : Q_DYADIC);
    return head;
}

static ray_t* apply_value(ray_t* head, ray_t** args, int64_t n) {
    if (!head || RAY_IS_ERR(head)) return q_err(QE_TYPE);
    if (q_view_is(head)) {                    /* applying a view applies its value */
        ray_t* dv = q_view_deref_borrowed(head);
        if (RAY_IS_ERR(dv)) return dv;
        ray_t* r = apply_value(dv, args, n);
        ray_release(dv);
        return r;
    }
    if (q_eval_apply_is_fn(head)) {
        const q_op_t* row = NULL;
        if (q_eval_apply_is_fnval(head)) head = apply_valence_sibling(head, n, &row);
        return q_eval_apply(head, row, args, n);
    }
    return noun_index(head, args, n);
}

/* nothing in the walker: an event-loop callback (a hook, a timer, a client's handler) — it runs in the callback window */
ray_t* q_eval_apply_value(ray_t* head, ray_t** args, int64_t n) {
    if (q_eval_active()) return apply_value(head, args, n);
    q_ctx_callback_begin();
    ray_t* r = apply_value(head, args, n);
    q_ctx_callback_end();
    return r;
}

/* A projection of head over args (C NULL = hole) CONSTRUCTED, never applied — the codec's seam: a decoder builds
 * values and runs none (docs/ipc-architecture.md).  A hole-less arg list is kdb's rank padding (`{x+y}[3]`); on a
 * head whose rank it meets, or a variadic, one slot of padding is added so the value is a projection whatever the
 * head. */
ray_t* q_eval_apply_proj_value(ray_t* head, ray_t** args, int64_t n) {
    if (!head || RAY_IS_ERR(head) || !q_eval_apply_is_fn(head)) return q_err(QE_DOMAIN);
    if (n < 0 || n >= APPLY_MAX_ARGS) return q_err(QE_RANK);
    int64_t rank = rank_of(head), holes = 0;
    for (int64_t i = 0; i < n; i++)
        if (!args[i]) holes++;
    if (!holes && !(rank > 0 && n < rank)) rank = n + 1;
    if (rank < n) rank = n;
    const q_op_t* row = q_eval_apply_is_fnval(head)
                            ? q_registry_row_of(head, rank == 1 ? Q_MONADIC : Q_DYADIC) : NULL;
    return q_eval_apply_proj_new(head, row, args, n, rank);
}

ray_t* q_eval_apply_call_sym(int64_t sym, ray_t** args, int64_t argc) {
    ray_t* f = q_env_resolve(sym);
    if (!f || RAY_IS_ERR(f)) {
        if (f) ray_error_free(f);
        return q_err_name_sym(sym);
    }
    ray_t* r = q_eval_apply_value(f, args, argc);
    ray_release(f);
    return r;
}

ray_t* q_eval_apply_call_name(const char* name, size_t n, ray_t** args, int64_t argc) {
    return q_eval_apply_call_sym(ray_sym_intern_runtime(name, n), args, argc);
}

/* Trap (ref/apply.md): on error, a callable/null catch applies to the error
 * text, a noun catch is returned as the value.  Consumes r; e borrowed.
 * QE_RETURN passes through UNTOUCHED — an explicit return is a successful
 * return, never trappable (@[{:42};0;{x}] is 42), and its payload must
 * survive to the lambda boundary that unwraps it. */
static ray_t* trap_catch(ray_t* r, ray_t* e) {
    if (!r || !RAY_IS_ERR(r)) return r;
    if (q_err_is(r, QE_RETURN)) return r;
    q_dbg_snapshot_clear();             /* a caught error's trace is spent */
    if (!q_eval_apply_is_fn(e) && !RAY_IS_NULL(e)) {
        q_err_drop();                   /* swallow the payload with the error */
        ray_error_free(r);
        ray_retain(e);
        return e;
    }
    ray_t* msg = q_err_take();          /* signal/name text, already a charv */
    if (!msg) {
        int64_t tn = 0;
        const char* tp = q_err_text(r, &tn);
        msg = ray_charv(tp ? tp : "", tn);
    }
    ray_error_free(r);
    if (!msg || RAY_IS_ERR(msg)) return msg ? msg : q_err(QE_OOM);
    ray_t* c = q_eval_apply_concrete(q_eval_apply(e, NULL, &msg, 1));
    ray_release(msg);
    return c;
}

/* .[h;();v;y]: Amend Entire; v's dyadic row, else NULL. */
static const q_op_t* amend_entire_row(ray_t** args, int64_t n, int dot) {
    if (!dot || n != 4 || !args[1] || args[1]->type != RAY_LIST || q_count(args[1]) != 0) return NULL;
    return q_registry_row_of(args[2], Q_DYADIC);
}

/* v the dyadic glyph `verb` */
static int amend_entire_with(ray_t** args, int64_t n, int dot, const char* verb) {
    const q_op_t* rep = amend_entire_row(args, n, dot);
    return rep && rep == q_ops_find(verb, 1);
}

/* Amend Entire of a handle with a data kernel v is v[d;y] (ref/amend.md:66), d parked by the name lift and offered
 * to v (containers-architecture.md Modify in place); an enum d keeps the amend home's own law.  Consumes *d on
 * success as the store does.  NULL: not that, or v's error dropped — *d is the caller's, where a failed grow left
 * it, for the store to raise it. */
static ray_t* amend_entire_given(ray_t** d, ray_t** args, int64_t n, int dot) {
    const q_op_t* row = ray_is_atom(*d) || (*d)->type == RAY_ENUM ? NULL : amend_entire_row(args, n, dot);
    if (!q_eval_apply_data_kernel(args[2], row, 2)) return NULL;
    ray_t* av[2] = { *d, args[3] };
    q_eval_give_t parked = { NULL, NULL, 1 };
    int was = q_index_in_place(row == q_ops_find(",", 1));
    ray_t* r = q_eval_apply_given(args[2], row, av, 2, &parked);
    q_index_in_place(was);
    if (r && av[0]) ray_release(av[0]);
    *d = av[0];
    return r;
}

/* Name-form amend, gated by the manifest name_lift flag — NEVER by
 * sym-sniffing in verb bodies (sym atoms are legal data).  The env's ref is
 * STOLEN for the call so a sole global amends IN PLACE (ref/amend.md handle
 * d: "modifies the item/s of its reference, and returns the handle");
 * correctness never depends on the steal — rc decides at store time.  A
 * mid-amend error restores the binding.  NULL = the form is not lifted. */
static ray_t* name_lift(const q_op_t* row, ray_t** args, int64_t n, int dot) {
    if (!row || !row->name_lift || !args[0] || args[0]->type != -RAY_SYM)
        return NULL;
    q_sym_kind kind = q_handles_sym_kind(args[0]);
    if (kind == Q_SYM_PROCESS) return q_err(QE_TYPE);   /* a process holds no data to amend */
    if (kind == Q_SYM_PATH) {
        /* Amend on a file (ref/amend.md; kb/performance-tips.md:151-152): Amend Entire `,` appends and `:` sets;
         * `:` at the null symbol sets the folder (`` ` sv x,` ``, dbmaint.q add1table); any other amend reads the
         * file, amends and writes it back — a directory's one column file. */
        if (amend_entire_with(args, n, dot, ",")) return q_wirefile_append(args[0], args[3]);
        if (amend_entire_with(args, n, dot, ":")) return q_io_set(args[0], args[3]);
        const char* ps; size_t pn;
        if (q_handles_pq_of(args[0], &ps, &pn) != Q_PQ_NONE) return q_err(QE_NYI);   /* a provider coordinate is no file */
        if (!dot && n == 4 && q_type_is_null_sym(args[1]) && q_registry_row_of(args[2], Q_DYADIC) == q_ops_find(":", 1))
            return q_io_set_dir(args[0], args[3]);
        return q_wirefile_amend(args, n, dot);
    }
    int64_t id = args[0]->i64;
    if (q_env_writable(id) != RAY_OK) return q_env_err(RAY_ERR_NOUPDATE);   /* before the amend's function runs */
    ray_t* cur = q_env_handle_peek(id);              /* borrowed, at the session `\d`; a write loads no library */
    int stole = 0;
    if (amend_entire_with(args, n, dot, ":") && !q_env_ns_exists(id)) {   /* reads no old value, so a mapped one too */
        ray_err_t e = q_env_handle_set(id, args[3]);
        if (e != RAY_OK) return q_env_err(e);
        ray_retain(args[0]);
        return args[0];
    }
    if (q_splay_table_path(cur)) return q_err(QE_SPLAY);   /* a mapped global takes no write (kb/splayed-tables.md:350) */
    if (cur && !RAY_IS_ERR(cur)) {
        ray_retain(cur);                             /* the consumable ref */
        stole = q_env_handle_take(id, cur);          /* env drops its ref */
    } else if (q_env_ns_exists(id)) {
        cur = q_env_ns_view(id);       /* owned namespace dict: amend, rebind */
        if (!cur) return q_err(QE_DOMAIN);
    } else {
        return q_err(QE_DOMAIN);                     /* not a handle */
    }
    ray_t* y = n == 4 ? args[3] : NULL;
    int was = q_index_in_place(1);
    ray_t* r = stole ? amend_entire_given(&cur, args, n, dot) : NULL;
    if (!r) r = dot ? q_index_amend_dot(cur, args[1], args[2], y)
                    : q_index_amend_at(cur, args[1], args[2], y);
    q_index_in_place(was);
    if (!r || RAY_IS_ERR(r)) {
        if (stole) q_env_handle_bind(id, cur);       /* restore the binding */
        ray_release(cur);
        return r ? r : q_err(QE_TYPE);
    }
    ray_err_t e = q_env_handle_set(id, r);           /* retains */
    ray_release(r);
    if (e != RAY_OK) return q_env_err(e);
    ray_retain(args[0]);
    return args[0];                                  /* the handle comes back */
}

/* args[0] is the store's: consumed on success, left to the caller on error */
static ray_t* amend_store(ray_t** args, int64_t n, int dot) {
    ray_t* y = n == 4 ? args[3] : NULL;
    ray_t* r = dot ? q_index_amend_dot(args[0], args[1], args[2], y)
                   : q_index_amend_at(args[0], args[1], args[2], y);
    return r ? r : q_err(QE_TYPE);
}

/* value-form amend: PURE — the retain forces the store to path-copy, so the
 * caller's d is atomically intact even on error */
static ray_t* amend_value(ray_t** args, int64_t n, int dot) {
    ray_t* l = name_lift(q_ops_find(dot ? "." : "@", 1), args, n, dot);
    if (l) return l;
    ray_retain(args[0]);
    ray_t* r = amend_store(args, n, dot);
    if (RAY_IS_ERR(r)) ray_release(args[0]);
    return r;
}

/* `@[;;:;]`: Amend projected with its first slot open, so the accumulator still lands in d.  A keyword whose value
 * is such a projection (`upsert`) answers through its own kernel, so it is not this shape. */
static ray_t* amend_proj_head(ray_t* proj, ray_t** args, int64_t* n, ray_t** merged) {
    ray_t** c = car_slots(proj);
    int64_t rank = ray_block_len(proj) - 2, ai = 0;
    const q_op_t* row = q_registry_operand_row(proj);
    if (!row) row = row_unbox(c[1]);
    if ((rank != 3 && rank != 4) || !slot_open(c[2]) || (row && row != q_ops_find("@", 1) && row != q_ops_find(".", 1)))
        return NULL;
    for (int64_t i = 0; i < rank; i++) merged[i] = slot_open(c[2 + i]) && ai < *n ? args[ai++] : c[2 + i];
    if (ai != *n) return NULL;
    *n = rank;
    return c[0];
}

/* what an application given its own args[0] answers: the error seen while that argument is alive, then released */
static ray_t* owned_result(ray_t* r, ray_t* fv, ray_t** args, int64_t n) {
    if (RAY_IS_ERR(r)) {
        r = q_dbg_filter(r, fv, args, n);
        ray_release(args[0]);
        return r;
    }
    r = q_eval_apply_concrete(r);
    if (!q_splay_fault_pending() || RAY_IS_ERR(r)) return r;
    ray_release(r);
    return q_err(QE_CORRUPT);
}

/* Assign applies nothing, so the store can neither run q code nor stop in the debugger while a binding is given up */
static int amend_assigns(ray_t** args, int64_t n) {
    return n == 4 && q_registry_row_of(args[2], Q_DYADIC) == q_ops_find(":", 1);
}

ray_t* q_eval_apply_amend_owned(ray_t* fv, ray_t** args, int64_t n, int64_t local) {
    ray_t* merged[4];
    if (q_eval_apply_carrier_kind(fv) == Q_EVAL_CAR_PROJ) {
        fv = amend_proj_head(fv, args, &n, merged);
        if (!fv) return NULL;
        args = merged;
    }
    if (fv->type != RAY_VARY || !q_eval_apply_is_fnval(fv) || (n != 3 && n != 4) || q_eval_stop_pending) return NULL;
    ray_vary_fn f = (ray_vary_fn)(uintptr_t)fv->i64;
    if (f != q_eval_at_wrap && f != q_eval_dot_wrap) return NULL;
    for (int64_t i = 0; i < n; i++)
        if (!args[i] || Q_IS_HOLE(args[i]) || (args[i]->type == RAY_TABLE && q_splay_table_deferred(args[i]))) return NULL;
    if (ray_is_atom(args[0])) return NULL;                 /* Trap, or a handle the name lift owns */
    int parked = local >= 0 && amend_assigns(args, n) && q_env_local_take(local, args[0]);
    ray_t* r = amend_store(args, n, f == q_eval_dot_wrap);
    if (parked && RAY_IS_ERR(r)) q_env_local_set(local, args[0]);
    return owned_result(r, fv, args, n);
}

int q_eval_apply_last_statement(const ray_t* node) {
    ray_t* lam = q_dbg_frame_top();
    if (q_eval_apply_carrier_kind(lam) != Q_EVAL_CAR_LAMBDA) return 0;
    ray_t* body = car_slots(lam)[1];
    int64_t nb = q_count(body);
    return nb > 0 && ((ray_t**)ray_data(body))[nb - 1] == node;
}

ray_t* q_eval_apply_lambda_owned(ray_t* fv, ray_t** args, int64_t n) {
    if (q_eval_apply_carrier_kind(fv) != Q_EVAL_CAR_LAMBDA || n < 1 || n != rank_of(fv) || !all_given(args, n) ||
        hof_row(fv, NULL, Q_EVAL_CAR_LAMBDA, n) || car_slots(fv)[LAM_PATS] || q_eval_stop_pending)
        return NULL;
    return owned_result(lambda_run(fv, args, n, 1), fv, args, n);
}

typedef struct { ray_t** slot; uintptr_t fn; q_eval_give_t* give; int64_t ctx; } given_t;
static _Thread_local given_t g_given;
_Thread_local int q_eval_apply_giving;
_Thread_local int q_eval_apply_offered;

int q_eval_apply_data_kernel(ray_t* fv, const q_op_t* row, int64_t n) {
    return fv && row && fixed_verb(fv, row, n) && row->deterministic && !row->sideeffect &&
           q_registry_family(row) == Q_FAM_STRUCTURAL;
}

int q_eval_apply_offers(const ray_t* x, void* fn) {
    return g_given.slot && *g_given.slot == x && g_given.fn == (uintptr_t)fn && !x->mmod &&
           !(x->attrs & (RAY_ATTR_ARENA | RAY_ATTR_SLICE));
}

/* The park is the kernel's to ask for, so an application no kernel answers in place is the ordinary one.  While the
 * binding is parked no interrupt is taken: the kernel may hold x's only reference, and q_eval_apply would drop its
 * answer, or the caller's retry swallow the 'stop. */
ray_t** q_eval_apply_gives(const ray_t* x, void* fn) {
    given_t* g = &g_given;
    if (!q_eval_apply_offers(x, fn)) return NULL;
    if (!g->give->parked && x->rc == 2 && (g->give->parked = g->give->park(g->give->ctx, *g->slot))) {
        g->ctx = q_dbg_trap_enter();
        q_eval_apply_giving++;
    }
    return g->give->parked && x->rc == 1 ? g->slot : NULL;
}

/* While a binding is parked an error is caught as Trap catches one, so nothing stops in the debugger: the caller's
 * ordinary application raises it again with the name bound.  An argument q code reads (a provider's table, a mapped
 * or deferred one) is offered to no kernel, nor is any beside a y whose read can fault once x is written: a mapped
 * vector, or a container while a splay is held. */
ray_t* q_eval_apply_given(ray_t* fv, const q_op_t* row, ray_t** args, int64_t n, q_eval_give_t* give) {
    for (int64_t i = 0; i < n; i++) {
        ray_t* a = args[i];
        if (!a || Q_IS_HOLE(a) || (a->type == RAY_DICT && q_provider_carrier_is(a)) ||
            (a->type == RAY_TABLE && (q_splay_table_deferred(a) || q_splay_table_path(a))) ||
            (i && (a->mmod || (q_splay_any_held() && (is_container(a) || a->type == RAY_LIST)))))
            return NULL;
    }
    ray_t* own = args[0];
    given_t outer = g_given;
    g_given = (given_t){ &own, (uintptr_t)fv->i64, give, give->parked ? q_dbg_trap_enter() : 0 };
    q_eval_apply_giving += give->parked;
    q_eval_apply_offered++;
    ray_t* r = q_eval_apply(fv, row, args, n);
    q_eval_apply_offered--;
    int64_t ctx = g_given.ctx;
    g_given = outer;
    args[0] = own;
    if (!give->parked) return r;
    q_eval_apply_giving--;
    q_dbg_trap_exit(ctx, r);
    if (!RAY_IS_ERR(r)) return r;
    assert(own);
    q_dbg_snapshot_clear();
    q_err_drop();
    ray_error_free(r);
    return NULL;
}

/* ref/apply.md Amend: d is a list or dictionary, or a handle to one; any other head (an atom, a function, a
 * process handle) is Trap's f, applied — `@[1b;`x;0b]` answers the catch (owner ruling 2026-09-16). */
static int amend_head(ray_t* d) {
    if (d->type == -RAY_SYM) return q_handles_sym_kind(d) != Q_SYM_PROCESS;
    return !ray_is_atom(d);
}

/* `@` — the overload matrix (ref/apply.md + ref/amend.md): 2 args Apply At /
 * Index At; 3 args on a non-amendable head Trap At; 3-4 args on a data head
 * Amend At (machinery: ops/q_index.c; a sym-atom d name-lifts). */
ray_t* q_eval_at_wrap(ray_t** args, int64_t n) {
    if (n == 2) return q_eval_apply_concrete(q_eval_apply_value(args[0], &args[1], 1));
    if (n == 3 && !amend_head(args[0])) {
        int64_t ctx = q_dbg_trap_enter();   /* error-trap mode 0 inside the trap */
        ray_t* r = q_eval_apply_concrete(q_eval_apply_value(args[0], &args[1], 1));
        q_dbg_trap_exit(ctx, r);
        return trap_catch(r, args[2]);
    }
    if (n == 3 || n == 4) return amend_value(args, n, 0);
    return q_err(QE_RANK);
}

/* `.` — 2 args: a callable spread-applies over the rhs list — anything
 * positionally indexable, so a table's ROWS spread and a dict is 'type (owner
 * ruling 2026-09-17) — and a noun depth-indexes (m . 1 2 is m[1;2]); 3 args
 * non-amendable head Trap; 3-4 args data head Amend (i is the path list). */
ray_t* q_eval_dot_wrap(ray_t** args, int64_t n) {
    if (n == 3 && !amend_head(args[0])) {
        int64_t ctx = q_dbg_trap_enter();
        ray_t* r = q_eval_dot_wrap(args, 2);
        q_dbg_trap_exit(ctx, r);
        return trap_catch(r, args[2]);
    }
    if (n == 3 || n == 4) return amend_value(args, n, 1);
    if (n != 2) return q_err(QE_RANK);
    ray_t* rows = q_splay_deferred_map(args[1], NULL);   /* a deferred table's ROWS spread: mapped for the spread */
    if (rows && !RAY_IS_ERR(rows)) {
        ray_t* spread[2] = { args[0], rows };
        ray_t* r = q_eval_dot_wrap(spread, 2);
        ray_release(rows);
        return r;
    }
    if (rows) return rows;
    ray_t* a = args[1];
    if (!a || (!ray_is_vec(a) && a->type != RAY_LIST && a->type != RAY_TABLE && a->type != RAY_ENUM))
        return q_err(QE_TYPE);
    int64_t k = q_count(a);
    if (k < 1 || k > 8) return q_err(QE_RANK);
    ray_t* av[8];
    for (int64_t i = 0; i < k; i++) {
        av[i] = q_index_elem_at(a, i);            /* owned */
        if (!av[i] || RAY_IS_ERR(av[i])) {
            ray_t* err = av[i];
            for (int64_t j = 0; j < i; j++) ray_release(av[j]);
            return err ? err : q_err(QE_TYPE);
        }
    }
    ray_t* r = q_eval_apply_concrete(q_eval_apply_value(args[0], av, k));
    for (int64_t j = 0; j < k; j++) ray_release(av[j]);
    return r;
}

/* ===== truthiness (THE one home — owner ruling 2026-07-15) ===============
 * materialize -> exclude float/real (ref/if.md: "an atom of integral type")
 * -> cast with the SAME fn `"b"$` uses -> boolean ATOM = decided; else 'type.
 * Only 0 is false; nulls cast to 1b.  CONSUMES v. */
int q_eval_apply_truthy(ray_t* v, ray_t** err) {
    *err = NULL;
    if (!v) { *err = q_err(QE_TYPE); return 0; }
    v = q_eval_apply_concrete(v);                     /* boundary seam: truthiness */
    if (RAY_IS_ERR(v)) { *err = v; return 0; }
    if (v->type == -RAY_BOOL) {                       /* what a comparison answers: the cast would return it */
        int go = v->b8 != 0;
        ray_release(v);
        return go;
    }
    int8_t t = v->type < 0 ? (int8_t)-v->type : v->type;
    if (t == RAY_F64 || t == RAY_F32) {
        ray_release(v);
        *err = q_err(QE_TYPE);
        return 0;
    }
    ray_t* b = q_dollar_cast(RAY_BOOL, v);
    ray_release(v);
    if (!b || RAY_IS_ERR(b)) { *err = b ? b : q_err(QE_TYPE); return 0; }
    if (b->type != -RAY_BOOL) { ray_release(b); *err = q_err(QE_TYPE); return 0; }
    int go = b->b8 != 0;
    ray_release(b);
    return go;
}

/* ===== carrier read-out (display renders in q_fmt; slots stay opaque) ==== */

int q_eval_apply_deriv_adv(ray_t* v) {
    return q_eval_apply_carrier_kind(v) == Q_EVAL_CAR_DERIV
               ? (int)car_slots(v)[2]->i64 : -1;
}

const char* q_eval_apply_car_head_name(ray_t* v) {
    q_car_kind_t kind = q_eval_apply_carrier_kind(v);
    if (kind != Q_EVAL_CAR_DERIV && kind != Q_EVAL_CAR_PROJ) return NULL;
    const q_op_t* row = row_unbox(car_slots(v)[1]);
    ray_t* h = car_slots(v)[0];
    /* a kdb primitive shows its glyph whichever keyword row carries it (`|[1;]`, not `or[1;]`) */
    if (row && h->type != RAY_QFN && q_registry_kdb_op_of(h, NULL) >= 0) return NULL;
    return row ? row->name : NULL;
}

ray_t* q_eval_apply_car_head(ray_t* v) {
    q_car_kind_t kind = q_eval_apply_carrier_kind(v);
    if (kind == Q_EVAL_CAR_DERIV || kind == Q_EVAL_CAR_PROJ ||
        kind == Q_EVAL_CAR_COMP)
        return car_slots(v)[0];
    return NULL;
}

ray_t* q_eval_apply_comp_inner(ray_t* v) {
    return q_eval_apply_carrier_kind(v) == Q_EVAL_CAR_COMP
               ? car_slots(v)[1] : NULL;
}

int64_t q_eval_apply_proj_nslots(ray_t* v) {
    return q_eval_apply_carrier_kind(v) == Q_EVAL_CAR_PROJ ? ray_block_len(v) - 2
                                                           : 0;
}

ray_t* q_eval_apply_proj_arg(ray_t* v, int64_t i) {
    return q_eval_apply_carrier_kind(v) == Q_EVAL_CAR_PROJ
               ? car_slots(v)[2 + i] : NULL;
}
