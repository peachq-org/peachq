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

#ifndef RAY_EVAL_H
#define RAY_EVAL_H

#include <rayforce.h>
#include <float.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "core/platform.h"   /* RAY_INLINE */

/* ===== Function Attribute Flags (stored in attrs byte) ===== */

#define RAY_FN_NONE          0x00
#define RAY_FN_LEFT_ATOMIC   0x01  /* auto-map left arg over vectors */
#define RAY_FN_RIGHT_ATOMIC  0x02  /* auto-map right arg over vectors */
#define RAY_FN_ATOMIC        0x04  /* auto-map all args over vectors */
#define RAY_FN_AGGR          0x08  /* aggregation function */
#define RAY_FN_SPECIAL_FORM  0x10  /* receives unevaluated args */
#define RAY_FN_RESTRICTED    0x20  /* forbidden during -u restricted IPC evals */
#define RAY_FN_LAZY_AWARE    0x80  /* fn extends or starts lazy chains;
                                      dispatcher must NOT materialise its
                                      args. Without this flag, dispatcher
                                      forces concrete args. */

/* AST name flag (distinguishes symbol literal from variable reference) */
#define ATTR_QUOTED  0x20  /* -RAY_SYM atom with this flag SET = quoted/literal symbol;
                              CLEAR (default) = name reference, resolved at eval. */

/* Function type signatures */
typedef ray_t* (*ray_unary_fn)(ray_t*);
typedef ray_t* (*ray_binary_fn)(ray_t*, ray_t*);
typedef ray_t* (*ray_vary_fn)(ray_t**, int64_t);

/* DAG opcode stored in aux[0..1] for binary builtins with DAG-exec paths.
 * Eliminates dispatch table lookups in atomic_map_binary — just read the opcode. */
#define RAY_FN_OPCODE(fn)        (*(uint16_t*)(fn)->aux)
#define RAY_FN_SET_OPCODE(fn,op) (*(uint16_t*)(fn)->aux = (uint16_t)(op))

#define RAY_FN_Q_LOWER   0x40

#define LAMBDA_PARAMS(lam)    (((ray_t**)ray_data(lam))[0])
#define LAMBDA_BODY(lam)      (((ray_t**)ray_data(lam))[1])

/* ===== Engine API ===== */

/* Initialize the engine environment and builtins. */
ray_err_t ray_lang_init(void);
void     ray_lang_destroy(void);

/* Evaluate a parsed ray_t object tree. */
ray_t* ray_eval(ray_t* obj);

/* Print a ray_t value to a FILE stream. */
void ray_lang_print(FILE* fp, ray_t* val);

/* Interrupt support: allow external code (REPL signal handler) to request
 * that expression evaluation abort early. */
void ray_eval_request_interrupt(void);
void ray_eval_clear_interrupt(void);
int  ray_eval_is_interrupted(void);

/* Restricted mode: when true, builtins with RAY_FN_RESTRICTED are blocked. */
void ray_eval_set_restricted(bool on);
bool ray_eval_get_restricted(void);
/* Blocked mode (-b, reval): no update of a global or a file; the q layer enforces it. */
void ray_eval_set_blocked(bool on);
bool ray_eval_get_blocked(void);

/* ===== Engine builtins ===== */

/* Arithmetic */
ray_t* ray_add_fn(ray_t* a, ray_t* b);
ray_t* ray_sub_fn(ray_t* a, ray_t* b);
ray_t* ray_mul_fn(ray_t* a, ray_t* b);
ray_t* ray_div_fn(ray_t* a, ray_t* b);
ray_t* ray_idiv_fn(ray_t* a, ray_t* b);
ray_t* ray_mod_fn(ray_t* a, ray_t* b);

/* Comparison tolerance E=2^-43 (qdocs basics/precision.md): x=y iff |x-y| <= E*max(|x|,|y|),
 * shared by =/<>/orderings, q `~` (q_match_rec), the DAG constant fold and the vector lanes;
 * applied only where an operand is real/float/datetime, gated by the caller.  Infinities
 * compare exactly (±0w=±0w; the law covers FINITE floats), a NaN equals nothing.  This is the
 * exact inequality, NOT the integer-ULP approximation: ULP is a superset at binade bottoms, so
 * it cannot be swapped in without re-checking the pinned band grid in
 * .aiCompareTest.  Forced inline and branch-free (no early
 * return, no fmax): the vector lanes call it inside loops that must vectorize, and GCC's
 * early inliner otherwise leaves the call in place until after the vectorizer has run.
 * ray_cmp_tol_far is its complement on non-NaN pairs and false on a NaN, which a lane's own
 * NaN roster then decides.  An infinite side caps the bound at DBL_MAX, so of the infinities
 * only an equal pair, whose difference is NaN, is not far. */
RAY_INLINE int ray_cmp_tol_far(double x, double y) {
    double ax = fabs(x), ay = fabs(y), t = 0x1p-43 * (ax > ay ? ax : ay);
    return fabs(x - y) > (t < DBL_MAX ? t : DBL_MAX);
}
RAY_INLINE int ray_cmp_tol_eq(double x, double y) { return (x == x) & (y == y) & !ray_cmp_tol_far(x, y); }
ray_t* ray_gt_fn(ray_t* a, ray_t* b);
ray_t* ray_lt_fn(ray_t* a, ray_t* b);
ray_t* ray_gte_fn(ray_t* a, ray_t* b);
ray_t* ray_lte_fn(ray_t* a, ray_t* b);
ray_t* ray_eq_fn(ray_t* a, ray_t* b);
ray_t* ray_neq_fn(ray_t* a, ray_t* b);

/* Lesser/Greater of two atoms: returns the WINNING OPERAND, owned, keeping that
 * operand's type — any result-tag promotion is the caller's.  Errors propagate
 * from the comparison. */
ray_t* ray_min2_fn(ray_t* a, ray_t* b);
ray_t* ray_max2_fn(ray_t* a, ray_t* b);

/* Logic */
ray_t* ray_and_fn(ray_t* a, ray_t* b);
ray_t* ray_or_fn(ray_t* a, ray_t* b);
ray_t* ray_and_vary_fn(ray_t** args, int64_t n);
ray_t* ray_or_vary_fn(ray_t** args, int64_t n);
ray_t* ray_not_fn(ray_t* x);
ray_t* ray_neg_fn(ray_t* x);

/* Aggregation */
ray_t* ray_sum_fn(ray_t* x);
ray_t* ray_count_fn(ray_t* x);
ray_t* ray_avg_fn(ray_t* x);
ray_t* ray_min_fn(ray_t* x);
ray_t* ray_max_fn(ray_t* x);
ray_t* ray_agg_runs(ray_unary_fn f, ray_t* x, const int64_t* lens, int64_t n);   /* sum/avg/min/max per run of x */
ray_t* ray_first_fn(ray_t* x);
ray_t* ray_last_fn(ray_t* x);
ray_t* ray_med_fn(ray_t* x);
ray_t* ray_dev_fn(ray_t* x);
ray_t* ray_stddev_fn(ray_t* x);
ray_t* ray_stddev_pop_fn(ray_t* x);
ray_t* ray_var_fn(ray_t* x);
ray_t* ray_var_pop_fn(ray_t* x);

/* Higher-order */
ray_t* ray_map_fn(ray_t** args, int64_t n);
ray_t* ray_pmap_fn(ray_t** args, int64_t n);
ray_t* ray_fold_fn(ray_t** args, int64_t n);
ray_t* ray_scan_fn(ray_t** args, int64_t n);
ray_t* ray_filter_fn(ray_t* vec, ray_t* mask);
ray_t* ray_apply_fn(ray_t** args, int64_t n);

/* Collection */
ray_t* ray_distinct_fn(ray_t* x);
ray_t* ray_in_fn(ray_t* val, ray_t* vec);
ray_t* ray_except_fn(ray_t* vec1, ray_t* vec2);
ray_t* ray_union_fn(ray_t* vec1, ray_t* vec2);
ray_t* ray_sect_fn(ray_t* vec1, ray_t* vec2);
ray_t* ray_take_fn(ray_t* vec, ray_t* n_obj);
ray_t* ray_at_fn(ray_t* vec, ray_t* idx);
ray_t* ray_find_fn(ray_t* vec, ray_t* val);
ray_t* ray_distinct_rows_fn(ray_t* x);   /* typed vector x: the rows that open a key (first occurrences), ascending */
/* Find over rows.  dom: k columns of one length; probe: k columns of length m or 1 (broadcast).  ray_find_rows_fn:
 * the smallest domain row equal to each probe row, 0N for a miss (an I64 vector of m).  ray_find_rows_class_fn:
 * every such row per probe row in row order (a list of m I64 vectors).  Columns borrowed; owned result or error.
 * eq decides a pair of cells where either column is boxed: the caller's sameness for a nested value. */
typedef int (*ray_cell_eq_t)(ray_t* a, ray_t* b);
/* Needle count up to which a same-type vector probe is one typed scan per needle rather than a hashset over the
 * whole domain.  Measured on a 1M sym domain: the build ~30ns/slot, a scan ~0.2ns/slot, so the crossover is
 * ~140 needles when every needle sits at the END; 64 keeps the scan side under half the build even then. */
#define FIND_SCAN_NEEDLES 64
ray_t* ray_find_rows_fn(ray_t* const* dom, ray_t* const* probe, int64_t k, int64_t m, ray_cell_eq_t eq);
ray_t* ray_find_rows_class_fn(ray_t* const* dom, ray_t* const* probe, int64_t k, int64_t m, ray_cell_eq_t eq);
ray_t* ray_til_fn(ray_t* x);
ray_t* ray_reverse_fn(ray_t* x);

/* Table construction */
ray_t* ray_list_fn(ray_t** args, int64_t n);
ray_t* ray_table_fn(ray_t* names, ray_t* cols);
ray_t* ray_key_fn(ray_t* x);
ray_t* ray_value_fn(ray_t* x);

/* Query */
ray_t* ray_select_fn(ray_t** args, int64_t n);
ray_t* ray_window_fn(ray_t** args, int64_t n);
ray_t* ray_update_fn(ray_t** args, int64_t n);
ray_t* ray_insert_fn(ray_t** args, int64_t n);
ray_t* ray_upsert_fn(ray_t** args, int64_t n);
ray_t* ray_xbar_fn(ray_t* col, ray_t* bucket);

/* Joins */
ray_t* ray_left_join_fn(ray_t** args, int64_t n);
ray_t* ray_inner_join_fn(ray_t** args, int64_t n);
ray_t* ray_window_join_fn(ray_t** args, int64_t n);
ray_t* ray_window_join1_fn(ray_t** args, int64_t n);

/* I/O */
ray_t* ray_println_fn(ray_t** args, int64_t n);
ray_t* ray_read_file_fn(ray_t* path_obj);
ray_t* ray_write_file_fn(ray_t* path_obj, ray_t* content);

/* Cast and type */
ray_t* ray_cast_fn(ray_t* type_sym, ray_t* val);
ray_t* ray_type_fn(ray_t* val);

/* Special forms */
ray_t* ray_set_fn(ray_t* name_obj, ray_t* val_expr);
ray_t* ray_let_fn(ray_t* name_obj, ray_t* val_expr);
ray_t* ray_cond_fn(ray_t** args, int64_t n);
ray_t* ray_do_fn(ray_t** args, int64_t n);
ray_t* ray_fn(ray_t** args, int64_t n);
ray_t* ray_raise_fn(ray_t* val);
ray_t* ray_try_fn(ray_t* expr, ray_t* handler_expr);

/* ── Call-head descriptor (ADR 0002 Option A) ──────────────────────────────
 * peachq commits to one object model: a q parse tree is a `ray_t` whose call
 * heads are function VALUES (`parse "2+3"` -> `(+<fn>; 2; 3)`).  The query
 * planner keys on name-reference SYMBOL
 * heads (`-RAY_SYM`), so a value head would miss special-form detection and
 * `resolve_*_dag`.  This helper is the SINGLE place that recognises a
 * function-value head and yields the two things the sym-keyed sites need: the
 * head's interned NAME (so name/sym-id-keyed resolvers work unchanged) and the
 * value itself.  A function object stores its name in `aux[2..15]`
 * (`ray_fn_name`), read inline here so eval.h needs no env.h (which would be a
 * circular include).  `ray_env_get` is declared in <rayforce.h>.
 *
 * True iff `head` is a function VALUE usable directly as a call head
 * (RAY_UNARY / RAY_BINARY / RAY_VARY).  On a hit, fills `*out_fn` (may be NULL)
 * with the value itself (a BORROWED alias — no retain) and returns true.
 *
 * `*out_sym` (may be NULL) receives a NAME id ONLY for semantic routing.  It is
 * the value's interned aux-name id when the value IS the canonical env binding
 * of that name (`ray_env_get == head`) OR it is a q-registry-blessed wrapper
 * (RAY_FN_Q_LOWER set, not env-identical — authorised to route by its canonical
 * lowering name); otherwise -1.  The -1 guard keeps a flag-less custom /
 * look-alike fn (built with `ray_fn_*` merely SHARING a builtin's name) from
 * being lowered as the like-named builtin — it must run its own code via the
 * generic call / eval path (name-agnostic, always safe).
 *
 * Returns false for a symbol head, quoted literal, list, atom, or a bare lambda
 * value (lambda heads carry no canonical aux name; handled by the generic apply
 * path, not this fast head-check). */
static inline bool ray_head_is_fn_value(ray_t* head, int64_t* out_sym,
                                        ray_t** out_fn) {
    if (!head) return false;
    if (head->type == RAY_UNARY || head->type == RAY_BINARY ||
        head->type == RAY_VARY) {
        if (out_sym) {
            const char* nm  = (const char*)head->aux + 2;  /* == ray_fn_name */
            int64_t     sym = ray_sym_intern(nm, strlen(nm));
            bool env_identical = (ray_env_get(sym) == head);
            if (env_identical) {
                /* the canonical builtin object — name-route as today. */
                *out_sym = sym;
            } else if (head->attrs & RAY_FN_Q_LOWER) {
                /* An peachq-blessed q wrapper: a value that is NOT the env
                 * binding of its aux-name but explicitly opts into routing by
                 * that canonical name (== != take drop), so it hits the same
                 * DAG op / decline as the like-named builtin.  Its own impl
                 * still runs when called directly, so string `=` / arg-swap `#`
                 * semantics survive.  Gating on `!env_identical` keeps the
                 * blessing scoped to genuine wrappers: an accidental flag on a
                 * real builtin would already route canonically above, and a
                 * flag-less look-alike still falls through to the -1 guard. */
                *out_sym = sym;
            } else {
                /* Canonical-identity guard: a flag-less non-canonical value
                 * (custom / look-alike fn) must run its own code, not be
                 * lowered as the like-named builtin. */
                *out_sym = -1;
            }
        }
        if (out_fn) *out_fn = head;
        return true;
    }
    return false;
}

#endif /* RAY_EVAL_H */
