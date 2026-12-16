/* q_comment — WHICH comment run documents WHICH definition, handed to q as
 * NAMED positional arguments through two hooks: `.help.register_file[file;ns;
 * header]` and `.help.register_definition[fullname;ns;file;line;header]`.
 * peachq owns no doc store in C (owner ruling): `.help` is pure q in
 * `.help` and this file only feeds it.
 *
 * The CONTRACT a driver owes: bracket each script, classify every physical
 * line, and end each statement — one comment run documents at most one name.
 *
 * register_file is UPSERT-ONLY on the q side (the store mirrors the session —
 * `\l` never removes): called once a file's leading run resolves to a header,
 * never for a script without one (unread records cost memory until the first
 * help read, so a no-op record is never queued).  INVARIANT: the leading comment
 * run always resolves BEFORE the first definition registers — on a break
 * (blank line -> file header) or on code (-> it documents that definition,
 * and no register_file call happens). */
#ifndef PEACHQ_Q_COMMENT_H
#define PEACHQ_Q_COMMENT_H

#include <rayforce.h>
#include <stddef.h>
#include "qlang/q_ctx.h"   /* q_ctx_stmt_fn — q_comment_dry's statement callback */

/* On over q_runtime_create's core list: nothing is armed or queued. */
void q_comment_boot(int on);

/* One script's capture state; a nested load saves and restores it, the run
 * being read and the armed header included. */
typedef struct {
    int64_t file, stmt_line;
    int seen_code, file_run_done, pending_depth;
    ray_t* run;         /* owned: the outer run, or NULL */
    ray_t* pending;     /* owned: the outer armed header, or NULL */
} q_comment_script_t;
q_comment_script_t q_comment_script_begin(int64_t file_sym);
void           q_comment_script_end(q_comment_script_t saved);

/* The line classification, one call per physical line: extend the run, END it
 * (blank line, block comment, continuation — which records the file's LEADING
 * run and drops any other), or arm it for the fresh logical line at `line` —
 * a leading run ending on CODE arms for that definition, never the file. */
void q_comment_line(const char* p, size_t n);
void q_comment_break(void);
void q_comment_fresh_line(int64_t line);

/* The statement's own binding claims the armed header (the global-set home
 * calls this) — which is how a NON-lambda, a `\d`-qualified name and a stale
 * rebind are all one case.  The SAME seam is kdb's "first global assignment"
 * (ref/value.md `n`), so a lambda val is named here. */
void q_comment_on_global_set(int64_t sym, ray_t* val);

/* The script being loaded and the line its current statement starts on — the
 * origin ref/value.md's `f`/`l` and debug.md's `file:line:` frames report.
 * 0 (line untouched) when no script is loading. */
int64_t q_comment_origin(int64_t* line);

/* End of statement: an armed header no binding claimed is dropped.  Claimed
 * records wait, in load order, for the first help read. */
void q_comment_stmt_end(void);

/* `.help.c.loaddb`'s first act: hand every waiting record to its hook (unbound =
 * dropped) and release it.  A no-op while one drain is firing, and wherever a
 * global write is refused (blocked mode, a secondary thread): those records wait. */
void q_comment_drain(void);
void q_comment_reset(void);

/* The law without the load, for `.pq.outline`: src is walked as `\l` walks it and each statement reaches fn, never run;
 * no hook fires and the store is untouched.  Inside fn, q_comment_dry_claim stands for a global write: the first call
 * takes the header a load would arm for the statement (owned, NULL for none), as its first write would.  *header: the
 * file's own (owned), NULL when it has none.  Answers the walk's code; the load never calls either. */
int    q_comment_dry(const char* src, size_t n, q_ctx_stmt_fn fn, void* u, ray_t** header);
ray_t* q_comment_dry_claim(void);

#endif /* PEACHQ_Q_COMMENT_H */
