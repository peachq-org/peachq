/* q_eval — THE q evaluator (eval-rebuild cutover, spec 2026-07-23):
 * q_parse -> q_eval -> q_fmt; no lowering pass, no ray_eval, no base hooks.
 * Semantics live in the apply module / values, never in walker control flow
 * (the escape-hatch rule).  Fn values travel as (value, manifest-row) pairs
 * from q_registry_lookup_row / q_registry_row_of — never via provenance. */
#ifndef Q_EVAL_H
#define Q_EVAL_H

#include <rayforce.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>

struct q_op;

/* Walker over the RAW q_parse tree; returns OWNED (RAY_ERROR on failure). */
ray_t* q_eval(ray_t* node);

extern volatile sig_atomic_t q_eval_stop_pending;   /* SIGINT → `'stop` (console-architecture); take = one load */
int q_eval_interrupt_post(void);      /* the handler's: answers the unserviced count */
int q_eval_interrupt_consume(void);
void q_eval_interrupt_served(void);   /* a human or client saw the stop: the count restarts */
/* A deadline is the interrupt on a timer, posted without counting toward the three-^C exit (console-architecture).
 * open arms ms from now (NULL, or 'limit nested too deep / 'nyi no timer thread in this build), `local` for
 * .pq.timeoutRun's, under which nothing suspends; close disarms the innermost and, once it has passed, answers 'stop
 * for r (CONSUMED) whatever the call made of it.  fired: an armed one has passed.  pause/resume bracket a q))
 * suspension, which a `\T` deadline waits out with its clock stopped. */
ray_t* q_eval_deadline_open(int64_t ms, int local);
ray_t* q_eval_deadline_close(ray_t* r);
int  q_eval_deadline_local(void);
int  q_eval_deadline_fired(void);
int  q_eval_deadline_pause(void);   /* answers the token resume takes */
void q_eval_deadline_resume(int prev);
void q_eval_deadline_forked(void);   /* a forked child: no deadlines, and no timer thread until it arms one */
int q_eval_active(void);              /* a statement is in the walker (0 at an event-loop callback's entry) */
#define Q_EVAL_DEPTH_CEIL 2560          /* the walker's depth with every q)) reserve spent: the live-frame and env bounds */
typedef struct { int cap; uintptr_t floor; } q_eval_reserve_t;
q_eval_reserve_t q_eval_depth_reserve(void);   /* the debugger's headroom past the running depth and stack */
void q_eval_depth_restore(q_eval_reserve_t r);
int q_eval_stack_low(void);   /* the C stack is past its guard: a lambda application answers 'stack */
extern _Thread_local int q_eval_apply_giving;   /* a given kernel is running on this thread (q_eval_apply_given) */
static inline int q_eval_interrupt_take(void) {
    return q_eval_stop_pending && !q_eval_apply_giving ? q_eval_interrupt_consume() : 0;
}

/* The apply module — THE one dispatch home: valence/rank, projections,
 * family lifts, kernel calls, result construction; the native adverb engine
 * it dispatches into lives in q_adverb.c.  Args BORROWED (C-NULL = elided
 * hole), result OWNED; `row` is fv's manifest row when known, NULL otherwise. */
ray_t* q_eval_apply(ray_t* fv, const struct q_op* row, ray_t** args, int64_t n);
/* q_eval_apply for an argument list as WRITTEN (the evaluator's application arm): an argument whose value is the
 * projection hole is that slot elided. */
ray_t* q_eval_apply_written(ray_t* fv, const struct q_op* row, ray_t** args, int64_t n);

/* THE materialization boundary (materialization phase 1, design 2026-07-24):
 * the ONE home for the force operation.  A lazy DAG handle is forced to a
 * concrete value; a concrete value (or error/NULL) passes through untouched.
 * CONSUMES v (args-borrowed/result-owned): a lazy input is released by the
 * force, a concrete input is returned as-is. */
ray_t* q_eval_apply_concrete(ray_t* v);

/* Debug tripwire (design obligation d): the "no RAY_LAZY crosses an observable
 * boundary" invariant, machine-enforced by the ASan gate.  Compiled out (no
 * release cost) unless DEBUG. */
#ifdef DEBUG
void q_eval_apply_assert_concrete(ray_t* v);
#define Q_ASSERT_CONCRETE(v) q_eval_apply_assert_concrete(v)
#else
#define Q_ASSERT_CONCRETE(v) ((void)(v))
#endif

/* Native adverb application (adv: 0=' 1=/ 2=\ 3=': 4=/: 5=\:) — the
 * q_adverb.c engine's one entry. */
ray_t* q_adverb_apply(int adv, ray_t* fv, const struct q_op* frow,
                      ray_t** args, int64_t n);
/* the Each replacement's test seam: PEACHQ_NO_REPLACE=1 (read at q_runtime_create) and its count */
void     q_adverb_seam_init(void);
uint64_t q_adverb_replaced(void);

/* The ONE value-apply entry (eval-tree vs value-object duality): apply an
 * already-EVALUATED head to already-evaluated args — fn values/carriers
 * through q_eval_apply, nouns through the indexing arm (dict/table/vector/
 * handle).  The seam for IPC (func;args) payloads, `.z` handler firing,
 * `@`/`.` dyadic and every C-side "call this q value" site.  Args BORROWED,
 * result OWNED. */
ray_t* q_eval_apply_value(ray_t* head, ray_t** args, int64_t n);
/* Amend (`@`/`.` at rank 3-4 on a data head, or projected with d open) with args[0] OWNED: the store writes in place
 * when that ref is the only one, so an accumulator amends without a copy per step.  Consumes args[0] unless it answers
 * NULL (not that shape).  local >= 0 names the frame local args[0] was read from at its last use: under Assign its
 * binding is given up for the store, and put back if the store fails. */
ray_t* q_eval_apply_amend_owned(ray_t* fv, ray_t** args, int64_t n, int64_t local);
/* Is node the last statement of the lambda now running?  No local is read after it. */
int q_eval_apply_last_statement(const ray_t* node);
/* A lambda given exactly its parameters, args[0] OWNED: its first parameter is bound with no second reference.
 * Consumes args[0] unless it answers NULL (not that shape). */
ray_t* q_eval_apply_lambda_owned(ray_t* fv, ray_t** args, int64_t n);
/* MODIFY IN PLACE (containers-architecture.md).  A data kernel is a unary or binary builtin at its own rank whose
 * row (its own, at that rank) is deterministic with no side effect, no iterator keyword's, and of the structural
 * family: applying it to plain data runs no q code, and it builds its own answer where a lifted family's is built
 * for it. */
int q_eval_apply_data_kernel(ray_t* fv, const struct q_op* row, int64_t n);
/* How the caller gives args[0] up.  parked 0: one binding still holds it beside the caller, and park drops that
 * reference (1: done), called only when the kernel asks for args[0]; parked then says it was.  parked 1 on entry:
 * the caller parked the binding itself and holds args[0] alone. */
typedef struct { int (*park)(void* ctx, ray_t* x); void* ctx; int parked; } q_eval_give_t;
/* q_eval_apply of a data kernel that may answer in args[0]'s own storage: args[0] is then NULL and the answer holds
 * its reference.  While the binding is parked no interrupt is taken, nothing stops in the debugger and an error is
 * dropped.  NULL: that error, or an argument no kernel is offered; args[0] is the caller's, unchanged in value
 * (a failed grow may have moved it), to put back and apply the ordinary way. */
ray_t* q_eval_apply_given(ray_t* fv, const struct q_op* row, ray_t** args, int64_t n, q_eval_give_t* give);
/* Is x the operand offered to fn, the kernel now applied?  The test alone: nothing is parked. */
int q_eval_apply_offers(const ray_t* x, void* fn);
extern _Thread_local int q_eval_apply_offered;   /* an offer is in flight on this thread: zero answers q_eval_apply_offers */
/* A kernel's question, asked once it knows it can answer in x: where x's one reference is held when x was offered to
 * fn, the kernel now applied, else NULL.  A kernel that takes it sets the slot NULL and returns that reference; on
 * an error the slot holds x unchanged. */
ray_t** q_eval_apply_gives(const ray_t* x, void* fn);
/* the codec's seam: a projection of head over args (C NULL = hole) built directly, never applied */
ray_t* q_eval_apply_proj_value(ray_t* head, ray_t** args, int64_t n);

/* The by-name front on that seam — apply the q global named name[0..n)
 * (or interned sym) to args (borrowed); owned result; an unbound name
 * answers 'name-of-it.  THE one home for a C-side "call the q function
 * called X": resolve, apply, release live here and nowhere else. */
ray_t* q_eval_apply_call_name(const char* name, size_t n, ray_t** args, int64_t argc);
ray_t* q_eval_apply_call_sym(int64_t sym, ray_t** args, int64_t argc);

/* `@` / `.` manifest-row entrypoints (q_ops.c): 2 args Apply/Index; 3 args
 * Trap on a callable head, Amend ternary on a data head; 4 args Amend
 * quaternary (machinery: ops/q_index.c; a sym-atom d name-lifts). */
ray_t* q_eval_at_wrap(ray_t** args, int64_t n);
ray_t* q_eval_dot_wrap(ray_t** args, int64_t n);

/* THE statement home: NUL-terminated q TEXT -> its value, OWNED (an error
 * value on failure).  parse -> view intercept -> eval -> the assignment law:
 * a statement whose result is an assignment's — a view definition included —
 * answers the generic null (owner ruling 2026-09-05, `value "a:4"` shows
 * nothing while `value "a:b:4"` still sets both).  The console line, `value`
 * of a string and the IPC string request all come here; a door adds only its
 * own policy (display, `\d` restore, journal) on top.  Optional `parsed` is 0
 * only when the text never became a statement — the console line's return code
 * says "never ran" for a parse error and "ran and reported" for every other. */
ray_t* q_eval_statement(const char* src, int* parsed);

/* `value`/`get` one-apply body (ref/value.md); q `eval` is .q.eval:(-6!),
 * the q_bang.c internal arm over q_eval (basics/internal.md). */
ray_t* q_eval_value_wrap(ray_t* x);

/* `reval` (-24!, ref/eval.md:41-69): the tree evaluated as `eval` does, with restricted AND blocked set on any
 * handle, both restored on exit and on error.  _only: is the restriction in force reval's alone, so a read-only
 * system command may run (owner Q4)?  Under an outer -u 1 it never is. */
ray_t* q_eval_reval(ray_t* x);
int    q_eval_reval_only(void);

/* the ONE typed-vector element writer (result construction + amend leaves):
 * 0 on success, -1 when the width isn't reachable (callers splice); _ok = the
 * vec types it reaches, so gates stay in step with the writer. */
int q_eval_apply_store_elem(ray_t* vec, int64_t i, ray_t* e);
int q_eval_apply_store_elem_ok(int8_t t);

/* THE truthiness home (owner ruling 2026-07-15): materialize -> exclude
 * float/real -> `"b"$` cast -> boolean ATOM; only 0 is false, nulls are true.
 * CONSUMES v; on failure returns 0 with the owned error in *err. */
int q_eval_apply_truthy(ray_t* v, ray_t** err);

/* True iff v is applicable as a FUNCTION (native fn value or RAY_QFN
 * carrier) — the q_deriv_is_fn_value successor. */
int q_eval_apply_is_fn(ray_t* v);

/* native fn VALUE (RAY_UNARY/BINARY/VARY) — narrower than q_eval_apply_is_fn,
 * which also admits carriers and engine lambdas */
int q_eval_apply_is_fnval(ray_t* v);

/* fv applied to n arguments answers item by item — the atomic lift, as dispatch itself decides it */
int q_eval_apply_lifts_atomic(ray_t* fv, int64_t n);

/* RAY_QFN carriers (lambda/projection/derived verb/composition): child
 * slots in ray_data, kind in aux[0]. Named so -Wswitch catches missing arms. */
typedef enum { Q_EVAL_CAR_NONE = 0, Q_EVAL_CAR_LAMBDA = 1, Q_EVAL_CAR_PROJ = 2,
               Q_EVAL_CAR_DERIV = 3, Q_EVAL_CAR_COMP = 4, Q_EVAL_CAR_ITER = 5,
               Q_EVAL_CAR_VIEW = 6, Q_EVAL_CAR_KFN = 7,
               Q_EVAL_CAR_FOREIGN = 8 } q_car_kind_t;
/* `2:`-loaded C function (112h): [fn pointer boxed i64, rank i64, lib sym, symbol sym].  It is a
 * CARRIER and not a RAY_VARY builtin precisely so it has a DECLARED rank — a variadic would be
 * rankless, and `f[1;]` could not project nor `f each` iterate. */
ray_t* q_eval_apply_kfn_new(void* fn, int64_t rank, int64_t lib_sym, int64_t sym);
/* Read the four slots back (any out-param may be NULL); 0 unless v is a KFN carrier. */
int    q_eval_apply_kfn_parts(ray_t* v, void** fn, int64_t* rank, int64_t* lib_sym, int64_t* sym);
/* An extension's 112h FOREIGN object: [opaque pointer boxed i64].  It answers 112h to `type` like a
 * `2:`-loaded function — ONE type over two internal shapes — but is NOT applicable ('type), and the
 * pointer's own destructor runs on the last reference through the heap's RAY_QFN finalizer hook. */
ray_t* q_eval_apply_foreign_new(void* obj);
int    q_eval_apply_foreign_parts(ray_t* v, void** obj);
/* pats: general list parallel to params, the pattern tree (q_pattern.h) of a slot that is more than a name or the
 * generic null, NULL when every slot is a name, matched on entry; pos: the parser's caret table, i64 (node pointer;
 * head-token offset) pairs */
ray_t* q_eval_apply_lambda_new(ray_t* params, ray_t** body, int64_t nbody,
                               ray_t* src, ray_t* pats, ray_t* pos, ray_t* spans);
ray_t* q_eval_apply_deriv_new(int adv, ray_t* fv, const struct q_op* frow);
/* An iterator IS a value (103h, basics/datatypes.md); a derived function is
 * that value applied to its ONE operand.  `_iter_id` reads the adverb id
 * back out (-1 when v is not an iterator). */
ray_t* q_eval_apply_iter_new(int adv);
int    q_eval_apply_iter_id(ray_t* v);
q_car_kind_t q_eval_apply_carrier_kind(const ray_t* v);   /* Q_EVAL_CAR_NONE = not a carrier */
/* What a function value is, written when it is built: in a carrier's aux[8..15], in a builtin's RAY_FN_EXT_BYTES.
 * ktype is its kdb type (0: not a function); rank -1 is no fixed rank; per valence, op1 is the kdb code + 1 every
 * manifest row holding the value agrees on (0 none, -1 they disagree) and row the registry's verdict row index + 1
 * (0 none, Q_FACTS_ROW_SHARED undecidable). */
typedef struct { uint8_t ktype; int8_t rank; int8_t op1[2]; uint16_t row[2]; } q_fn_facts_t;
#define Q_FACTS_ROW_SHARED 0xFFFF
q_fn_facts_t  q_eval_apply_facts(const ray_t* v);
void          q_eval_apply_facts_set(ray_t* v, q_fn_facts_t f);   /* nothing when v carries no record */
void          q_eval_apply_facts_stamp(ray_t* v);    /* (re)derive ktype and rank once the registry or a bind is done */
/* the value's arity as dispatch sees it; -1 when it has no fixed rank */
int64_t q_eval_apply_rank(ray_t* v);
/* `.pq.valence`: every rank v accepts, a sorted owned i64 vector (empty when v is not applicable) */
ray_t*  q_eval_apply_ranks(ray_t* v);
int    q_eval_apply_frame_depth(void);              /* lambda frames live (above the floor) */
/* set the frame floor (< 0: floor at the current depth); returns the previous.
 * A script load suspends the caller's frames for WRITES — ctx_run_script */
int    q_eval_apply_frame_floor(int floor);
/* Fresh text runs at TOP LEVEL: the caller's frames suspended — the env read floor and the apply write floor together
 * — and resumed on every exit by the same C frame.  A load's lines, `value` of a string or of a name (ref/get.md:22:
 * a lambda's own `t` never shadows the global asked for) and a transcript's line all ride this pair. */
typedef struct { int floor; int32_t ffloor; } q_eval_frames_t;
q_eval_frames_t q_eval_frames_suspend(void);
void            q_eval_frames_resume(q_eval_frames_t f);
/* BORROWED params/body/ctx (ctx NULL = root); 0 unless v is a lambda carrier */
int    q_eval_apply_lambda_parts(ray_t* v, ray_t** params, ray_t** body,
                                 ray_t** ctx);
ray_t* q_eval_apply_lambda_src(ray_t* v);           /* BORROWED -RAY_STR source,
                                                     * NULL unless a lambda carrier
                                                     * (q_fmt display, q_wire 100h) */
/* ref/value.md `n`/`f`/`l`, each stamped ONCE: f/l where the lambda is PARSED
 * (the loading script's file + statement line; a console lambda has none), n
 * at its first global assignment (q_env_set -> q_comment_on_global_set), inner
 * lambdas in the body getting name+"@".  The read-out hands the name BORROWED
 * (charv or NULL), file 0 and line -1 when unset, 0 = not a lambda. */
void q_eval_apply_lambda_origin(ray_t* v, int64_t file_sym, int64_t line);
void q_eval_apply_lambda_name(ray_t* v, const char* name, int64_t nn);
int  q_eval_apply_lambda_prov(ray_t* v, ray_t** name, int64_t* file_sym,
                              int64_t* line);
ray_t* q_eval_apply_lambda_pos(ray_t* v);           /* BORROWED caret table, NULL when none */
/* The opening-brace column and the indexed statement's byte range within the lambda source.
 * If the statement has no span, the outputs stay as supplied. */
void q_eval_apply_lambda_span(ray_t* v, int64_t index, int64_t* col, int64_t* start, int64_t* end);
/* peachq's q.k: a lambda parsed by the always-on bootstrap (q_runtime_create's core list) */
void q_eval_apply_lambda_boot(ray_t* v);
int  q_eval_apply_lambda_is_boot(ray_t* v);
void q_eval_apply_registry_ready(void);   /* q_runtime_create, once the registry is built */

/* Carrier read-out for display (q_fmt renders; slot layout stays opaque):
 * BORROWED parts, NULL when v is not that carrier kind — deriv/proj head
 * value + manifest spelling (NULL spelling = value head), composition's
 * inner g, and a projection's slot count + bound arg (Q_HOLE_OBJ = a written hole, NULL = unwritten padding). */
int         q_eval_apply_deriv_adv(ray_t* v);       /* adv id, -1 not deriv */
const char* q_eval_apply_car_head_name(ray_t* v);
ray_t*      q_eval_apply_car_head(ray_t* v);
ray_t*      q_eval_apply_comp_inner(ray_t* v);
int64_t     q_eval_apply_proj_nslots(ray_t* v);
ray_t*      q_eval_apply_proj_arg(ray_t* v, int64_t i);

/* ref/value.md's carrier read-out, OWNED: a projection's (fn;arg…) with the
 * unwritten trailing slots dropped and every written hole as the hole value (Q_HOLE_OBJ), a composition's
 * (u;g), a derived function's bare operand.  NULL for another kind AND for
 * allocation failure, so decide the kind first if you must tell them apart. */
ray_t* q_eval_carrier_value(ray_t* v);

#endif /* Q_EVAL_H */
