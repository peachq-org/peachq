/*
 *   Copyright (c) 2025-2026 Anton Kundenko <singaraiona@gmail.com>
 *   All rights reserved.

 *   Permission is hereby granted, free of charge, to any person obtaining a copy
 *   of this software and associated documentation files (the "Software"), to deal
 *   in the Software without restriction, including without limitation the rights
 *   to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 *   copies of the Software, and to permit persons to whom the Software is
 *   furnished to do so, subject to the following conditions:

 *   The above copyright notice and this permission notice shall be included in all
 *   copies or substantial portions of the Software.

 *   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *   IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *   FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *   AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *   LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *   OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *   SOFTWARE.
 */

#include "lang/eval.h"
#include "core/runtime.h"
#include "lang/internal.h"
#include "lang/env.h"
#include "core/types.h"
#include "ops/ops.h"
#include "ops/temporal.h"
#include "ops/idxop.h"
#include "ops/linkop.h"
#include "table/sym.h"
#include "vec/vec.h"            /* ray_check_null_invariant (DEBUG null-model gate) */
#include "core/profile.h"
#include "mem/heap.h"
#include "mem/sys.h"
/* ray_lang_print, ray_cast_fn, etc. moved to ops/builtins.c */
/* ray_error() is declared in <rayforce.h> (included via eval.h) */

#include <string.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <signal.h>
#include <time.h>

/* Maximum recursion depth for ray_eval() to prevent stack overflow.
 * The depth counter lives on the per-thread VM (__VM->eval_depth). */
#define RAY_EVAL_MAX_DEPTH 512

typedef struct {
    const ray_t* vec;
    const void* data;
    int64_t len;
    int8_t type;
    uint8_t attrs;
    int is_f64;
    int64_t sum_i;
    double sum_f;
} affine_sum_cache_entry_t;

#define AFFINE_SUM_CACHE_N 16
static _Thread_local affine_sum_cache_entry_t affine_sum_cache[AFFINE_SUM_CACHE_N];
static _Thread_local uint8_t affine_sum_cache_n = 0;

static void affine_sum_cache_clear(void) {
    affine_sum_cache_n = 0;
}

/* Shared interrupt flag checked by the engine and q. */
static volatile sig_atomic_t g_eval_interrupted = 0;

void ray_request_interrupt(void)      { g_eval_interrupted = 1; }
void ray_clear_interrupt(void)        { g_eval_interrupted = 0; }
bool ray_interrupted(void)            { return g_eval_interrupted != 0; }

/* Legacy internal names — thin wrappers kept for existing callers. */
void ray_eval_request_interrupt(void) { ray_request_interrupt(); }
void ray_eval_clear_interrupt(void)   { ray_clear_interrupt(); }
int  ray_eval_is_interrupted(void)    { return ray_interrupted(); }

/* ══════════════════════════════════════════
 * Restricted-mode check
 * ══════════════════════════════════════════ */

void ray_eval_set_restricted(bool on) { if (__VM) __VM->restricted = on; }
bool ray_eval_get_restricted(void)    { return __VM && __VM->restricted; }
void ray_eval_set_blocked(bool on)    { if (__VM) __VM->blocked = on; }
bool ray_eval_get_blocked(void)       { return __VM && __VM->blocked; }

static inline bool fn_is_restricted(ray_t* fn_obj) {
    return __VM->restricted && (fn_obj->attrs & RAY_FN_RESTRICTED);
}

static ray_t* materialize_owned_args(ray_t** args, int64_t n) {
    for (int64_t i = 0; i < n; i++) {
        if (!args[i] || !ray_is_lazy(args[i])) continue;

        args[i] = ray_lazy_materialize(args[i]); /* consumes owned ref */
        if (!args[i] || RAY_IS_ERR(args[i])) {
            ray_t* err = args[i] ? args[i] : ray_error("type", NULL);
            args[i] = NULL;
            for (int64_t j = 0; j < n; j++) {
                if (args[j]) ray_release(args[j]);
                args[j] = NULL;
            }
            return err;
        }
    }
    return NULL;
}

static int64_t numeric_atom_i64(ray_t* x) {
    switch (x->type) {
    case -RAY_I64:
    case -RAY_TIMESTAMP:
    case -RAY_TIMESPAN:
    case -RAY_SYM:
        return x->i64;
    case -RAY_I32:
    case -RAY_DATE:
    case -RAY_TIME:
    case -RAY_MONTH:
    case -RAY_MINUTE:
    case -RAY_SECOND:
        return x->i32;
    case -RAY_I16:
        return x->i16;
    case -RAY_BYTE_ONLY:
    case -RAY_BOOL:
        return x->u8;
    default:
        return (int64_t)as_f64(x);
    }
}

static ray_t* materialize_owned_value(ray_t* x) {
    if (x && ray_is_lazy(x))
        x = ray_lazy_materialize(x);
    return x;
}

static int affine_sum_cache_lookup(ray_t* vec, affine_sum_cache_entry_t* out) {
    const void* data = ray_data(vec);
    for (uint8_t i = 0; i < affine_sum_cache_n; i++) {
        affine_sum_cache_entry_t* e = &affine_sum_cache[i];
        if (e->vec == vec && e->data == data && e->len == vec->len &&
            e->type == vec->type && e->attrs == vec->attrs) {
            *out = *e;
            return 1;
        }
    }
    return 0;
}

static void affine_sum_cache_store(ray_t* vec, const affine_sum_cache_entry_t* in) {
    if (affine_sum_cache_n >= AFFINE_SUM_CACHE_N) return;
    affine_sum_cache[affine_sum_cache_n++] = *in;
}

static ray_t* try_sum_affine_expr(ray_t* expr, int* handled) {
    *handled = 0;
    if (!expr || expr->type != RAY_LIST || ray_len(expr) != 3)
        return NULL;
    ray_t** e = (ray_t**)ray_data(expr);
    if (!e[0] || e[0]->type != -RAY_SYM)
        return NULL;
    ray_t* name = ray_sym_str(e[0]->i64);
    if (!name || ray_str_len(name) != 1 || ray_str_ptr(name)[0] != '+')
        return NULL;

    ray_t* vec_expr = NULL;
    ray_t* c_expr = NULL;
    if (ray_is_atom(e[1]) && is_numeric(e[1])) {
        c_expr = e[1];
        vec_expr = e[2];
    } else if (ray_is_atom(e[2]) && is_numeric(e[2])) {
        vec_expr = e[1];
        c_expr = e[2];
    } else {
        return NULL;
    }

    ray_t* vec = ray_eval(vec_expr);
    if (!vec || RAY_IS_ERR(vec))
        return vec ? vec : ray_error("type", NULL);
    vec = materialize_owned_value(vec);
    if (!vec || RAY_IS_ERR(vec))
        return vec ? vec : ray_error("type", NULL);
    if (!ray_is_vec(vec)) {
        ray_release(vec);
        *handled = 0;
        return NULL;
    }
    if (vec->attrs & RAY_ATTR_HAS_NULLS) {
        ray_release(vec);
        *handled = 0;
        return NULL;
    }

    *handled = 1;
    affine_sum_cache_entry_t ce;
    if (!affine_sum_cache_lookup(vec, &ce)) {
        ray_t* sum = ray_sum_fn(vec);
        if (!sum || RAY_IS_ERR(sum)) {
            ray_release(vec);
            return sum ? sum : ray_error("type", NULL);
        }
        sum = materialize_owned_value(sum);
        if (!sum || RAY_IS_ERR(sum)) {
            ray_release(vec);
            return sum ? sum : ray_error("type", NULL);
        }

        memset(&ce, 0, sizeof(ce));
        ce.vec = vec;
        ce.data = ray_data(vec);
        ce.len = vec->len;
        ce.type = vec->type;
        ce.attrs = vec->attrs;
        ce.is_f64 = (sum->type == -RAY_F64);
        if (ce.is_f64) ce.sum_f = as_f64(sum);
        else           ce.sum_i = numeric_atom_i64(sum);
        ray_release(sum);
        affine_sum_cache_store(vec, &ce);
    }

    int64_t n = vec->len;
    ray_release(vec);
    if (ce.is_f64 || c_expr->type == -RAY_F64) {
        double base = ce.is_f64 ? ce.sum_f : (double)ce.sum_i;
        double out = base + as_f64(c_expr) * (double)n;
        return make_f64(out);
    }
    int64_t out = ce.sum_i + numeric_atom_i64(c_expr) * n;
    return make_i64(out);
}

/* ══════════════════════════════════════════
 * Error handling: try / raise
 * ══════════════════════════════════════════ */

/* The pending (raise x) value lives on the per-thread VM
 * (__VM->raise_val) — it must survive the unwind across any number of
 * nested evaluations on this thread's stack. */

/* (raise value) — raise an error with the given value */
ray_t* ray_raise_fn(ray_t* val) {
    if (__VM->raise_val) ray_release(__VM->raise_val);
    ray_retain(val);
    __VM->raise_val = val;
    return ray_error("domain", NULL);
}

/* Dispatch a `try` handler value against the error value.  A *callable*
 * handler (a lambda or a unary builtin) is invoked with the error and its
 * result returned; ANY other value is returned as-is as a fallback result.
 *
 * The fallback form exists because Rayfall lambdas do not capture closures,
 * so a handler lambda `(fn [e] outer)` cannot see an outer binding.  Passing
 * the value directly — evaluated in the current scope — is the only way to
 * surface an outer variable from the failure branch:
 *     ((fn [data] (try (raise "x") data)) 123)  ->  123
 *
 * Borrows both `handler` and `err_val`; returns a new owned ref. */
ray_t* ray_try_handle(ray_t* handler, ray_t* err_val) {
    if (handler->type == RAY_LAMBDA || handler->type == RAY_UNARY)
        return call_fn1(handler, err_val);   /* borrows err_val */
    ray_retain(handler);
    return handler;                          /* fallback value */
}

/* (try expr handler) — evaluate expr; on error, dispatch the (evaluated)
 * handler via ray_try_handle (callable → invoked with the error value;
 * otherwise returned as a fallback value).
 * Special form: receives unevaluated args. */
ray_t* ray_try_fn(ray_t* expr, ray_t* handler_expr) {
    ray_t* result = ray_eval(expr);
    if (!RAY_IS_ERR(result)) return result;

    /* Get error value (set by raise, or default for runtime errors) */
    ray_t* err_val = __VM->raise_val;
    __VM->raise_val = NULL;
    if (!err_val) err_val = make_i64(0);

    /* Evaluate handler expression (in the current scope) */
    ray_t* handler = ray_eval(handler_expr);
    if (RAY_IS_ERR(handler)) {
        ray_release(err_val);
        return handler;
    }

    ray_t* handler_result = ray_try_handle(handler, err_val);
    ray_release(err_val);
    ray_release(handler);
    return handler_result;
}

/* ══════════════════════════════════════════
 * FN_ATOMIC auto-mapping helpers
 * ══════════════════════════════════════════ */

/* Convert a typed vector to a boxed list.  If already a list, retains
 * and returns it directly.  Caller owns the returned object. */
ray_t* to_boxed_list(ray_t* x) {
    if (!x || RAY_IS_ERR(x)) return x;
    if (x->type == RAY_LIST) { ray_retain(x); return x; }
    if (!ray_is_vec(x)) return ray_error("type", "to_boxed_list: expected a vector or list, got %s", ray_type_name(x->type));

    int64_t len = ray_len(x);
    ray_t* list = ray_alloc(len * sizeof(ray_t*));
    if (!list) return ray_error("oom", NULL);
    list->type = RAY_LIST;
    list->len = len;
    ray_t** dst = (ray_t**)ray_data(list);

    for (int64_t i = 0; i < len; i++) {
        int alloc = 0;
        dst[i] = collection_elem(x, i, &alloc);
        if (RAY_IS_ERR(dst[i])) {
            /* Trim len to the initialized prefix so the list free
             * releases exactly dst[0..i) — leaving len at the full
             * length would re-release them and then touch the
             * uninitialized tail. */
            ray_t* err = dst[i];
            list->len = i;
            ray_release(list);
            return err;
        }
        /* collection_elem always allocates for typed vecs, so ownership transfers */
    }
    return list;
}

/* Unbox a typed vector argument to a boxed list for use in builtins.
 * Sets *_bx to the allocated boxed list (caller must release) or NULL.
 * Returns the (possibly converted) argument, or an error. */
ray_t* unbox_vec_arg(ray_t* x, ray_t** _bx) {
    *_bx = NULL;
    if (x && !RAY_IS_ERR(x) && ray_is_vec(x)) {
        *_bx = to_boxed_list(x);
        return *_bx;
    }
    return x;
}

/* Construct a zero-valued owned atom matching the element type of a
 * vector (typed or RAY_LIST).  Used only for empty-collection type
 * probing by the atomic-map helpers: it lets us invoke a binary or
 * unary `fn` with a representative scalar so the result's output
 * type is observable even when the input has no elements.
 *
 * Symbol / string / GUID columns must produce atoms of their own
 * element type — falling back to i64(0) for those would make, e.g.,
 * `(== empty_sym_col 'foo)` probe an integer comparison and return
 * I64 instead of the BOOL a non-empty input would yield.  Unknown
 * element types still fall back to ray_i64(0). */
static ray_t* zero_atom_for_elem_type(ray_t* coll) {
    if (!coll) return ray_i64(0);
    if (coll->type == RAY_LIST) return ray_i64(0);
    switch (coll->type) {
        case RAY_I64:       return ray_i64(0);
        case RAY_I32:       return ray_i32(0);
        case RAY_I16:       return ray_i16(0);
        case RAY_BYTE_ONLY: return ray_u8(0);
        case RAY_CHARV:     return ray_char(0);
        case RAY_BOOL:      return make_bool(0);
        case RAY_F64:       return make_f64(0.0);
        case RAY_DATE:      return ray_date(0);
        case RAY_DATETIME:  return ray_datetime(0.0);
        case RAY_MONTH:     return ray_month(0);
        case RAY_TIME:      return ray_time(0);
        case RAY_MINUTE:    return ray_minute(0);
        case RAY_SECOND:    return ray_second(0);
        case RAY_TIMESTAMP: return ray_timestamp(0);
        case RAY_TIMESPAN:  return ray_timespan(0);
        case RAY_SYM:       return ray_sym(0);
        case RAY_STR:       return ray_str("", 0);
        case RAY_GUID: {
            static const uint8_t zero_guid[16] = {0};
            return ray_guid(zero_guid);
        }
        default:            return ray_i64(0);
    }
}

/* Map a binary function element-wise over collections.
 * Both args can be collections (zip-map) or one scalar (broadcast).
 * Produces typed vectors when output is numeric/bool, boxed lists otherwise. */
static ray_t* atomic_map_binary_parted(ray_binary_fn fn, uint16_t dag_opcode,
                                       ray_t* left, ray_t* right) {
    int left_parted = left && !RAY_IS_ERR(left) && RAY_IS_PARTED(left->type);
    int right_parted = right && !RAY_IS_ERR(right) && RAY_IS_PARTED(right->type);
    int64_t nseg = left_parted ? left->len : right->len;
    if (left_parted && right_parted && right->len < nseg) nseg = right->len;

    ray_t* out = ray_alloc((size_t)nseg * sizeof(ray_t*));
    if (!out) return ray_error("oom", NULL);
    out->type = RAY_LIST;
    out->len = 0;
    out->attrs = 0;
    memset(out->aux, 0, sizeof(out->aux));
    ray_t** dst = (ray_t**)ray_data(out);
    ray_t** lsegs = left_parted ? (ray_t**)ray_data(left) : NULL;
    ray_t** rsegs = right_parted ? (ray_t**)ray_data(right) : NULL;
    int8_t out_base = 0;

    for (int64_t s = 0; s < nseg; s++) {
        ray_t* l = left_parted ? lsegs[s] : left;
        ray_t* r = right_parted ? rsegs[s] : right;
        if (!l || !r) {
            ray_release(out);
            return ray_error("type", NULL);
        }
        ray_t* seg = atomic_map_binary_op(fn, dag_opcode, l, r);
        if (!seg || RAY_IS_ERR(seg)) {
            ray_release(out);
            return seg ? seg : ray_error("domain", NULL);
        }
        if (!ray_is_vec(seg)) {
            int8_t st = seg->type;
            ray_release(seg);
            ray_release(out);
            return ray_error("type", "parted map: segment result must be a vector, got %s", ray_type_name(st));
        }
        if (s == 0) out_base = seg->type;
        if (seg->type != out_base) {
            int8_t st = seg->type;
            ray_release(seg);
            ray_release(out);
            return ray_error("type", "parted map: segment result types must match, got %s and %s", ray_type_name(out_base), ray_type_name(st));
        }
        dst[s] = seg;
        out->len = s + 1;
    }
    out->type = RAY_PARTED_BASE + out_base;
    return out;
}

ray_t* atomic_map_binary_op(ray_binary_fn fn, uint16_t dag_opcode, ray_t* left, ray_t* right) {
    if ((left && !RAY_IS_ERR(left) && RAY_IS_PARTED(left->type)) ||
        (right && !RAY_IS_ERR(right) && RAY_IS_PARTED(right->type)))
        return atomic_map_binary_parted(fn, dag_opcode, left, right);

    int left_coll = is_collection(left);
    int right_coll = is_collection(right);

    if (!left_coll && !right_coll) return fn(left, right);

    int64_t len;
    if (left_coll && right_coll) {
        /* Both operands are vectors: lengths MUST match.  Silently
         * truncating to the shorter (the prior behaviour) hid a real
         * error and diverged from the DAG path, which already
         * rejects the mismatch (src/ops/expr.c).  A 1-element vector
         * does NOT broadcast (only a true atom does — see the
         * !left_coll/!right_coll branch). */
        if (ray_len(left) != ray_len(right)) {
            const char* opn = ray_opcode_name(dag_opcode);
            return ray_error("length", "%s: operand lengths must match, got %lld and %lld",
                             opn ? opn : "binary op",
                             (long long)ray_len(left), (long long)ray_len(right));
        }
        len = ray_len(left);
    } else {
        len = left_coll ? ray_len(left) : ray_len(right);
    }

    if (len == 0) {
        /* Empty collection — no first element to probe, so fabricate a
         * zero-valued atom of each operand's element type and run `fn`
         * on it to learn the output type.  Without this the result was
         * hardcoded to I64 and lost the semantics of type-preserving
         * ops (e.g. `(xbar empty_TIME_col 10000)` returned an I64 empty
         * vector instead of a TIME one). */
        ray_t* la = left_coll  ? zero_atom_for_elem_type(left)  : left;
        ray_t* ra = right_coll ? zero_atom_for_elem_type(right) : right;
        ray_t* probe = (la && ra && !RAY_IS_ERR(la) && !RAY_IS_ERR(ra))
                       ? fn(la, ra) : NULL;
        if (left_coll  && la) ray_release(la);
        if (right_coll && ra) ray_release(ra);
        if (probe && !RAY_IS_ERR(probe) && probe->type < 0) {
            int8_t t = (int8_t)(-probe->type);
            ray_release(probe);
            return ray_vec_new(t, 0);
        }
        if (probe && !RAY_IS_ERR(probe)) ray_release(probe);
        return ray_vec_new(RAY_I64, 0);
    }

    /* Probe first element to determine output type */
    int la0 = 0, ra0 = 0;
    ray_t* a0 = left_coll  ? collection_elem(left, 0, &la0)  : left;
    ray_t* b0 = right_coll ? collection_elem(right, 0, &ra0) : right;
    ray_t* e0;
    if (RAY_IS_ERR(a0) || RAY_IS_ERR(b0)) {
        e0 = ray_error("type", NULL);
    } else if (is_collection(a0) || is_collection(b0)) {
        e0 = atomic_map_binary(fn, a0, b0);
    } else {
        e0 = fn(a0, b0);
    }
    if (la0) ray_release(a0);
    if (ra0) ray_release(b0);
    if (RAY_IS_ERR(e0)) return e0;

    int8_t out_type = -(e0->type);  /* atom type (-RAY_I64) → vector type (RAY_I64) */

    /* If either input is a boxed list (mixed types), always use boxed list output
     * to preserve type heterogeneity */
    int force_boxed = (left_coll && left->type == RAY_LIST) ||
                      (right_coll && right->type == RAY_LIST);

    /* DAG executor — for F64 and comparisons */
    if (!force_boxed && dag_opcode > 0) {
        int is_idiv = (dag_opcode == OP_MOD);
        int is_cmp  = (dag_opcode >= OP_EQ && dag_opcode <= OP_GE);

        /* Classify operands: numeric/temporal vectors or scalars */
        int8_t lt = left_coll ? left->type : -(left->type);
        int8_t rt = right_coll ? right->type : -(right->type);
        #define IS_NUM_TYPE(t) ((t)==RAY_I64||(t)==RAY_F64||(t)==RAY_I32||(t)==RAY_I16|| \
                                (t)==RAY_BYTE_ONLY||(t)==RAY_DATE||(t)==RAY_TIME||(t)==RAY_TIMESTAMP)
        int l_num_vec = left_coll && ray_is_vec(left) && IS_NUM_TYPE(lt);
        int r_num_vec = right_coll && ray_is_vec(right) && IS_NUM_TYPE(rt);
        int l_num_scalar = !left_coll && IS_NUM_TYPE(lt);
        int r_num_scalar = !right_coll && IS_NUM_TYPE(rt);
        #undef IS_NUM_TYPE

        int can_dag = (l_num_vec || r_num_vec) &&
                      (l_num_vec || l_num_scalar) && (r_num_vec || r_num_scalar);
        /* Null scalar atoms lose their null bit in DAG constants — use slow path */
        if (l_num_scalar && RAY_ATOM_IS_NULL(left)) can_dag = 0;
        if (r_num_scalar && RAY_ATOM_IS_NULL(right)) can_dag = 0;
        /* TODO: migrate expr.c to bitmap nulls and remove this bail-out.
         * DAG executor (expr.c) still uses sentinel-based null checks. */
        if (l_num_vec && (left->attrs & RAY_ATTR_HAS_NULLS)) can_dag = 0;
        if (r_num_vec && (right->attrs & RAY_ATTR_HAS_NULLS)) can_dag = 0;

        /* Div/mod: only I64×I64 (executor has floor-div semantics for I64) */
        if (is_idiv && !(lt == RAY_I64 && rt == RAY_I64)) can_dag = 0;
        /* Comparisons: same-type only (cross-type promotion loses type info) */
        if (is_cmp && lt != rt) can_dag = 0;
        /* Cross-type temporal: DAG promote() loses type tag (int+TIMESTAMP→I64 not TIMESTAMP) */
        {   int lt_temp = (lt==RAY_DATE||lt==RAY_TIME||lt==RAY_TIMESTAMP);
            int rt_temp = (rt==RAY_DATE||rt==RAY_TIME||rt==RAY_TIMESTAMP);
            if ((lt_temp || rt_temp) && lt != rt) can_dag = 0;
        }

        if (can_dag) {
                ray_graph_t* g = ray_graph_new(NULL);
                if (g) {
                    /* Build left operand node */
                    ray_op_t* lop = NULL;
                    if (l_num_scalar) {
                        if (left->type == -RAY_F64)
                            lop = ray_const_f64(g, left->f64);
                        else {
                            int64_t sv = as_i64(left);
                            lop = ray_const_i64(g, sv);
                            if (lop) lop->out_type = -(left->type);
                        }
                    } else {
                        lop = ray_const_vec(g, left);
                    }
                    ray_op_t* rop = NULL;
                    if (r_num_scalar) {
                        if (right->type == -RAY_F64)
                            rop = ray_const_f64(g, right->f64);
                        else {
                            int64_t sv = as_i64(right);
                            rop = ray_const_i64(g, sv);
                            if (rop) rop->out_type = -(right->type);
                        }
                    } else {
                        rop = ray_const_vec(g, right);
                    }
                    if (lop && rop) {
                        ray_op_t* root = ray_binop(g, dag_opcode, lop, rop);
                        if (root) {
                            if (is_idiv) root->out_type = RAY_I64;
                            ray_t* result = ray_execute(g, root);
                            ray_graph_free(g);
                            if (result && !RAY_IS_ERR(result)) {
                                /* Restore temporal type tag if promote() collapsed it */
                                if (ray_is_vec(result) && result->type != out_type &&
                                    ray_elem_size(result->type) == ray_elem_size(out_type))
                                    result->type = out_type;
                                ray_release(e0);
                                return result;
                            }
                        } else { ray_graph_free(g); }
                    } else { ray_graph_free(g); }
                }
            }
        }
    /* R7 fast path: (== or !=) of SYM-vec against a SYM atom.
     *
     * The DAG path above doesn't handle SYM (IS_NUM_TYPE excludes it),
     * so without this, ray_neq_fn / ray_eq_fn fan out to one allocation
     * per row in the slow loop.  At 5M rows the per-element bool atom
     * thrash dominates: `(!= URL nu)` standalone takes 113 ms when the
     * raw work is one i64 lookup + N width-truncated cmpneq.
     *
     * Handles either operand order; output is RAY_BOOL.  SYM has no
     * null (ray_vec_is_null / RAY_ATOM_IS_NULL are both false for SYM),
     * so this is a pure value compare — no per-element null rules. */
    if (!force_boxed && (dag_opcode == OP_EQ || dag_opcode == OP_NE) &&
        out_type == RAY_BOOL) {
        int l_is_sym_vec = left_coll  && ray_is_vec(left)  && left->type  == RAY_SYM;
        int r_is_sym_vec = right_coll && ray_is_vec(right) && right->type == RAY_SYM;
        int l_is_sym_atom = !left_coll  && left  && left->type  == -RAY_SYM;
        int r_is_sym_atom = !right_coll && right && right->type == -RAY_SYM;
        if ((l_is_sym_vec && r_is_sym_atom) || (r_is_sym_vec && l_is_sym_atom)) {
            ray_t* vv  = l_is_sym_vec ? left  : right;
            ray_t* atom = l_is_sym_vec ? right : left;
            int64_t n = vv->len;

            ray_t* out = ray_vec_new(RAY_BOOL, n);
            if (out && !RAY_IS_ERR(out)) {
                out->len = n;
                bool*    obuf = (bool*)ray_data(out);
                const void* src = ray_data(vv);
                uint8_t va = vv->attrs;
                int64_t target = atom->i64;
                bool    invert = (dag_opcode == OP_NE);

                /* sym-domain Phase 2: the loops below compare RAW cell
                 * ids, which are positions in the COLUMN's domain.  The
                 * atom carries a runtime id — re-express it in the
                 * column's domain once before the loops.  Runtime-domain
                 * columns keep the raw id (byte-identical fast path).
                 * Literal absent from the domain ⇒ equals no cell (SYM has
                 * no null, so there is no null row either): == all-false,
                 * != all-true. */
                int target_absent = 0;
                struct ray_sym_domain_s* dom = ray_sym_vec_domain(vv);
                if (dom != ray_sym_runtime_domain()) {
                    ray_t* ts = ray_sym_str(atom->i64);
                    int64_t pos = ts ? ray_sym_domain_find(dom,
                                          ray_str_ptr(ts),
                                          ray_str_len(ts))
                                     : -1;
                    if (pos >= 0) target = pos;
                    else          target_absent = 1;
                }

                if (target_absent) {
                    bool fill = invert; /* != absent → true; == absent → false */
                    for (int64_t i = 0; i < n; i++) obuf[i] = fill;
                } else {
                    /* SYM has no null: ray_vec_is_null and RAY_ATOM_IS_NULL are
                     * both constant-false for SYM, so the compare reduces to a
                     * tight per-width raw-id loop with no per-element null
                     * checks. */
                    uint8_t w = (uint8_t)(va & RAY_SYM_W_MASK);
                    if (w == RAY_SYM_W8) {
                        const uint8_t* d = (const uint8_t*)src;
                        uint8_t t8 = (uint8_t)target;
                        for (int64_t i = 0; i < n; i++)
                            obuf[i] = (d[i] == t8) ^ invert;
                    } else if (w == RAY_SYM_W16) {
                        const uint16_t* d = (const uint16_t*)src;
                        uint16_t t16 = (uint16_t)target;
                        for (int64_t i = 0; i < n; i++)
                            obuf[i] = (d[i] == t16) ^ invert;
                    } else if (w == RAY_SYM_W32) {
                        const uint32_t* d = (const uint32_t*)src;
                        uint32_t t32 = (uint32_t)target;
                        for (int64_t i = 0; i < n; i++)
                            obuf[i] = (d[i] == t32) ^ invert;
                    } else { /* RAY_SYM_W64 */
                        const int64_t* d = (const int64_t*)src;
                        for (int64_t i = 0; i < n; i++)
                            obuf[i] = (d[i] == target) ^ invert;
                    }
                }
                ray_release(e0);
                return out;
            }
            if (out) ray_release(out);
            /* Fall through to slow path on allocation failure. */
        }
    }

    /* SLOW PATH: per-element scalar loop (fallback for mixed types, temporal, etc.) */
    if (!force_boxed &&
        (out_type == RAY_I64 || out_type == RAY_F64 || out_type == RAY_I32 ||
         out_type == RAY_I16 || out_type == RAY_BOOL || out_type == RAY_BYTE_ONLY ||
         RAY_IS_TEMPORAL32(out_type) || RAY_IS_TEMPORAL64(out_type) ||
         RAY_IS_TEMPORALF(out_type))) {
        ray_t* vec = ray_vec_new(out_type, len);
        if (RAY_IS_ERR(vec)) { ray_release(e0); return vec; }
        vec->len = len;
        store_typed_elem(vec, 0, e0);
        ray_release(e0);

        for (int64_t i = 1; i < len; i++) {
            int la = 0, ra = 0;
            ray_t* a = left_coll  ? collection_elem(left, i, &la)  : left;
            ray_t* b = right_coll ? collection_elem(right, i, &ra) : right;
            ray_t* elem = (RAY_IS_ERR(a) || RAY_IS_ERR(b))
                         ? ray_error("type", NULL) : fn(a, b);
            if (la) ray_release(a);
            if (ra) ray_release(b);
            if (RAY_IS_ERR(elem)) { ray_release(vec); return elem; }
            store_typed_elem(vec, i, elem);
            ray_release(elem);
        }
        return vec;
    }

    /* Fallback: boxed list for non-numeric output or mixed-type input */
    ray_t* result = ray_alloc(len * sizeof(ray_t*));
    if (!result) { ray_release(e0); return ray_error("oom", NULL); }
    result->type = RAY_LIST;
    result->len = len;
    ray_t** out = (ray_t**)ray_data(result);
    out[0] = e0;  /* first element already computed */

    for (int64_t i = 1; i < len; i++) {
        int la = 0, ra = 0;
        ray_t* a = left_coll  ? collection_elem(left, i, &la)  : left;
        ray_t* b = right_coll ? collection_elem(right, i, &ra) : right;
        ray_t* elem;
        if (RAY_IS_ERR(a) || RAY_IS_ERR(b)) {
            elem = ray_error("type", NULL);
        } else if (is_collection(a) || is_collection(b)) {
            /* Recursive auto-map when list element is itself a collection */
            elem = atomic_map_binary(fn, a, b);
        } else {
            elem = fn(a, b);
        }
        if (la) ray_release(a);
        if (ra) ray_release(b);
        if (RAY_IS_ERR(elem)) {
            /* Only out[0..i) are initialized.  Trim len so the list free
             * releases exactly the filled prefix — with len still at the
             * full length it would re-release those children after this
             * path already had (double free) and then "release" the
             * uninitialized garbage pointers in out[i..len). */
            result->len = i;
            ray_release(result);
            return elem;
        }
        out[i] = elem;
    }
    return result;
}

/* Apply a unary atomic `fn` to ONE collection element, extending over
 * structure: an atom hits the scalar kernel; a nested collection recurses
 * through atomic_map_unary (mirroring the binary map's per-element recursion
 * at atomic_map_binary_op).  Returns an owned ref (the kernel's result or a
 * recursively-built list); errors pass through. */
ray_t* atomic_map_unary(ray_unary_fn fn, ray_t* arg);
static ray_t* atomic_unary_elem(ray_unary_fn fn, ray_t* e) {
    if (RAY_IS_ERR(e)) return e;
    if (is_collection(e)) return atomic_map_unary(fn, e);
    return fn(e);
}

/* Map a unary function element-wise over a collection.
 * Produces typed vectors when output is numeric/bool, boxed lists otherwise.
 * A nested general list (RAY_LIST) recurses per element (atom->scalar,
 * vector->kernel, nested->recurse) so any RAY_FN_ATOMIC unary op extends
 * over structure at every depth. */
ray_t* atomic_map_unary(ray_unary_fn fn, ray_t* arg) {
    if (!is_collection(arg)) return fn(arg);

    int64_t len = ray_len(arg);
    /* A typed vector's elements are always atoms (fast paths below are safe);
     * only a RAY_LIST can hold nested collections and MUST take the boxed
     * path, whose loop recurses via atomic_unary_elem.  Feeding a nested
     * result into the typed-vector path would corrupt store_typed_elem. */
    int is_boxed = (arg->type == RAY_LIST);

    if (len == 0) {
        /* Empty — fabricate a zero atom of the element type and run
         * `fn` to learn the output type; fall back to I64 if the
         * probe can't resolve a typed atom. */
        ray_t* z = zero_atom_for_elem_type(arg);
        ray_t* probe = (z && !RAY_IS_ERR(z)) ? fn(z) : NULL;
        if (z) ray_release(z);
        if (probe && !RAY_IS_ERR(probe) && probe->type < 0) {
            int8_t t = (int8_t)(-probe->type);
            ray_release(probe);
            return ray_vec_new(t, 0);
        }
        if (probe && !RAY_IS_ERR(probe)) ray_release(probe);
        return ray_vec_new(RAY_I64, 0);
    }

    /* Probe first element to determine output type */
    int alloc0 = 0;
    ray_t* e0_in = collection_elem(arg, 0, &alloc0);
    ray_t* e0 = atomic_unary_elem(fn, e0_in);
    if (alloc0) ray_release(e0_in);
    if (RAY_IS_ERR(e0)) return e0;

    int8_t out_type = -(e0->type);

    /* Try typed vector path for numeric/bool/temporal output — only for a
     * typed-vector input; a boxed list always falls through to recurse. */
    if (!is_boxed &&
        (out_type == RAY_I64 || out_type == RAY_F64 || out_type == RAY_I32 ||
        out_type == RAY_I16 || out_type == RAY_BOOL || out_type == RAY_BYTE_ONLY ||
        RAY_IS_TEMPORAL32(out_type) || RAY_IS_TEMPORAL64(out_type) ||
        RAY_IS_TEMPORALF(out_type))) {
        ray_t* vec = ray_vec_new(out_type, len);
        if (RAY_IS_ERR(vec)) { ray_release(e0); return vec; }
        vec->len = len;
        store_typed_elem(vec, 0, e0);
        ray_release(e0);

        for (int64_t i = 1; i < len; i++) {
            int alloc = 0;
            ray_t* e = collection_elem(arg, i, &alloc);
            ray_t* elem = RAY_IS_ERR(e) ? e : fn(e);
            if (alloc) ray_release(e);
            if (RAY_IS_ERR(elem)) { ray_release(vec); return elem; }
            store_typed_elem(vec, i, elem);
            ray_release(elem);
        }
        return vec;
    }

    /* Fallback: boxed list for non-numeric output */
    ray_t* result = ray_alloc(len * sizeof(ray_t*));
    if (!result) { ray_release(e0); return ray_error("oom", NULL); }
    result->type = RAY_LIST;
    result->len = len;
    ray_t** out = (ray_t**)ray_data(result);
    out[0] = e0;

    for (int64_t i = 1; i < len; i++) {
        int alloc = 0;
        ray_t* e = collection_elem(arg, i, &alloc);
        /* Recurse when the element is itself a collection (nested list),
         * else apply the scalar kernel — the unary mirror of the binary
         * map's per-element auto-map. */
        ray_t* elem = atomic_unary_elem(fn, e);
        if (alloc) ray_release(e);
        if (RAY_IS_ERR(elem)) {
            /* Trim to the initialized prefix — see atomic_map_binary_op:
             * the list free releases len children, so leaving len at the
             * full length double-freed out[0..i) and released garbage
             * pointers from the uninitialized tail. */
            result->len = i;
            ray_release(result);
            return elem;
        }
        out[i] = elem;
    }
    return result;
}

/* ══════════════════════════════════════════
 * Higher-order functions: map, pmap, fold, scan, filter, apply
 * ══════════════════════════════════════════ */

/* Helper: call a function object with 1 arg, returning result.
 * Handles UNARY, BINARY, LAMBDA types. Does not release fn or arg. */
ray_t* call_fn1(ray_t* fn, ray_t* arg) {
    if (fn_is_restricted(fn)) return ray_error("access", "restricted");
    if (fn->type == RAY_UNARY) {
        ray_unary_fn f = (ray_unary_fn)(uintptr_t)fn->i64;
        ray_t* a = arg;
        bool owned = false;
        if (!(fn->attrs & RAY_FN_LAZY_AWARE) && ray_is_lazy(a)) {
            ray_retain(a);               /* give materialise its own ref; arg is borrowed */
            a = ray_lazy_materialize(a); /* consumes the retain we just added */
            if (!a || RAY_IS_ERR(a)) return a ? a : ray_error("type", NULL);
            owned = true;
        }
        ray_t* r;
        if ((fn->attrs & RAY_FN_ATOMIC) && is_collection(a))
            r = atomic_map_unary(f, a);
        else
            r = f(a);
        if (owned) ray_release(a);
        return r;
    }
    if (fn->type == RAY_LAMBDA) {
        ray_t* args[1] = { arg };
        return call_lambda(fn, args, 1);
    }
    return ray_error("type", "call: expected a callable function, got %s", ray_type_name(fn->type));
}

/* Helper: call a function object with 2 args. Does not release fn or args. */
ray_t* call_fn2(ray_t* fn, ray_t* a, ray_t* b) {
    if (fn_is_restricted(fn)) return ray_error("access", "restricted");
    if (fn->type == RAY_BINARY) {
        ray_binary_fn f = (ray_binary_fn)(uintptr_t)fn->i64;
        ray_t* la = a;
        ray_t* lb = b;
        bool owned_a = false, owned_b = false;
        if (!(fn->attrs & RAY_FN_LAZY_AWARE)) {
            if (ray_is_lazy(la)) {
                ray_retain(la);               /* give materialise its own ref; a is borrowed */
                la = ray_lazy_materialize(la); /* consumes the retain we just added */
                if (!la || RAY_IS_ERR(la)) return la ? la : ray_error("type", NULL);
                owned_a = true;
            }
            if (ray_is_lazy(lb)) {
                ray_retain(lb);               /* give materialise its own ref; b is borrowed */
                lb = ray_lazy_materialize(lb); /* consumes the retain we just added */
                if (!lb || RAY_IS_ERR(lb)) {
                    if (owned_a) ray_release(la);
                    return lb ? lb : ray_error("type", NULL);
                }
                owned_b = true;
            }
        }
        ray_t* r;
        if ((fn->attrs & RAY_FN_ATOMIC) && (is_collection(la) || is_collection(lb)))
            r = atomic_map_binary(f, la, lb);
        else
            r = f(la, lb);
        if (owned_a) ray_release(la);
        if (owned_b) ray_release(lb);
        return r;
    }
    if (fn->type == RAY_LAMBDA) {
        ray_t* args[2] = { a, b };
        return call_lambda(fn, args, 2);
    }
    if (fn->type == RAY_UNARY) {
        /* Partial application not supported, just call with first arg */
        ray_unary_fn f = (ray_unary_fn)(uintptr_t)fn->i64;
        return f(a);
    }
    return ray_error("type", "call: expected a callable function, got %s", ray_type_name(fn->type));
}


/* ══════════════════════════════════════════
 * Table construction and access
 * ══════════════════════════════════════════ */

/* (list v1 v2 ...) — package args into a list */
ray_t* ray_list_fn(ray_t** args, int64_t n) {
    ray_t* result = ray_alloc(n * sizeof(ray_t*));
    if (!result) return ray_error("oom", NULL);
    result->type = RAY_LIST;
    result->len = n;
    ray_t** out = (ray_t**)ray_data(result);
    for (int64_t i = 0; i < n; i++) {
        ray_retain(args[i]);
        out[i] = args[i];
    }
    return result;
}

/* (table [col_names] (list col1 col2 ...)) — build a RAY_TABLE */
ray_t* ray_table_fn(ray_t* names, ray_t* cols) {
    ray_t *_bxn = NULL, *_bxc = NULL;
    names = unbox_vec_arg(names, &_bxn);
    if (RAY_IS_ERR(names)) return names;
    cols = unbox_vec_arg(cols, &_bxc);
    if (RAY_IS_ERR(cols)) { if (_bxn) ray_release(_bxn); return cols; }
    if (!is_list(names) || !is_list(cols)) { int8_t nt = names->type, ct = cols->type; if (_bxn) ray_release(_bxn); if (_bxc) ray_release(_bxc); return ray_error("type", "table: names and columns must be lists, got %s and %s", ray_type_name(nt), ray_type_name(ct)); }
    int64_t ncols = ray_len(names);
    if (ray_len(cols) != ncols) { int64_t ncols_got = ray_len(cols); if (_bxn) ray_release(_bxn); if (_bxc) ray_release(_bxc); return ray_error("domain", "table: column count must match name count %lld, got %lld", (long long)ncols, (long long)ncols_got); }

    ray_t** name_elems = (ray_t**)ray_data(names);
    ray_t** col_elems = (ray_t**)ray_data(cols);
    int64_t expected_rows = -1;

    ray_t* tbl = ray_table_new(ncols);
    if (RAY_IS_ERR(tbl)) { if (_bxn) ray_release(_bxn); if (_bxc) ray_release(_bxc); return tbl; }

    for (int64_t i = 0; i < ncols; i++) {
        if (name_elems[i]->type != -RAY_SYM)
            { int8_t nt = name_elems[i]->type; ray_release(tbl); if (_bxn) ray_release(_bxn); if (_bxc) ray_release(_bxc); return ray_error("type", "table: column name must be a symbol, got %s", ray_type_name(nt)); }
        int64_t name_id = name_elems[i]->i64;

        /* Convert Rayfall list (or typed vec) to typed column vector */
        ray_t* col_src = col_elems[i];

        /* Single atom → wrap in a 1-element vector */
        ray_t* atom_wrap = NULL;
        if (ray_is_atom(col_src) && col_src->type != -RAY_SYM) {
            int8_t atype = -col_src->type;
            if (atype == RAY_GUID) {
                atom_wrap = ray_vec_new(RAY_GUID, 1);
                if (!RAY_IS_ERR(atom_wrap)) {
                    memcpy(ray_data(atom_wrap), ray_guid_bytes(col_src), 16);
                    atom_wrap->len = 1;
                }
            } else if (atype == RAY_TIMESTAMP || atype == RAY_I64 || atype == RAY_SYM) {
                atom_wrap = ray_vec_new(atype, 1);
                if (!RAY_IS_ERR(atom_wrap)) { ((int64_t*)ray_data(atom_wrap))[0] = col_src->i64; atom_wrap->len = 1; }
            } else if (atype == RAY_F64 || RAY_IS_TEMPORALF(atype)) {
                atom_wrap = ray_vec_new(atype, 1);
                if (!RAY_IS_ERR(atom_wrap)) { ((double*)ray_data(atom_wrap))[0] = col_src->f64; atom_wrap->len = 1; }
            } else if (RAY_IS_TEMPORAL32(atype) || atype == RAY_I32) {
                atom_wrap = ray_vec_new(atype, 1);
                if (!RAY_IS_ERR(atom_wrap)) { ((int32_t*)ray_data(atom_wrap))[0] = col_src->i32; atom_wrap->len = 1; }
            } else if (atype == RAY_BOOL) {
                atom_wrap = ray_vec_new(RAY_BOOL, 1);
                if (!RAY_IS_ERR(atom_wrap)) { ((uint8_t*)ray_data(atom_wrap))[0] = col_src->b8; atom_wrap->len = 1; }
            }
            if (atom_wrap && !RAY_IS_ERR(atom_wrap)) {
                /* Invariant 16.4: a lone typed-null atom (e.g. 0Nl) wrapped
                 * into a 1-element column carries its sentinel; flag it.
                 * SYM is no-null by design (excluded). */
                if (RAY_ATOM_IS_NULL(col_src) && atom_wrap->type != RAY_SYM)
                    atom_wrap->attrs |= RAY_ATTR_HAS_NULLS;
                col_src = atom_wrap;
            }
        }

        /* If the column is already a typed vector, use it directly */
        if (ray_is_vec(col_src)) {
            int64_t nrows = ray_len(col_src);
            if (expected_rows < 0) expected_rows = nrows;
            else if (nrows != expected_rows)
                { ray_release(tbl); if (_bxn) ray_release(_bxn); if (_bxc) ray_release(_bxc); return ray_error("domain", "table: all columns must have %lld rows, got %lld", (long long)expected_rows, (long long)nrows); }
            ray_retain(col_src);
            tbl = ray_table_add_col(tbl, name_id, col_src);
            ray_release(col_src);
            if (RAY_IS_ERR(tbl)) { if (_bxn) ray_release(_bxn); if (_bxc) ray_release(_bxc); return tbl; }
            continue;
        }

        if (!is_list(col_src))
            { int8_t ct = col_src->type; ray_release(tbl); if (_bxn) ray_release(_bxn); if (_bxc) ray_release(_bxc); return ray_error("type", "table: column must be a vector or list, got %s", ray_type_name(ct)); }
        int64_t nrows = ray_len(col_src);

        /* Validate all columns have consistent row count */
        if (expected_rows < 0) expected_rows = nrows;
        else if (nrows != expected_rows)
            { ray_release(tbl); if (_bxn) ray_release(_bxn); if (_bxc) ray_release(_bxc); return ray_error("domain", "table: all columns must have %lld rows, got %lld", (long long)expected_rows, (long long)nrows); }

        /* Empty generic list → typeless empty column: keep it as a RAY_LIST
         * so its storage type is adopted from the first inserted value,
         * rather than defaulting to I64. */
        if (nrows == 0) {
            ray_retain(col_src);
            tbl = ray_table_add_col(tbl, name_id, col_src);
            ray_release(col_src);
            if (RAY_IS_ERR(tbl)) { if (_bxn) ray_release(_bxn); if (_bxc) ray_release(_bxc); return tbl; }
            continue;
        }

        ray_t** row_elems = (ray_t**)ray_data(col_src);

        /* If the LIST contains non-atom values (e.g. nested vectors for an
         * embedding column), store the LIST as the column directly rather
         * than trying to build a typed vector from non-atomic elements. */
        if (nrows > 0 && row_elems[0] && !ray_is_atom(row_elems[0])) {
            ray_retain(col_src);
            tbl = ray_table_add_col(tbl, name_id, col_src);
            ray_release(col_src);
            if (RAY_IS_ERR(tbl)) { if (_bxn) ray_release(_bxn); if (_bxc) ray_release(_bxc); return tbl; }
            continue;
        }

        /* Determine column type from elements (scan for mixed I64/F64 → F64) */
        int8_t col_type = RAY_I64;
        if (nrows > 0) {
            if (row_elems[0]->type == -RAY_F64) col_type = RAY_F64;
            else if (row_elems[0]->type == -RAY_BOOL) col_type = RAY_BOOL;
            else if (row_elems[0]->type == -RAY_SYM) col_type = RAY_SYM;
            else if (row_elems[0]->type == -RAY_STR) col_type = RAY_STR;
            else if (row_elems[0]->type == -RAY_GUID) col_type = RAY_GUID;
            else if (row_elems[0]->type == -RAY_TIMESTAMP) col_type = RAY_TIMESTAMP;
            else if (row_elems[0]->type == -RAY_DATE) col_type = RAY_DATE;
            else if (row_elems[0]->type == -RAY_TIME) col_type = RAY_TIME;
            else if (row_elems[0]->type == -RAY_MONTH) col_type = RAY_MONTH;
            else if (row_elems[0]->type == -RAY_DATETIME) col_type = RAY_DATETIME;
            else if (row_elems[0]->type == -RAY_MINUTE) col_type = RAY_MINUTE;
            else if (row_elems[0]->type == -RAY_SECOND) col_type = RAY_SECOND;
            else if (row_elems[0]->type == -RAY_TIMESPAN) col_type = RAY_TIMESPAN;
            /* RAY_CHAR removed — char atoms are now -RAY_STR */
        }
        /* Promote I64 → F64 if any element is F64 */
        if (col_type == RAY_I64) {
            for (int64_t j = 0; j < nrows; j++) {
                if (row_elems[j]->type == -RAY_F64) { col_type = RAY_F64; break; }
            }
        }

        ray_t* col_vec = ray_vec_new(col_type, nrows);
        if (RAY_IS_ERR(col_vec))
            { ray_release(tbl); if (_bxn) ray_release(_bxn); if (_bxc) ray_release(_bxc); return col_vec; }

        /* Null-model invariant 16.4: ray_vec_append copies the atom payload
         * raw and never sets HAS_NULLS, so a typed-null literal in the list
         * (e.g. 0Nl = NULL_I64) would land its sentinel in the column with
         * the flag clear.  Track it and flip HAS_NULLS after the loop. */
        bool col_has_nulls = false;

        for (int64_t j = 0; j < nrows; j++) {
            /* A null source atom whose sentinel survives into col_vec
             * unchanged.  (F64 promotion of an I64 null produces a finite
             * double, not a sentinel — no 16.4 issue there.) */
            if (RAY_ATOM_IS_NULL(row_elems[j]) &&
                !(col_type == RAY_F64 && row_elems[j]->type == -RAY_I64))
                col_has_nulls = true;
            if (col_type == RAY_STR) {
                if (row_elems[j]->type != -RAY_STR) {
                    int8_t et = row_elems[j]->type;
                    ray_release(col_vec); ray_release(tbl);
                    if (_bxn) ray_release(_bxn);
                    if (_bxc) ray_release(_bxc);
                    return ray_error("type", "table: string column element must be a string, got %s", ray_type_name(et));
                }
                const char *sptr = ray_str_ptr(row_elems[j]);
                size_t slen = ray_str_len(row_elems[j]);
                col_vec = ray_str_vec_append(col_vec, sptr, slen);
            } else if (col_type == RAY_GUID) {
                if (row_elems[j]->type != -RAY_GUID) {
                    int8_t et = row_elems[j]->type;
                    ray_release(col_vec); ray_release(tbl);
                    if (_bxn) ray_release(_bxn);
                    if (_bxc) ray_release(_bxc);
                    return ray_error("type", "table: guid column element must be a guid, got %s", ray_type_name(et));
                }
                col_vec = ray_vec_append(col_vec, ray_guid_bytes(row_elems[j]));
            } else {
                /* Validate each element matches the column type (allow I64→F64 promotion) */
                int type_ok = (row_elems[j]->type == -col_type);
                if (!type_ok && col_type == RAY_F64 && row_elems[j]->type == -RAY_I64) type_ok = 1;
                if (!type_ok) {
                    int8_t et = row_elems[j]->type;
                    ray_release(col_vec); ray_release(tbl);
                    if (_bxn) ray_release(_bxn);
                    if (_bxc) ray_release(_bxc);
                    return ray_error("type", "table: %s column element type mismatch, got %s", ray_type_name(col_type), ray_type_name(et));
                }
                void* val_ptr;
                double promoted;
                if (col_type == RAY_F64 && row_elems[j]->type == -RAY_I64) {
                    promoted = (double)row_elems[j]->i64;
                    val_ptr = &promoted;
                } else if (col_type == RAY_I64) val_ptr = &row_elems[j]->i64;
                else if (col_type == RAY_F64) val_ptr = &row_elems[j]->f64;
                else if (col_type == RAY_BOOL) val_ptr = &row_elems[j]->b8;
                else val_ptr = &row_elems[j]->i64; /* SYM/TIMESTAMP/DATE/TIME stored as i64 */
                col_vec = ray_vec_append(col_vec, val_ptr);
            }
            if (RAY_IS_ERR(col_vec))
                { ray_release(tbl); if (_bxn) ray_release(_bxn); if (_bxc) ray_release(_bxc); return col_vec; }
        }

        /* Invariant 16.4: a sentinel was written into a non-SYM column. */
        if (col_has_nulls && col_vec->type != RAY_SYM)
            col_vec->attrs |= RAY_ATTR_HAS_NULLS;

        tbl = ray_table_add_col(tbl, name_id, col_vec);
        ray_release(col_vec);
        if (RAY_IS_ERR(tbl)) { if (_bxn) ray_release(_bxn); if (_bxc) ray_release(_bxc); return tbl; }
    }

    if (_bxn) ray_release(_bxn);
    if (_bxc) ray_release(_bxc);
    return tbl;
}

/* (key dict/table) — return keys vector */
ray_t* ray_key_fn(ray_t* x) {
    if (x->type == RAY_DICT) {
        ray_t* keys = ray_dict_keys(x);
        if (!keys) return ray_error("type", NULL);
        ray_retain(keys);
        return keys;
    }
    if (x->type != RAY_TABLE) return ray_error("type", "key: expected a dict or table, got %s", ray_type_name(x->type));
    int64_t ncols = ray_table_ncols(x);
    ray_t* vec = ray_vec_new(RAY_SYM, ncols);
    if (RAY_IS_ERR(vec)) return vec;
    vec->len = ncols;
    int64_t* out = (int64_t*)ray_data(vec);
    for (int64_t i = 0; i < ncols; i++)
        out[i] = ray_table_col_name(x, i);
    return vec;
}

/* (value dict/table) — extract values */
ray_t* ray_value_fn(ray_t* x) {
    /* Table: return list of column vectors */
    if (x->type == RAY_TABLE) {
        /* Table cols slot is a RAY_LIST already — return a fresh copy. */
        int64_t ncols = ray_table_ncols(x);
        ray_t* result = ray_list_new(ncols);
        if (!result || RAY_IS_ERR(result)) return result ? result : ray_error("oom", NULL);
        for (int64_t i = 0; i < ncols; i++) {
            ray_t* c = ray_table_get_col_idx(x, i);
            result = ray_list_append(result, c);
            if (RAY_IS_ERR(result)) return result;
        }
        return result;
    }
    if (x->type != RAY_DICT) return ray_error("type", "value: expected a dict or table, got %s", ray_type_name(x->type));
    ray_t* vals = ray_dict_vals(x);
    if (!vals) return ray_error("type", NULL);
    ray_retain(vals);
    return vals;
}



/* ray_lang_print, fmt_interpolate, ray_println_fn, ray_show_fn, ray_format_fn,
 * ray_resolve_fn, ray_timeit_fn, ray_exit_fn,
 * cast_match, ray_cast_fn, ray_type_fn,
 * ray_read_file_fn, ray_write_file_fn
 * moved to ops/builtins.c */

/* ══════════════════════════════════════════
 * Special forms: set, let, if, do
 * ══════════════════════════════════════════ */

/* (set name value) — bind in global env. Receives unevaluated args. */
ray_t* ray_set_fn(ray_t* name_obj, ray_t* val_expr) {
    if (name_obj->type != -RAY_SYM)
        return ray_error("type", "set: name must be a symbol, got %s", ray_type_name(name_obj->type));
    ray_t* val = ray_eval(val_expr);
    if (RAY_IS_ERR(val)) return val;
    /* Materialize lazy handles before binding */
    if (ray_is_lazy(val))
        val = ray_lazy_materialize(val);
    if (RAY_IS_ERR(val)) return val;
    ray_err_t err = ray_env_set(name_obj->i64, val);
    if (err != RAY_OK) {
        ray_release(val);
        return ray_error(ray_err_code_str(err), NULL);
    }
    return val;  /* set returns the value */
}

/* (let name value) — bind in local scope. Receives unevaluated args. */
ray_t* ray_let_fn(ray_t* name_obj, ray_t* val_expr) {
    if (name_obj->type != -RAY_SYM)
        return ray_error("type", "let: name must be a symbol, got %s", ray_type_name(name_obj->type));
    ray_t* val = ray_eval(val_expr);
    if (RAY_IS_ERR(val)) return val;
    /* Materialize lazy handles before binding */
    if (ray_is_lazy(val))
        val = ray_lazy_materialize(val);
    if (RAY_IS_ERR(val)) return val;
    ray_err_t err = ray_env_set_local(name_obj->i64, val);
    if (err != RAY_OK) { ray_release(val); return ray_error(ray_err_code_str(err), NULL); }
    return val;
}

/* (if cond then else?) — conditional. Receives unevaluated args. */
ray_t* ray_cond_fn(ray_t** args, int64_t n) {
    if (n < 2) return ray_error("domain", "if: expected at least 2 args (cond then), got %lld", (long long)n);
    ray_t* cond = ray_eval(args[0]);
    if (RAY_IS_ERR(cond)) return cond;
    /* Materialize lazy handles before testing truthiness */
    if (ray_is_lazy(cond))
        cond = ray_lazy_materialize(cond);
    if (RAY_IS_ERR(cond)) return cond;
    int truthy = is_truthy(cond);
    ray_release(cond);
    if (truthy) return ray_eval(args[1]);
    if (n >= 3) return ray_eval(args[2]);
    /* No else branch: return 0 */
    return make_i64(0);
}

/* (do expr1 expr2 ...) — evaluate in sequence, return last. Pushes local scope. */
ray_t* ray_do_fn(ray_t** args, int64_t n) {
    if (n == 0) return make_i64(0);
    if (ray_env_push_scope() != RAY_OK) return ray_error("oom", NULL);
    ray_t* result = NULL;
    for (int64_t i = 0; i < n; i++) {
        if (result) {
            ray_release(result);
        }
        result = ray_eval(args[i]);
        if (RAY_IS_ERR(result)) {
            ray_env_pop_scope();
            return result;
        }
    }
    ray_env_pop_scope();
    return result;
}

/* ══════════════════════════════════════════
 * Lambda functions
 * ══════════════════════════════════════════ */

/* (fn [params...] body...) — create a lambda object.
 * Stores params list and body expressions in data area. */
ray_t* ray_fn(ray_t** args, int64_t n) {
    if (n < 2) return ray_error("domain", "fn: expected at least 2 args (params body), got %lld", (long long)n);
    /* args[0] = param vector (list of name symbols), args[1..n-1] = body exprs */
    ray_t* params_list = args[0];

    if (params_list) {
        int64_t nparams = ray_len(params_list);
        if (params_list->type == RAY_SYM) {
            /* Parameter lists are
             * runtime SYM vecs of BINDING names, not data cells. */
            int64_t* ids = (int64_t*)ray_data(params_list);
            for (int64_t i = 0; i < nparams; i++)
                if (ray_sym_is_reserved(ids[i]))
                    return ray_error("reserve",
                        "lambda parameter '%s' is in the reserved namespace",
                        ray_str_ptr(ray_sym_str(ids[i])));
        } else if (params_list->type == RAY_LIST) {
            ray_t** pelems = (ray_t**)ray_data(params_list);
            for (int64_t i = 0; i < nparams; i++) {
                ray_t* p = pelems[i];
                if (p && p->type == -RAY_SYM && ray_sym_is_reserved(p->i64))
                    return ray_error("reserve",
                        "lambda parameter '%s' is in the reserved namespace",
                        ray_str_ptr(ray_sym_str(p->i64)));
            }
        }
    }

    ray_t* lambda = ray_alloc(2 * sizeof(ray_t*));
    if (!lambda) return ray_error("oom", NULL);
    lambda->type = RAY_LAMBDA;
    lambda->attrs = 0;
    lambda->len = 0;

    /* Store params list */
    ray_retain(params_list);
    LAMBDA_PARAMS(lambda) = params_list;
    LAMBDA_BODY(lambda) = NULL;

    /* Build body list: wrap body expressions in a RAY_LIST */
    int64_t body_count = n - 1;
    ray_t* body = ray_alloc(body_count * sizeof(ray_t*));
    if (!body) {
        ray_release(lambda);
        return ray_error("oom", NULL);
    }
    body->type = RAY_LIST;
    body->len = body_count;
    ray_t** body_elems = (ray_t**)ray_data(body);
    for (int64_t i = 0; i < body_count; i++) {
        ray_retain(args[i + 1]);
        body_elems[i] = args[i + 1];
    }
    LAMBDA_BODY(lambda) = body;

    return lambda;
}

ray_t* call_lambda(ray_t* lambda, ray_t** call_args, int64_t argc) {
    ray_t* params_list = LAMBDA_PARAMS(lambda);
    ray_t* body = LAMBDA_BODY(lambda);

    int64_t param_count = ray_len(params_list);

    if (argc != param_count)
        return ray_error("arity", "expected %" PRId64 " args, got %" PRId64, param_count, argc);

    if (ray_env_push_scope() != RAY_OK) return ray_error("oom", NULL);

    /* Bind 'self' to the current lambda for recursion */
    {
        int64_t self_sym_id = ray_sym_intern("self", 4);
        ray_env_set_local(self_sym_id, lambda);
    }

    int64_t* param_ids = (int64_t*)ray_data(params_list);
    for (int64_t i = 0; i < param_count && i < argc; i++) {
        (void)ray_env_set_local(param_ids[i], call_args[i]);
    }

    int64_t body_count = ray_len(body);
    ray_t** body_exprs = (ray_t**)ray_data(body);
    ray_t* result = NULL;
    for (int64_t i = 0; i < body_count; i++) {
        if (result) ray_release(result);
        result = ray_eval(body_exprs[i]);
        if (RAY_IS_ERR(result)) {
            ray_env_pop_scope();
            return result;
        }
    }

    ray_env_pop_scope();
    return result;
}

/* ══════════════════════════════════════════
 * Builtin registration
 * ══════════════════════════════════════════ */

/* Get-or-create a child dict by key on `parent`.  ray_dict_get
 * returns an owned ref (or NULL if missing), so we either reuse it
 * (after type-checking) or build a fresh subdict and upsert it.
 * Returns the (possibly-COWd) parent; the child is handed back via
 * `*out_child`, owned by the caller. */
static ray_t* dict_get_or_create_subdict(ray_t* parent, ray_t* key,
                                         ray_t** out_child) {
    ray_t* existing = ray_dict_get(parent, key);
    if (existing && !RAY_IS_ERR(existing) && existing->type == RAY_DICT) {
        *out_child = existing;
        return parent;
    }
    if (existing) ray_release(existing);
    ray_t* keys = ray_sym_vec_new(RAY_SYM_W64, 4);
    ray_t* vals = ray_list_new(4);
    assert(keys && !RAY_IS_ERR(keys) && vals && !RAY_IS_ERR(vals));
    ray_t* child = ray_dict_new(keys, vals);
    assert(child && !RAY_IS_ERR(child));
    ray_retain(child);  /* caller retains; dict_upsert below also retains */
    parent = ray_dict_upsert(parent, key, child);
    *out_child = child;
    return parent;
}

static void reg_bind(const char* name, ray_t* obj) {
    int64_t sym = ray_sym_intern(name, strlen(name));
    if (name[0] == '.' && ray_sym_is_dotted(sym)) {
        const int64_t* segs;
        int nsegs = ray_sym_segs(sym, &segs);
        assert(nsegs >= 2 && "reg_bind: failed to allocate dotted name segments");
        if (nsegs < 2) abort();

        int64_t root_sym = segs[0];      /* e.g. `.sys` or `.db` */
        int64_t leaf_sym = segs[nsegs-1];/* leaf action sym */

        /* 1. Get-or-create the root dict bound at `.<ns>`. */
        ray_t* root = ray_env_get(root_sym);
        if (root) {
            ray_retain(root);
        } else {
            ray_t* keys = ray_sym_vec_new(RAY_SYM_W64, 4);
            ray_t* vals = ray_list_new(4);
            assert(keys && !RAY_IS_ERR(keys) && vals && !RAY_IS_ERR(vals));
            root = ray_dict_new(keys, vals);
            assert(root && !RAY_IS_ERR(root));
        }

        /* 2. For each intermediate segment, descend into (or create)
         *    a sub-dict.  Two-level names skip this loop entirely
         *    and fall through to the leaf upsert below.  After the
         *    walk, `cur` points at the dict that should hold the
         *    leaf; `chain[]` records the parents we still need to
         *    write back so a COW upsert at the deepest level
         *    propagates upward through every parent. */
        enum { MAX_DEPTH = 4 };
        ray_t* chain[MAX_DEPTH] = { root };
        int64_t chain_keys[MAX_DEPTH] = { 0 };
        int chain_len = 1;
        ray_t* cur = root;
        for (int i = 1; i < nsegs - 1; i++) {
            assert(chain_len < MAX_DEPTH);
            ray_t* mid_key = ray_sym(segs[i]);
            ray_t* child = NULL;
            cur = dict_get_or_create_subdict(cur, mid_key, &child);
            ray_release(mid_key);
            chain[chain_len - 1] = cur;
            chain_keys[chain_len - 1] = segs[i];
            chain[chain_len++] = child;
            cur = child;
        }

        /* 3. Upsert the leaf into the deepest dict, then walk back up
         *    re-upserting any COWd parents into their parents. */
        ray_t* leaf_key = ray_sym(leaf_sym);
        ray_t* deepest = ray_dict_upsert(cur, leaf_key, obj);
        ray_release(leaf_key);
        chain[chain_len - 1] = deepest;
        for (int i = chain_len - 1; i > 0; i--) {
            ray_t* parent_key = ray_sym(chain_keys[i - 1]);
            chain[i - 1] = ray_dict_upsert(chain[i - 1], parent_key, chain[i]);
            ray_release(parent_key);
            ray_release(chain[i]);  /* dict_upsert retained */
        }

        /* 4. Bind the (possibly-COWd) root and the flat fully-qualified
         *    name so ray_env_lookup_prefix (REPL completion / syntax
         *    highlighting) enumerates every reserved builtin by name.
         *    ray_env_bind_flat skips the dotted-walk so this doesn't
         *    re-upsert into the same dict we just built. */
        assert(ray_env_bind(root_sym, chain[0]) == RAY_OK);
        ray_release(chain[0]);
        assert(ray_env_bind_flat(sym, obj) == RAY_OK);
        return;
    }
    assert(ray_env_bind(sym, obj) == RAY_OK);
}

static void register_binary(const char* name, uint8_t attrs, ray_binary_fn fn) {
    ray_t* obj = ray_fn_binary(name, attrs, fn);
    reg_bind(name, obj);
    ray_release(obj);
}

/* Register binary with a DAG opcode for vectorized execution */
static void register_binary_op(const char* name, uint8_t attrs, ray_binary_fn fn, uint16_t opcode) {
    ray_t* obj = ray_fn_binary(name, attrs, fn);
    RAY_FN_SET_OPCODE(obj, opcode);
    reg_bind(name, obj);
    ray_release(obj);
}

static void register_unary(const char* name, uint8_t attrs, ray_unary_fn fn) {
    ray_t* obj = ray_fn_unary(name, attrs, fn);
    reg_bind(name, obj);
    ray_release(obj);
}

static void register_unary_op(const char* name, uint8_t attrs, ray_unary_fn fn, uint16_t opcode) {
    ray_t* obj = ray_fn_unary(name, attrs, fn);
    RAY_FN_SET_OPCODE(obj, opcode);
    reg_bind(name, obj);
    ray_release(obj);
}

static void register_vary(const char* name, uint8_t attrs, ray_vary_fn fn) {
    ray_t* obj = ray_fn_vary(name, attrs, fn);
    reg_bind(name, obj);
    ray_release(obj);
}

static void ray_register_builtins(void) {
    register_binary_op("+",   RAY_FN_ATOMIC, ray_add_fn, OP_ADD);
    register_binary_op("-",   RAY_FN_ATOMIC, ray_sub_fn, OP_SUB);
    register_binary_op("*",   RAY_FN_ATOMIC, ray_mul_fn, OP_MUL);
    register_binary_op("/",   RAY_FN_ATOMIC, ray_div_fn, OP_DIV);
    register_binary_op("%",   RAY_FN_ATOMIC, ray_mod_fn, OP_MOD);
    register_binary_op(">",   RAY_FN_ATOMIC, ray_gt_fn,  OP_GT);
    register_binary_op("<",   RAY_FN_ATOMIC, ray_lt_fn,  OP_LT);
    register_binary_op(">=",  RAY_FN_ATOMIC, ray_gte_fn,    OP_GE);
    register_binary_op("<=",  RAY_FN_ATOMIC, ray_lte_fn,    OP_LE);
    register_binary_op("==",  RAY_FN_ATOMIC, ray_eq_fn,  OP_EQ);
    register_binary_op("!=",  RAY_FN_ATOMIC, ray_neq_fn,    OP_NE);
    /* Special-form so args are passed unevaluated and the kernel can
     * short-circuit on the first determining scalar (matches v1 and the
     * Lisp/Clojure convention). */
    register_vary("and", RAY_FN_SPECIAL_FORM, ray_and_vary_fn);
    register_vary("or",  RAY_FN_SPECIAL_FORM, ray_or_vary_fn);
    register_unary_op("not",  RAY_FN_NONE,   ray_not_fn, OP_NOT);
    register_unary_op("neg",  RAY_FN_ATOMIC, ray_neg_fn, OP_NEG);
    register_unary("round",   RAY_FN_ATOMIC, ray_round_fn);
    register_unary_op("floor", RAY_FN_ATOMIC, ray_floor_fn, OP_FLOOR);
    register_unary_op("ceil",  RAY_FN_ATOMIC, ray_ceil_fn,  OP_CEIL);
    register_unary_op("abs",   RAY_FN_ATOMIC, ray_abs_fn,  OP_ABS);
    register_unary_op("sqrt",  RAY_FN_ATOMIC, ray_sqrt_fn, OP_SQRT);
    register_unary_op("log",   RAY_FN_ATOMIC, ray_log_fn,  OP_LOG);
    register_unary_op("exp",   RAY_FN_ATOMIC, ray_exp_fn,  OP_EXP);
    /* No DAG opcode yet — registered as plain binary atomic.  Vector
     * broadcasting goes through the ray_eval atomic dispatch.  Adding
     * OP_POW + libm-vectorised expr.c arms is a perf follow-up. */
    register_binary("pow", RAY_FN_ATOMIC, ray_pow_fn);
    /* Partial-sort top/bottom-N: O(N log K) bounded-heap fast path
     * via topk_indices_single, falls back to full sort for unsupported
     * types.  Per-group usage works through the eval-level scatter. */
    register_binary("top", RAY_FN_NONE, ray_top_fn);
    register_binary("bot", RAY_FN_NONE, ray_bot_fn);
    /* pearson_corr: 2-input scalar reducer.  Marked AGGR + LAZY_AWARE so
     * the planner picks it up via is_streaming_aggr_binary_call and lowers
     * a `(pearson_corr x y)` reference inside `(select ... by ...)` to an
     * OP_PEARSON_CORR DAG node — single-pass vectorized hash-agg.  The
     * ray_pearson_corr_fn body remains the fallback for non-vectorizable
     * shapes (LIST inputs, eval-level scatter on unsupported key types). */
    /* NOT lazy-aware: ray_pearson_corr_fn has no lazy branch (no
     * lazy_append shell), so the flag made eval hand it raw lazy handles
     * that it rejected with a bogus "expects two vectors" type error.
     * Without the flag eval materializes lazy args before the call. */
    register_binary("pearson_corr", RAY_FN_AGGR, ray_pearson_corr_fn);

    /* Special forms */
    register_binary("set", RAY_FN_SPECIAL_FORM | RAY_FN_RESTRICTED, ray_set_fn);
    register_binary("let", RAY_FN_SPECIAL_FORM, ray_let_fn);
    register_vary("if",    RAY_FN_SPECIAL_FORM, ray_cond_fn);
    register_vary("do",    RAY_FN_SPECIAL_FORM, ray_do_fn);
    register_vary("fn",    RAY_FN_SPECIAL_FORM, ray_fn);

    /* Aggregation builtins */
    /* RAY_FN_LAZY_AWARE: these fns have 'if (ray_is_lazy(x)) return ray_lazy_append(...)' shells
     * and must NOT have their args materialised by the dispatcher. */
    register_unary("sum",   RAY_FN_AGGR | RAY_FN_LAZY_AWARE, ray_sum_fn);
    register_unary("count", RAY_FN_AGGR | RAY_FN_LAZY_AWARE, ray_count_fn);
    register_unary("avg",   RAY_FN_AGGR | RAY_FN_LAZY_AWARE, ray_avg_fn);
    register_unary("min",   RAY_FN_AGGR | RAY_FN_LAZY_AWARE, ray_min_fn);
    register_unary("max",   RAY_FN_AGGR | RAY_FN_LAZY_AWARE, ray_max_fn);
    register_unary("first", RAY_FN_NONE | RAY_FN_LAZY_AWARE, ray_first_fn);
    register_unary("last",  RAY_FN_NONE | RAY_FN_LAZY_AWARE, ray_last_fn);
    /* med/dev/stddev/var materialise inline (no ray_lazy_append shell) — not LAZY_AWARE */
    register_unary("med",   RAY_FN_AGGR, ray_med_fn);
    register_unary("dev",        RAY_FN_AGGR, ray_dev_fn);
    register_unary("stddev",     RAY_FN_AGGR, ray_stddev_fn);
    register_unary("stddev_pop", RAY_FN_AGGR, ray_stddev_pop_fn);
    register_unary("dev_pop",    RAY_FN_AGGR, ray_stddev_pop_fn);
    register_unary("var",        RAY_FN_AGGR, ray_var_fn);
    register_unary("var_pop",    RAY_FN_AGGR, ray_var_pop_fn);

    /* Error handling */
    register_unary("raise", RAY_FN_NONE, ray_raise_fn);
    register_binary("try",  RAY_FN_SPECIAL_FORM, ray_try_fn);

    /* Higher-order functions */
    register_vary("map",    RAY_FN_NONE, ray_map_fn);
    register_vary("pmap",   RAY_FN_NONE, ray_pmap_fn);
    register_vary("fold",   RAY_FN_NONE, ray_fold_fn);
    register_vary("scan",   RAY_FN_NONE, ray_scan_fn);
    register_binary("filter", RAY_FN_NONE, ray_filter_fn);
    register_vary("apply",  RAY_FN_NONE, ray_apply_fn);

    /* Collection operations */
    register_unary("distinct", RAY_FN_NONE | RAY_FN_LAZY_AWARE, ray_distinct_fn);
    register_binary("in",      RAY_FN_NONE, ray_in_fn);
    register_binary("except",  RAY_FN_NONE, ray_except_fn);
    register_binary("union",   RAY_FN_NONE, ray_union_fn);
    register_binary("sect",    RAY_FN_NONE, ray_sect_fn);
    register_binary("take",    RAY_FN_NONE, ray_take_fn);
    register_binary("at",      RAY_FN_NONE, ray_at_fn);
    register_binary("find",    RAY_FN_NONE, ray_find_fn);
    register_unary("reverse",  RAY_FN_NONE | RAY_FN_LAZY_AWARE, ray_reverse_fn);
    register_unary("til",      RAY_FN_NONE, ray_til_fn);

    /* Sorting operations */
    register_unary("asc",      RAY_FN_NONE | RAY_FN_LAZY_AWARE, ray_asc_fn);
    register_unary("desc",     RAY_FN_NONE | RAY_FN_LAZY_AWARE, ray_desc_fn);
    register_unary("iasc",     RAY_FN_NONE, ray_iasc_fn);
    register_unary("idesc",    RAY_FN_NONE, ray_idesc_fn);
    register_unary("rank",     RAY_FN_NONE, ray_rank_fn);
    register_binary("xasc",    RAY_FN_NONE, ray_xasc_fn);
    register_binary("xdesc",   RAY_FN_NONE, ray_xdesc_fn);

    /* Table operations */
    register_vary("list",      RAY_FN_NONE, ray_list_fn);
    register_binary("table",   RAY_FN_NONE, ray_table_fn);
    register_unary("key",      RAY_FN_NONE, ray_key_fn);
    register_unary("value",    RAY_FN_NONE, ray_value_fn);
    register_binary("union-all",      RAY_FN_NONE, ray_union_all_fn);
    /* table-distinct removed — distinct dispatches on type */

    /* Query operations */
    register_vary("select",    RAY_FN_SPECIAL_FORM, ray_select);
    register_vary("window",    RAY_FN_SPECIAL_FORM, ray_window_fn);
    register_vary("update",    RAY_FN_SPECIAL_FORM | RAY_FN_RESTRICTED, ray_update);
    register_vary("insert",    RAY_FN_SPECIAL_FORM | RAY_FN_RESTRICTED, ray_insert);
    register_vary("upsert",    RAY_FN_SPECIAL_FORM | RAY_FN_RESTRICTED, ray_upsert);
    /* xbar is registered NON-atomic so the call path lands in
     * ray_xbar_fn(VEC, scalar) directly.  ray_xbar_fn handles the
     * vector fast path itself (tight per-element loop, no per-atom
     * allocation) and recurses through atomic_map_binary for the rare
     * (collection, collection) zip case. */
    register_binary("xbar",    RAY_FN_NONE,   ray_xbar_fn);

    /* Join operations */
    register_vary("left-join",   RAY_FN_NONE, ray_left_join_fn);
    register_vary("inner-join",  RAY_FN_NONE, ray_inner_join_fn);
    register_vary("anti-join",   RAY_FN_NONE, ray_anti_join_fn);
    register_vary("window-join", RAY_FN_SPECIAL_FORM, ray_window_join_fn);
    register_vary("window-join1", RAY_FN_SPECIAL_FORM, ray_window_join1_fn);
    register_vary("asof-join",   RAY_FN_NONE, ray_asof_join_fn);

    /* I/O builtins */
    register_vary("println",    RAY_FN_NONE, ray_println_fn);
    register_vary("show",       RAY_FN_NONE, ray_show_fn);
    register_vary("format",     RAY_FN_NONE, ray_format_fn);
    register_binary("as",       RAY_FN_NONE, ray_cast_fn);
    register_unary("type",      RAY_FN_NONE, ray_type_fn);
    register_unary("read",      RAY_FN_RESTRICTED, ray_read_file_fn);
    register_binary("write",    RAY_FN_RESTRICTED, ray_write_file_fn);
    register_unary("exit",      RAY_FN_RESTRICTED, ray_exit_fn);
    register_vary("resolve",    RAY_FN_SPECIAL_FORM, ray_resolve_fn);
    register_vary("timeit",     RAY_FN_SPECIAL_FORM, ray_timeit_fn);

    /* Additional builtins (ported from rayforce) */
    register_vary("enlist",     RAY_FN_NONE, ray_enlist_fn);
    register_binary("dict",     RAY_FN_NONE, ray_dict_fn);
    /* nil? stays ATOM-LEVEL (RAY_FN_NONE): rayfall's `nil?` asks "is this whole
     * value the null" (`(nil? (til 5))` -> `false`, `(nil? (+ 1 2))` -> `false`),
     * and base tests pin that.  q `null`'s elementwise-at-depth broadcast lives
     * in the q-layer QK_NULL wrapper (q_null_wrap, src/qlang/q_registry.c), which
     * drives atomic_map_unary(ray_nil_fn, …) itself — so q semantics stay in the
     * registry (CLAUDE.md rule 4), never in the base builtin. */
    register_unary("nil?",      RAY_FN_NONE, ray_nil_fn);
    register_unary("where",     RAY_FN_NONE, ray_where_fn);
    register_unary("group",     RAY_FN_NONE, ray_group_fn);
    register_binary("concat",   RAY_FN_NONE, ray_concat_fn);
    register_unary("raze",      RAY_FN_NONE, ray_raze_fn);
    register_unary("ungroup",   RAY_FN_NONE, ray_ungroup_fn);
    register_binary("within",   RAY_FN_NONE, ray_within_fn);
    register_binary("div",      RAY_FN_ATOMIC, ray_idiv_fn);
    register_binary("rand",     RAY_FN_NONE, ray_rand_fn);
    register_binary("bin",      RAY_FN_NONE, ray_bin_fn);
    register_binary("binr",     RAY_FN_NONE, ray_binr_fn);
    register_vary("map-left",   RAY_FN_NONE, ray_map_left_fn);
    register_vary("map-right",  RAY_FN_NONE, ray_map_right_fn);

    /* String operations */
    register_binary("split",     RAY_FN_NONE, ray_split_fn);

    /* GUID generation */
    register_unary("guid",       RAY_FN_NONE, ray_guid_fn);

    /* In-place mutation */
    register_vary("alter",       RAY_FN_SPECIAL_FORM, ray_alter_fn);

    /* Pattern matching */
    register_binary("like",      RAY_FN_NONE, ray_like_fn);

    /* Temporal clocks */
    register_unary("date",       RAY_FN_NONE, ray_date_clock_fn);
    register_unary("time",       RAY_FN_NONE, ray_time_clock_fn);
    register_unary("timestamp",  RAY_FN_NONE, ray_timestamp_clock_fn);

    /* Temporal field accessors: unary builtins that map 1:1 onto
     * ray_temporal_extract.  Registered here so `(ss ts)` / `(dd d)`
     * participate in the normal call machinery and `ts.ss` / `d.dd`
     * resolve through env_resolve's "is segment a callable" lookup
     * instead of a bespoke sym→field table. */
    register_unary("ss",         RAY_FN_NONE, ray_extract_ss_fn);
    register_unary("hh",         RAY_FN_NONE, ray_extract_hh_fn);
    register_unary("minute",     RAY_FN_NONE, ray_extract_minute_fn);
    register_unary("yyyy",       RAY_FN_NONE, ray_extract_yyyy_fn);
    register_unary("mm",         RAY_FN_NONE, ray_extract_mm_fn);
    register_unary("dd",         RAY_FN_NONE, ray_extract_dd_fn);
    register_unary("dow",        RAY_FN_NONE, ray_extract_dow_fn);
    register_unary("doy",        RAY_FN_NONE, ray_extract_doy_fn);

    /* Eval, print, meta */
    register_unary("eval",       RAY_FN_NONE, ray_eval_builtin_fn);
    register_vary("print",       RAY_FN_NONE, ray_print_fn);
    register_unary("meta",       RAY_FN_NONE, ray_meta_fn);

    /* quote — special form (unevaluated argument) */
    register_vary("quote",       RAY_FN_SPECIAL_FORM, ray_quote_fn);

    register_vary("return",      RAY_FN_NONE, ray_return_fn);

    /* rc — reference count */
    register_unary("rc",         RAY_FN_NONE, ray_rc_fn);

    /* diverse — check if all elements unique */
    register_unary("diverse",    RAY_FN_NONE, ray_diverse_fn);

    /* get — dictionary/table lookup (alias for at) */
    register_binary("get",       RAY_FN_NONE, ray_get_fn);

    /* remove — remove key from dict */
    register_binary("remove",    RAY_FN_NONE, ray_remove_fn);

    /* row — single row from table */
    register_binary("row",       RAY_FN_NONE, ray_row_fn);

    /* env — list all global environment bindings */
    register_unary("env",        RAY_FN_NONE, ray_env_fn);

    /* Directional fold/scan variants */
    register_vary("fold-left",   RAY_FN_NONE, ray_fold_left_fn);
    register_vary("fold-right",  RAY_FN_NONE, ray_fold_right_fn);
    register_vary("scan-left",   RAY_FN_NONE, ray_scan_left_fn);
    register_vary("scan-right",  RAY_FN_NONE, ray_scan_right_fn);

    register_vary("del",          RAY_FN_SPECIAL_FORM | RAY_FN_RESTRICTED, ray_del_fn);
    register_vary("modify",     RAY_FN_RESTRICTED, ray_modify_fn);
    register_vary("pivot",      RAY_FN_NONE, ray_pivot_fn);
    register_unary("sym-name",   RAY_FN_NONE, ray_sym_name_fn);
    register_binary("unify",     RAY_FN_NONE, ray_unify_fn);
    register_binary("xrank",     RAY_FN_NONE, ray_xrank_fn);

    /* Per-vector accelerator indices (see src/ops/idxop.h) */
    register_unary (".idx.zone",   RAY_FN_NONE, ray_idx_zone_fn);
    register_unary (".idx.hash",   RAY_FN_NONE, ray_idx_hash_fn);
    register_unary (".idx.sort",   RAY_FN_NONE, ray_idx_sort_fn);
    register_unary (".idx.bloom",  RAY_FN_NONE, ray_idx_bloom_fn);
    register_unary (".idx.drop",   RAY_FN_NONE, ray_idx_drop_fn);
    register_unary (".idx.has?",   RAY_FN_NONE, ray_idx_has_fn);
    register_unary (".idx.info",   RAY_FN_NONE, ray_idx_info_fn);

    /* Semantic attributes (see src/ops/idxop.c: (.attr.*) family) */
    register_binary(".attr.set",   RAY_FN_NONE, ray_attr_set_fn);
    register_unary (".attr.get",   RAY_FN_NONE, ray_attr_get_fn);
    register_unary (".attr.drop",  RAY_FN_NONE, ray_attr_drop_fn);

    /* Linked columns (see src/ops/linkop.h) */
    register_binary(".col.link",   RAY_FN_NONE, ray_link_fn);
    register_unary (".col.unlink", RAY_FN_NONE, ray_unlink_fn);
    register_unary (".col.link?",  RAY_FN_NONE, ray_link_p_fn);
    register_unary (".col.target", RAY_FN_NONE, ray_link_target_fn);

    /* NOT lazy-aware: ray_strlen_fn has no lazy branch and there is no
     * OP_STRLEN chain opcode — the flag made eval pass raw lazy handles
     * that fell through to the eager paths and errored.  Without the
     * flag eval materializes lazy args before the call. */
    register_unary("strlen",               RAY_FN_NONE, ray_strlen_fn);
}

/* ══════════════════════════════════════════
 * Runtime lifecycle
 * ══════════════════════════════════════════ */

ray_err_t ray_lang_init(void) {
    ray_err_t err = ray_env_init();
    if (err != RAY_OK) return err;
    ray_register_builtins();
    return RAY_OK;
}

void ray_lang_destroy(void) {
    if (__VM && __VM->raise_val) { ray_release(__VM->raise_val); __VM->raise_val = NULL; }
    ray_env_destroy();
}

/* ══════════════════════════════════════════
 * Tree-walking evaluator
 * ══════════════════════════════════════════ */

ray_t* ray_eval(ray_t* obj) {
    if (!obj || RAY_IS_ERR(obj)) return obj;

    /* All eval-context state (depth, scope, restricted) lives
     * on the per-thread VM — a thread must bind one before evaluating. */
    if (RAY_UNLIKELY(!__VM))
        return ray_error("state", "no VM bound to this thread");

    if (__VM->eval_depth == 0)
        affine_sum_cache_clear();

    /* Check for external interrupt (e.g. Ctrl-C from REPL) */
    if (g_eval_interrupted) return ray_error("limit", "interrupted");

    if (++__VM->eval_depth > RAY_EVAL_MAX_DEPTH) {
        __VM->eval_depth--;
        return ray_error("limit", "eval depth exceeded");
    }

    ray_t* ret;

    /* Atoms: return themselves (retain) */
    if (ray_is_atom(obj)) {
        /* Name reference: resolve from env (unflagged default; ATTR_QUOTED clear) */
        if (obj->type == -RAY_SYM && !(obj->attrs & ATTR_QUOTED)) {
            /* Check for null keyword — compare by string, not cached sym_id,
             * because sym table may be reinitialized between test runs */
            {
                ray_t* name_str = ray_sym_str(obj->i64);
                if (name_str && ray_str_len(name_str) == 4 &&
                    memcmp(ray_str_ptr(name_str), "null", 4) == 0) {
                    ray_release(name_str);
                    ret = RAY_NULL_OBJ; goto out;
                }
                if (name_str) ray_release(name_str);
            }

            ray_t* val = ray_env_resolve(obj->i64);
            if (!val) {
                ray_t* ns = ray_sym_str(obj->i64);
                if (ns) {
                    ret = ray_error("name", "'%.*s' undefined",
                                    (int)ray_str_len(ns), ray_str_ptr(ns));
                    ray_release(ns);
                } else {
                    ret = ray_error("name", NULL);
                }
                goto out;
            }
            /* env_resolve may also return a real error (e.g. nyi from a
             * parted-target link deref inside the dotted walker) — surface
             * it directly rather than treating it as a found value. */
            if (RAY_IS_ERR(val)) { ret = val; goto out; }
            /* env_resolve hands back an owned ref; no extra retain. */
            ret = val; goto out;
        }
        /* Literal symbol (ATTR_QUOTED set).  Inside a query, a literal that
         * names a from-table COLUMN resolves to that column (B3 Part 2).  We
         * consult ONLY the active query table's column set — never the env
         * scope chain — so a literal never captures a lambda/let local, and
         * the rule fires only while a query is active (ray_active_query_table
         * is NULL otherwise).  A literal naming no column returns itself. */
        if (obj->type == -RAY_SYM) {
            ray_t* qt = ray_active_query_table();
            if (qt && qt->type == RAY_TABLE) {
                ray_t* col = ray_table_get_col(qt, obj->i64);
                if (col) { ray_retain(col); ret = col; goto out; }
            }
        }
        ray_retain(obj);
        ret = obj; goto out;
    }

    /* Non-list vectors (incl. RAY_DICT/RAY_TABLE): return themselves —
     * dict literals are self-evaluating; values stay unevaluated.  Use
     * the (dict ...) builtin for evaluated construction. */
    if (obj->type != RAY_LIST) { ray_retain(obj); ret = obj; goto out; }

    /* Empty list */
    if (ray_len(obj) == 0) { ray_retain(obj); ret = obj; goto out; }

    /* List: evaluate first element, dispatch by type */
    ray_t** elems = (ray_t**)ray_data(obj);
    ray_t* head = ray_eval(elems[0]);
    if (RAY_IS_ERR(head)) { ret = head; goto out; }

    /* A symbol in functional position names the function to apply.  A name
     * head (e.g. from `(quote f)`) already resolved during head-eval above;
     * this handles a literal-symbol head (e.g. from `(list 'f 1)`), which
     * would otherwise fall through to the `type` error below. */
    if (head->type == -RAY_SYM) {
        ray_t* fn = ray_env_resolve(head->i64);
        if (!fn) {
            ray_t* ns = ray_sym_str(head->i64);
            if (ns) {
                ret = ray_error("name", "'%.*s' undefined",
                                (int)ray_str_len(ns), ray_str_ptr(ns));
                ray_release(ns);
            } else {
                ret = ray_error("name", NULL);
            }
            ray_release(head);
            goto out;
        }
        /* env_resolve may also surface a real error (e.g. nyi from a
         * dotted-target deref) — propagate it directly. */
        if (RAY_IS_ERR(fn)) { ray_release(head); ret = fn; goto out; }
        ray_release(head);
        head = fn;   /* env_resolve hands back an owned ref; no extra retain. */
    }

    int64_t n = ray_len(obj);

    switch (head->type) {
        case RAY_UNARY: {
            if (n != 2) { ray_release(head); ret = ray_error("arity", "expected 1 arg, got %d", (int)(n-1)); goto out; }
            if (fn_is_restricted(head)) { ray_release(head); ret = ray_error("access", "restricted"); goto out; }
            ray_unary_fn fn = (ray_unary_fn)(uintptr_t)head->i64;
            uint8_t fn_attrs = head->attrs;
            if (fn == (ray_unary_fn)ray_sum_fn) {
                int handled = 0;
                ray_t* fast = try_sum_affine_expr(elems[1], &handled);
                if (handled) {
                    ray_release(head);
                    ret = fast ? fast : ray_error("type", NULL);
                    goto out;
                }
            }
            if (fn == (ray_unary_fn)ray_count_fn) {
                int handled = 0;
                ray_t* fast = ray_try_count_select_expr(elems[1], &handled);
                if (handled) {
                    ray_release(head);
                    ret = fast ? fast : ray_error("type", NULL);
                    goto out;
                }
            }
            ray_t* arg = ray_eval(elems[1]);
            if (arg && RAY_IS_ERR(arg)) { ray_release(head); ret = arg; goto out; }
            /* Materialise lazy arg for non-lazy-aware fns.
             * arg is an owned ref (returned from ray_eval); materialise
             * consumes it — no extra ray_release needed after the call. */
            if (!(fn_attrs & RAY_FN_LAZY_AWARE) && arg && ray_is_lazy(arg)) {
                arg = ray_lazy_materialize(arg); /* consumes owned ref */
                if (!arg || RAY_IS_ERR(arg)) { ray_release(head); ret = arg ? arg : ray_error("type", NULL); goto out; }
            }
            ray_t* result;
            RAY_ASSERT_VALUE(arg);
            if (RAY_IS_NULL(arg)) {
                result = (fn == (ray_unary_fn)ray_nil_fn || fn == (ray_unary_fn)ray_type_fn)
                       ? fn(arg) : ray_error("type", NULL);
            } else if ((fn_attrs & RAY_FN_ATOMIC) && is_collection(arg))
                result = atomic_map_unary(fn, arg);
            else
                result = fn(arg);
            ray_release(head);
            if (arg) ray_release(arg);
            ret = result; goto out;
        }
        case RAY_BINARY: {
            if (n != 3) { ray_release(head); ret = ray_error("arity", "expected 2 args, got %d", (int)(n-1)); goto out; }
            if (fn_is_restricted(head)) { ray_release(head); ret = ray_error("access", "restricted"); goto out; }
            ray_binary_fn fn = (ray_binary_fn)(uintptr_t)head->i64;
            uint8_t fn_attrs = head->attrs;
            if (fn_attrs & RAY_FN_SPECIAL_FORM) {
                ray_release(head);
                ret = fn(elems[1], elems[2]); goto out;
            }
            /* q/kdb: operands evaluate RIGHT-to-left (basics/syntax.md) —
             * the right operand (incl. any `x:e` binding) runs first. */
            ray_t* right = ray_eval(elems[2]);
            if (right && RAY_IS_ERR(right)) {
                ray_release(head);
                ret = right; goto out;
            }
            ray_t* left = ray_eval(elems[1]);
            if (left && RAY_IS_ERR(left)) {
                ray_release(head); if (right) ray_release(right);
                ret = left; goto out;
            }
            /* Materialise lazy args for non-lazy-aware fns.
             * left/right are owned refs (returned from ray_eval); materialise
             * consumes them — no extra ray_release needed after each call. */
            if (!(fn_attrs & RAY_FN_LAZY_AWARE)) {
                if (left && ray_is_lazy(left)) {
                    left = ray_lazy_materialize(left); /* consumes owned ref */
                    if (!left || RAY_IS_ERR(left)) {
                        ray_release(head); if (right) ray_release(right);
                        ret = left ? left : ray_error("type", NULL); goto out;
                    }
                }
                if (right && ray_is_lazy(right)) {
                    right = ray_lazy_materialize(right); /* consumes owned ref */
                    if (!right || RAY_IS_ERR(right)) {
                        ray_release(head); if (left) ray_release(left);
                        ret = right ? right : ray_error("type", NULL); goto out;
                    }
                }
            }
            /* If either arg is NULL/void, only == and != can handle it */
            RAY_ASSERT_VALUE(left); RAY_ASSERT_VALUE(right);
            if (RAY_IS_NULL(left) || RAY_IS_NULL(right)) {
                if (fn == (ray_binary_fn)ray_eq_fn || fn == (ray_binary_fn)ray_neq_fn) {
                    ray_release(head);
                    ray_t* result = fn(left, right);
                    ray_release(left);
                    ray_release(right);
                    ret = result; goto out;
                }
                int8_t lt = left->type, rt = right->type;
                ray_release(head);
                ray_release(left);
                ray_release(right);
                ret = ray_error("type", "binary op: null operand not supported, got %s and %s", ray_type_name(lt), ray_type_name(rt)); goto out;
            }
            uint16_t fn_opcode = RAY_FN_OPCODE(head);
            ray_t* result;
            if ((fn_attrs & RAY_FN_ATOMIC) && (is_collection(left) || is_collection(right)))
                result = atomic_map_binary_op(fn, fn_opcode, left, right);
            else
                result = fn(left, right);
            ray_release(head);
            ray_release(left);
            ray_release(right);
            ret = result; goto out;
        }
        case RAY_VARY: {
            if (fn_is_restricted(head)) { ray_release(head); ret = ray_error("access", "restricted"); goto out; }
            ray_vary_fn fn = (ray_vary_fn)(uintptr_t)head->i64;
            if (head->attrs & RAY_FN_SPECIAL_FORM) {
                ray_release(head);
                ret = fn(elems + 1, n - 1); goto out;
            }
            int64_t argc = n - 1;
            if (argc > 64) { ray_release(head); ret = ray_error("domain", "call: too many args, max 64, got %lld", (long long)argc); goto out; }
            ray_t* args[64];
            /* q/kdb: argument expressions evaluate RIGHT-to-left (basics/syntax.md). */
            for (int64_t i = argc - 1; i >= 0; i--) {
                args[i] = ray_eval(elems[i + 1]);
                if (!args[i] || RAY_IS_ERR(args[i])) {
                    ray_t* err = (!args[i]) ? ray_error("type", NULL) : args[i];
                    for (int64_t j = i + 1; j < argc; j++) ray_release(args[j]);
                    ray_release(head);
                    ret = err; goto out;
                }
            }
            if (!(head->attrs & RAY_FN_LAZY_AWARE)) {
                ray_t* err = materialize_owned_args(args, argc);
                if (err) { ray_release(head); ret = err; goto out; }
            }
            ray_release(head);
            ray_t* result = fn(args, argc);
            for (int64_t i = 0; i < argc; i++) ray_release(args[i]);
            ret = result; goto out;
        }
        case RAY_LAMBDA: {
            int64_t argc = n - 1;
            if (argc > 64) { ray_release(head); ret = ray_error("domain", "call: too many args, max 64, got %lld", (long long)argc); goto out; }
            ray_t* args[64];
            /* q/kdb: argument expressions evaluate RIGHT-to-left (basics/syntax.md). */
            for (int64_t i = argc - 1; i >= 0; i--) {
                args[i] = ray_eval(elems[i + 1]);
                if (!args[i] || RAY_IS_ERR(args[i])) {
                    ray_t* err = (!args[i]) ? ray_error("type", NULL) : args[i];
                    for (int64_t j = i + 1; j < argc; j++) ray_release(args[j]);
                    ray_release(head);
                    ret = err; goto out;
                }
            }
            ray_t* result = call_lambda(head, args, argc);
            for (int64_t i = 0; i < argc; i++) ray_release(args[i]);
            ray_release(head);
            ret = result; goto out;
        }
        default: {
            int8_t head_type = head->type;
            ray_release(head);
            ret = ray_error("type", "eval: head of list is not callable, got %s", ray_type_name(head_type)); goto out;
        }
    }

out:
    __VM->eval_depth--;
    if (__VM->eval_depth == 0) ray_progress_end();
    /* §2.1 null-model invariant 16.4: every eval/op result flows through
     * here, so this is the suite-wide chokepoint that enforces "sentinel
     * present ⇒ HAS_NULLS set" across all tested producers.  Compiled out
     * in release (see vec.h).  Errors/NULL are no-ops in the validator. */
    ray_check_null_invariant(ret);
    return ret;
}
