/* q_env — q's OWN name surface: the K-tree as NESTED DICTS
 * (basics/namespaces.md: "Namespaces are implemented as dictionaries").
 * Three directory dicts — root variables (`.`), top-level namespaces (``),
 * and a hidden bootstrap-builtin shed.  Every namespace below the root carries
 * the ` -> :: marker (its back-reference, basics/namespaces.md:76-79); the root
 * carries none and is a namespace by identity.  A general RAY_LIST value slot
 * is what keeps a dict traversable: a collapsed
 * (typed-value) dict is NOT traversable, so `.foo:`p`q!7 8` makes `.foo.q`
 * a 'name — dotted access is value traversal, never name splitting.
 * Rayfall's env (src/lang/env.c) is a bootstrap-only kernel catalogue; q's
 * name surface never writes to it. */
#ifndef PEACHQ_Q_ENV_H
#define PEACHQ_Q_ENV_H

#include <rayforce.h>

ray_err_t q_env_init(void);
void      q_env_destroy(void);

/* Borrowed ref or NULL: the pure dict chain (`.a.b.c` = successive general-
 * dict probes; a namespace name yields its stored dict; `.` the root). */
ray_t* q_env_get(int64_t sym);
/* q_env_get without the `.pq` autoload, for probing optional configuration (`.pq.hl`); NULL before q_env_init. */
ray_t* q_env_peek(int64_t sym);

/* Full resolution — locals (frame stack, barrier-aware), then the dict walk
 * plus the non-dict segment steps: table/link deref and the temporal
 * accessor roster.  OWNED result (or an owned error), NULL when undefined. */
ray_t* q_env_resolve(int64_t sym);

/* THE write home every q assignment form reaches — `:`/`::`, indexed and
 * modified assign, `@`/`.` name-amend, `set` — so the name policy is stated
 * once: `` `. `` restores root variables from a dict, and every other name
 * (the `.z.*` handlers included) is a path-copy amend of the nested dicts.  Missing ancestors conjure marked dicts
 * (`.fee.fi.fo:42` creates `.fee`, `.fee.fi`); `.ns:d` is an ordinary rebind of
 * the one name — no subtree side effects. */
ray_err_t q_env_set(int64_t sym, ray_t* val);

/* The q error class a failed q_env_set means: 'nyi and 'type where the env
 * raised them deliberately, 'noupdate naming the global blocked mode refused (bare under the secondary mark), else the
 * assignment itself failed ('assign). */
ray_t* q_env_err(ray_err_t e);

/* THE mutation refusal a by-name write asks before it computes anything (an amend's function included):
 * RAY_ERR_NOUPDATE under blocked mode (-b on a remote handle, reval), naming sym for q_env_err, or under the secondary
 * mark, naming nothing; set, unbind and the park refuse the same way behind it. */
ray_err_t q_env_writable(int64_t sym);

/* Whether this thread evaluates a secondary task's item; q_env_secondary_set marks it (on 1) or clears it (0) and
 * returns the previous mark.  Under the mark every global write gate refuses with a bare 'noupdate, the engine's own
 * writes aside. */
int q_env_secondary(void);
int q_env_secondary_set(int on);

/* Each Parallel over x: with secondary threads admitted and more than one item, kdb runs the items on secondary threads
 * (basics/peach.md#globals; IsItQ test_parallel.q:6-7: one item runs on the main thread).  peachq evaluates them here,
 * under the secondary mark: sets it and returns the previous mark to restore, or -1 when the items are main-thread work. */
int q_env_secondary_enter(ray_t* x);

/* q_env_set for the engine's own cache write (a splay's enum domain), which blocked mode admits: that one write,
 * nothing it causes, a `.z.vs` hook's writes included. */
ray_err_t q_env_set_internal(int64_t sym, ray_t* val);

/* Same amend, but a NEW plain name binds into the hidden builtin shed
 * (bootstrap writers stay out of the `key `.` roster). */
ray_err_t q_env_bind(int64_t sym, ray_t* val);

/* q_env_bind a C native (fn borrowed) under its full q name, and record it as one of this process's OWN natives at
 * the q rank it is called with (0: none fixed, so it never crosses the wire).  The record holds the value itself, so
 * rebinding the global never moves it; binding the same C function under the same name again binds the value
 * recorded first, so a reload keeps identity. */
ray_err_t q_env_bind_native(const char* name, ray_t* fn, int rank);
/* The full name (sym) and rank a native was recorded under, or 0 for any value that is not one. */
int64_t   q_env_native_name(ray_t* fn, int* rank);
/* The native recorded under name[0..n) at rank (any rank when negative), borrowed, or NULL. */
ray_t*    q_env_native_get(const char* name, size_t n, int rank);

/* Remove a binding (dict minus one key); no-op when absent.  An emptied
 * namespace survives as its marker dict (kdb keeps it in `key `). */
ray_err_t q_env_unbind(int64_t sym);

/* Drop the binding's OWN ref to `cur` — the slot parks at `::` — so a writer
 * already holding `cur` becomes its sole owner and its amend mutates in place
 * (ref/amend.md handle d).  Correctness never depends on it: rc decides at
 * store time, so an alias still forces the copy.  Refuses unless the name is
 * bound to exactly `cur` — a shadowed or walked read is not the slot the
 * write rebinds.  1 = parked, and the caller MUST put a value back:
 * q_env_settle on success, q_env_bind to restore on error. */
int q_env_take(int64_t sym, ray_t* cur);

/* Complete a take: q_env_set through the one global-set home, and if THAT
 * fails on a parked slot, q_env_bind the value so `::` never stays visible.
 * `stole` is what q_env_take answered; the set's error is returned. */
ray_err_t q_env_settle(int64_t sym, int stole, ray_t* val);

/* THE HANDLE LANE.  A handle (`` `t ``, `` `.ns.t ``) is a K-tree ADDRESS (glossary.md §Handle; ref/insert.md:78
 * "global variables only"): a relative name is the SESSION `\d` context's member — the directory `system "d"`
 * shows when the verb RUNS, never the running lambda's scope (owner ruling 2026-09-18) — and a dotted name is
 * absolute, `` `. `` the root.  The root is never a fallback for a handle (ref/key.md:119), so the node a handle
 * reads is the node a write through it lands on.  Every handle-taking verb rides these: the lambda scope is
 * suspended for the call (the suspension fresh text already gets) and restored on every exit.  Contracts as their
 * bare-name twins: _get borrowed or NULL, _resolve owned (the full walk), _take/_settle/_bind the park protocol. */
ray_t*    q_env_handle_get(int64_t sym);
/* _get without the library autoload: the probe a by-name WRITE (amend, insert, upsert) makes, since a write never
 * loads a library (platform-architecture.md). */
ray_t*    q_env_handle_peek(int64_t sym);
ray_t*    q_env_handle_resolve(int64_t sym);
ray_err_t q_env_handle_set(int64_t sym, ray_t* val);
int       q_env_handle_take(int64_t sym, ray_t* cur);
ray_err_t q_env_handle_settle(int64_t sym, int stole, ray_t* val);
ray_err_t q_env_handle_bind(int64_t sym, ray_t* val);

int    q_env_ns_exists(int64_t path_sym);
/* The member of namespace ns_sym spelled member[0..n), borrowed, or NULL — a pure probe that interns nothing. */
ray_t* q_env_ns_probe(int64_t ns_sym, const char* member, size_t n);
/* The same probe by an already-interned member id. */
ray_t* q_env_ns_member(int64_t ns_sym, int64_t member);
/* The stored namespace dict itself (a child's marker included), retained for the
 * caller.  OWNED; NULL if the name is not bound to a dict. */
ray_t* q_env_ns_view(int64_t path_sym);
/* Drops the namespace's marker, whatever else it holds (`delete from `.ns`: key is `symbol$()`).  A top-level one stays
 * a namespace by position, re-marked only by a write to it once empty; a nested one becomes a plain dict. */
ray_err_t q_env_ns_unmark(int64_t path_sym);

/* `<ns>.<member>` as one sym; ns 0 or `` `. `` leaves the member bare.  The
 * K-tree's name-composition rule, for callers holding a namespace by name. */
int64_t q_env_qualify(int64_t ns_sym, int64_t member_sym);

/* The name a write to `sym` LANDS under: q_env_set is handed the name as
 * WRITTEN and re-roots a RELATIVE one through the `\d` context, so only the
 * tree can say which name was bound.  *ns (optional) is the namespace that
 * name sits in — `` `. `` at the root. */
int64_t q_env_fullname(int64_t sym, int64_t* ns);
int64_t q_env_fullname_in(int64_t ctx, int64_t sym, int64_t* ns);   /* the same under a `\d` the caller names */

/* A namespace's own members by value KIND (`\v` `\f` `\a`, `tables`) — sorted,
 * never recursive; ns_sym 0 or `` `. `` is the root.  OWNED sym vector, or NULL
 * when ns_sym names no namespace. */
typedef enum { Q_ENV_NS_VARS, Q_ENV_NS_FNS, Q_ENV_NS_TABLES } q_env_ns_kind_t;
ray_t* q_env_ns_names(int64_t ns_sym, q_env_ns_kind_t kind);

/* qsort comparator over int64 sym ids by NAME bytes (the `\v`/`\f`/`\a`
 * ordering) — name ordering is env knowledge, shared with `\b`. */
int q_env_name_cmp(const void* a, const void* b);

/* A plain q identifier — ASCII letter, then letters/digits/underscore.  Name
 * SPELLING is env knowledge: `\d` context switching and directory mounts share it. */
int q_env_ident_ok(const char* p, size_t len);
/* A `\d` context path without its leading dot: `a` or `a.b.c`, each segment an identifier. */
int q_env_ctx_ok(const char* p, size_t len);

/* The symbol that marks a child dictionary as a NAMESPACE (the root has none:
 * ref/key.md `key `.` beside `key `.q`).  env's representation, so env owns it. */
int64_t q_env_marker_sym(void);

/* `key ``: the root's namespaces in creation order, then `z` once `.z` holds an entry the user set
 * (basics/namespaces.md:71-75 for the fresh session).  OWNED sym vector. */
ray_t* q_env_ns_roster(void);

/* The SESSION context is what `\d` shows and sets (0 = root): a RELATIVE name IS the context's member — under
 * `\d .foo`, `a` is `.foo.a`, and if that is unbound the reference fails; it never searches the root (q4m3 §12.7,
 * owner 2026-09-18).  Only the `.q` keywords (the registry) and the bound builtins (the boot shed) are visible from
 * every context.  An assignment lands IN the context, which is what CREATES it (syscmds.md §`\d`).  A running
 * lambda resolves in the context it was DEFINED in — its SCOPE (owner 2026-09-17) — so a `\d` it or its caller
 * executes never moves its own globals; fresh text (a load's lines, `value` of a string) follows the session.
 * q_env_scope sets the scope (a ns sym, 0 = root, _SESSION = follow the session) and returns the previous, which
 * the same C frame restores on every exit, aborts included (the frame-floor idiom). */
void    q_env_ctx_set(int64_t ns_sym);
int64_t q_env_ctx(void);
#define Q_ENV_SCOPE_SESSION (-1)
int64_t q_env_scope(int64_t scope);
int64_t q_env_scope_ctx(void);   /* the context a relative name resolves against now (0 = root) */
/* The module namespace (ref/dotz.md#zm-module-namespace; 0 = root): the module the running lambda was written in
 * (`.m.a` and its `0`-led segments, a `\d .z.m.x` below it included), whatever scope a query in its body evaluates
 * under; fresh text has the session's.  _name: the name `.z.m`/`.z.M` stand for
 * (`` `. `` at the root) or, suffixed `.x`, its member x; any other name is itself.  q_env_set writes through it. */
int64_t q_env_module_ctx(void);
int64_t q_env_module_name(int64_t sym);

/* Local frames: one flat frame per call, no parent chain (q has no closures —
 * function-notation.md).  A BARRIER frame hides everything below it; frames
 * pushed above a barrier (query column scopes) still see it. */
ray_err_t q_env_frame_push(int barrier);
void      q_env_frame_pop(void);
/* Names the top frame stands for but does not bind (borrowed sym vector, the frame's life): a lookup that passes
 * the frame for one of them is counted, so whoever pushed it learns the name was wanted. */
void      q_env_frame_watch(ray_t* names);
int64_t   q_env_frame_watch_hits(void);
ray_err_t q_env_local_set(int64_t sym, ray_t* val);
ray_t*    q_env_local_get(int64_t sym);   /* the top frame, or the frame view's; borrowed */
int       q_env_local_take(int64_t sym, ray_t* cur);  /* q_env_take on that frame;
                                                       * q_env_local_set puts back */
/* A LAMBDA ACTIVATION's frame (a barrier), one slot per name of q_env_frame_slots_new(params, locals): the first
 * nargs params are bound to args, the rest unbound, every local to the env's one shared (); a repeated name holds
 * what binding the names in that order leaves.  q_env_local_set/_get/_take reach a slot by name and keep any other
 * name too.  The table must outlive the frame.  RAY_ERR_LIMIT: the frame stack is full. */
ray_t*    q_env_frame_slots_new(ray_t* params, ray_t* locals);   /* owned, opaque; NULL or an error on OOM */
ray_err_t q_env_frame_push_slots(ray_t* tab, ray_t** args, int64_t nargs);
int32_t   q_env_frame_depth(void);
/* Read floor (< 0: floor at the current depth); returns the previous.  A
 * script load suspends the caller this way (ctx_run_script) — the per-push
 * cleared view below cannot: column scopes pushed during the load are
 * barrier-free, and lookups must not walk past them into the caller. */
int32_t   q_env_frame_floor(int32_t floor);

/* Debugger frame cursor (basics/debug.md navigation): ROOT the resolving walk at
 * frame `depth`; _OFF = the top frame, _NONE = no frame at all (console [0]).  A
 * frame push saves and clears it, so a call made from the debug prompt resolves
 * in its own scope.  Local writes follow it too: `y:3` at q)) after `` ` `` sets that frame's y (Q4M §10.2.2). */
#define Q_ENV_FRAME_VIEW_OFF  (-1)
#define Q_ENV_FRAME_VIEW_NONE (-2)
int32_t   q_env_frame_view(int32_t depth);

#endif /* PEACHQ_Q_ENV_H */
