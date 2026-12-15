// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* q_dbg — backtraces + the q)) debugger (basics/debug.md).  The walker keeps a
 * live stack of lambdas, evaluated text, views and native traps. The first
 * observer snapshots it for traces, .Q.trp and .z.ex/.z.ey. A suspendable
 * statement with a reader and no enclosing trap can stop at that point
 * on the C stack in a nested read-eval loop (`:r` resume / `\` abort). */
#ifndef QLANG_Q_DBG_H
#define QLANG_Q_DBG_H

#include <rayforce.h>
#include <stddef.h>
#include <stdio.h>

void q_dbg_frame_push(ray_t* lam);   /* borrowed; lambda application entry */
ray_t* q_dbg_frame_top(void);        /* borrowed: what the innermost live frame runs; NULL at top level or past the window */
void q_dbg_frame_pop(void);
void q_dbg_text_push(ray_t* text, ray_t* pos);   /* a `value`d text is its own frame (ref/dotq.md trp); both borrowed */
/* The live frames a statement REPORTS: an error's snapshot (the trace, .Q.sbt) starts at this base, 0 = every frame.
 * -1 sets it at the live depth now — a transcript's line reports its own frames, never its runner's — and returns
 * the previous, which the same C frame restores.  The suspend loop navigates the true stack regardless. */
int  q_dbg_frame_base(int base);

/* Statement seam: the ONE per-statement save/restore — frame-[0] text, console
 * flag, pending payload, snapshot.  A NESTED statement (`\l` inside one, a q))
 * line, a remote callback) hands the level beneath back at _end; a top-level
 * one saves nothing.  NULL src clears the text; the token is opaque.
 * A load inherits suspendability. The non-negative modes fit the token's two low bits. */
enum { Q_DBG_LOAD = -1, Q_DBG_PASSIVE, Q_DBG_CONSOLE, Q_DBG_INTERACTIVE_LOAD, Q_DBG_INPUT_HANDLER };
int  q_dbg_statement_begin(const char* src, size_t n, int console);
void q_dbg_statement_end(int tok);
/* the current statement's file + line while a loaded script's own text parses (the origin its lambdas and
 * its frame-[0] line report); 0 for console input or a text parsed after it (`value`), line untouched */
int64_t q_dbg_statement_origin(int64_t* line);
void    q_dbg_boot(int on);        /* q_runtime_create's core list is loading: its lambdas frame as (name) */
int     q_dbg_booting(void);
int  q_dbg_statement_pos(ray_t* pos);   /* the caret table (q_parse_at), consumed; 0 = a nested text's, kept */
typedef struct { const ray_t** slot; const ray_t* prev; } q_dbg_hold_t;
q_dbg_hold_t q_dbg_hold(void);          /* the running frame keeps its caret node while another text's trees walk */
void         q_dbg_release(q_dbg_hold_t h);

/* Inside @[;;]/.[;;]/.Q.trp protection: error-trap mode 0, never suspend.  enter hands back the session `\d`;
 * exit restores it when r is a caught error (a `:x` return is not one) — owner ruling 2026-09-17. */
int64_t q_dbg_trap_enter(void);
void    q_dbg_trap_exit(int64_t ctx, ray_t* r);
/* 1 when a trap encloses the running statement (a load line inherits its asker's): its error has a handler. */
int     q_dbg_trapped(void);

/* Error seams: filter an owned result; may snapshot, suspend, and return a
 * `:r` replacement.  lambda_filter runs at the body-statement boundary with
 * the frame still live (pre-pop). */
ray_t* q_dbg_filter(ray_t* r, ray_t* fv, ray_t** args, int64_t n);
ray_t* q_dbg_lambda_filter(ray_t* r);
ray_t* q_dbg_stop(void);   /* a check site took the interrupt: NULL continues it, else what the site returns */
/* Statement-boundary seam for a load line's error (no lambda frame observed
 * it): may suspend with frame [0] = the script statement.  NULL = abort the
 * load; a plain value = `:r`, discard and continue; an error = `'e` re-signal. */
ray_t* q_dbg_load_filter(ray_t* r);
/* An aborting load's re-signal was already displayed at the erroring line:
 * mark it (snapshot identity) so outer seams neither re-print nor re-suspend. */
void q_dbg_mark_reported(ray_t* e);

/* Seam display: 1 if the debugger already reported err (print nothing). */
int  q_dbg_reported(ray_t* err);
/* Apply-frame depth a `q))` statement runs at (0 = not suspended): those
 * frames are parked BENEATH the prompt, not evaluating it. */
int  q_dbg_prompt_frames(void);
/* the uncaught display: 'text + numbered frames with carets (frames = 0: the 'text only); _trace OWNS it (or NULL) */
void  q_dbg_print_trace(FILE* out, ray_t* err, int frames);
char* q_dbg_trace(ray_t* err, int frames, size_t* len);
void q_dbg_snapshot_clear(void);     /* a trap consumed the error */

/* .Q surface bodies (bound as .Q.c.* in q_builtins.c; aliased in dotq.q). */
ray_t* q_dbg_trp_fn(ray_t** args, int64_t n);   /* .Q.trp[f;x;g] */
ray_t* q_dbg_trpd_fn(ray_t** args, int64_t n);  /* .Q.trpd[f;x;g] */
ray_t* q_dbg_sbt_fn(ray_t* x);                  /* .Q.sbt bt-object -> string */
ray_t* q_dbg_bt_fn(ray_t** args, int64_t n);    /* .Q.bt[] -> console dump */
ray_t* q_dbg_ll_fn(ray_t* x);                   /* .Q.Ll x -> the live stack's frame records, innermost first */
ray_t* q_dbg_btx_fn(ray_t* x);                  /* .Q.btx frames -> the frame records */
ray_t* q_dbg_resignal(ray_t* msg, ray_t* bt);   /* `'(msg;bt)`: the error, carrying bt (borrowed); 'stype if not frames */
ray_t* q_dbg_view_frame(void);                 /* at `v::e`: OWNED, the frame its recalculations show (debug.md:233) */
void   q_dbg_view_push(ray_t* frame);            /* a recalculation's frame (borrowed; pop with q_dbg_frame_pop) */
void   q_dbg_statement_startup(void);            /* this statement runs a startup script: no frame of its own */
void   q_dbg_parse_fail(ray_t* err, const char* src, int64_t n, ray_t* pos);   /* a text failed to parse */

ray_t* q_dbg_trp_dot(ray_t* y);                 /* -105!(f;args;g): .Q.trpd on a 3-list, for q_bang */

ray_t* q_dbg_zex(void);              /* owned failed-primitive value or NULL */
ray_t* q_dbg_zey(void);              /* owned arg list or NULL */
/* `.z.s` (ref/dotz.md#zs-self) — the executing lambda, text frames skipped; at q)) the navigated frame's
 * (KDB-X "It follows you as you navigate").  NULL at top level. */
ray_t* q_dbg_self(void);

/* Console line reader for the suspend loop (front end installs; NULL = no suspension possible).  The reader owns
 * prompt display and echo.  Returns line length, or -1 on EOF.  A NULL prompt says the outermost suspension ended
 * (the console's prompt comes back).  set_reader hands back the previous reader. */
typedef int (*q_dbg_read_fn)(const char* prompt, char* buf, size_t cap);
q_dbg_read_fn q_dbg_set_reader(q_dbg_read_fn fn);

void q_dbg_reset(void);              /* runtime teardown, or a forked child starting at top level: drop retained refs */

#endif
