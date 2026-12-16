/* q_prim — the q VALUE primitives: single-home helpers whose bodies live in
 * ops/ (and io/) but whose callers are everywhere (eval, net, io, fmt, the tests).
 *
 * They were declared in q_registry.h, which made every caller of a pure value
 * helper look like a consumer of the registry contract; the real reason was
 * reach — ops/q_registry_internal.h is poisoned (string-C3: bare RAY_U8), so
 * non-ops callers cannot include it.  This header is that reach, named for what
 * it carries.  Declarations only: nothing here is defined outside ops/ and io/. */
#ifndef Q_PRIM_H
#define Q_PRIM_H

#include <rayforce.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Collapse a boxed RAY_LIST of homogeneous scalar atoms into the matching
 * typed vector (kdb semantics: map/each/scan results and paren-lists of atoms
 * are simple vectors, not general lists).  Mixed types, non-atom elements,
 * string atoms (a list of strings IS kdb 0h) and non-lists are returned
 * unchanged.  Borrows `l`; always returns an OWNED value (a fresh vector, or
 * `l` retained).  DEFINED in ops/q_list.c; declared here so env-using callers
 * (net/, apply) reach it without the poisoned q_registry_internal.h. */
ray_t* q_list_collapse(ray_t* l);
/* its two halves, same contract: an amend collapses atoms only (ref/assign.md:57); Join also makes like rows a table */
ray_t* q_list_collapse_atoms(ray_t* l);
ray_t* q_list_collapse_rows(ray_t* l);
/* would q_list_collapse retype l: a run of like atoms or of like rows (no list, an empty one and a mixed one: no) */
int q_list_collapses(ray_t* l);
/* A result list collapsing as it grows: q_list_collapse of the last run is q_list_collapse of the list of every item
 * pushed.  `run` is NULL at first, then the caller's ALONE (written in place) and consumed; `e` is borrowed; `cap` is
 * the most items it will be pushed.  OWNED run or owned error. */
ray_t* q_list_run_push(ray_t* run, ray_t* e, int64_t cap);

/* Its inverse: a typed vector re-shaped into a boxed RAY_LIST of its atoms (each read through the element-read
 * home), so a walker can dispatch on the items.  Borrows `v`; OWNED list, or an owned error.  DEFINED in ops/q_list.c. */
ray_t* q_list_uncollapse(ray_t* v);

/* What a table stores for a column value: a non-empty table is kept as the general list of its row dicts, so exec,
 * meta and the wire see the list, as kx does (user transcript, owner 2026-10-27); an empty one keeps its schema.
 * Borrows `col`; OWNED result.  DEFINED in ops/q_table.c. */
ray_t* q_table_col_rows(ray_t* col);

/* THE per-column table walk (colfn owns any lazy-materialize).  DEFINED in
 * ops/q_table.c; declared here (like q_list_collapse) so env-using callers
 * (apply, dollar) reach it without the poisoned q_registry_internal.h. */
ray_t* q_table_map_cols(ray_t* (*colfn)(void* ctx, ray_t* col), void* ctx, ray_t* t);

/* An EMPTY boxed result inherits `proto`'s element type, so a selection that
 * takes nothing keeps its domain.  DEFINED in ops/q_list.c; declared here (like
 * q_list_collapse) for the env-using apply module. */
ray_t* q_typed_empty_like(ray_t* collapsed, ray_t* proto);

/* `~` — THE match home (DEFINED in ops/q_match.c), as a C predicate and as the verb: the verb form is the LOUD
 * entry, answering 'stack where the predicate can only answer mismatch, so Converge's stop test rides it. */
int q_match_rec(ray_t* a, ray_t* b);
/* the same walk with no float tolerance: Find's sameness for a boxed cell (precision.md:217-219), so there `?` agrees
 * with `~` on all else; typed Find keeps its own lane rules (the int/long widening) */
int q_match_exact(ray_t* a, ray_t* b);
/* `~` with no float tolerance and an enum held to its type: distinct's and group's sameness of two list items
 * (distinct.md:32 "It does not use comparison tolerance") */
int q_match_item(ray_t* a, ray_t* b);
/* a C NULL item in list l, which the row kernel reads as an error (DEFINED in ops/q_list.c) */
int q_list_has_hole(ray_t* l);
/* `~`'s walk with an enum met by its value: the sameness of two table rows, which the meeting law decides */
int q_match_value(ray_t* a, ray_t* b);
ray_t* q_match_wrap(ray_t* a, ray_t* b);

/* `?` Find — x?y: the first index in x of y, or of each item of y; a miss is `count x`; a dict answers keys.
 * Borrows both; owned result or owned error.  q_search_find_item: the first index of x (a boxed list) whose
 * ITEM matches v whole under Find's sameness (q_match_exact), else cnt.  Both DEFINED in ops/q_search.c; declared here (like q_list_collapse) so the
 * eval family (funsql's domain Find) reaches them without the poisoned q_registry_internal.h. */
ray_t* q_search_find(ray_t* x, ray_t* y);
int64_t q_search_find_item(ray_t* x, ray_t* v, int64_t cnt);

/* ---- string-C3 boundary conversion (spec Design §3: physical RAY_STR never
 * appears in q-space; values in flight are charv; columns stay pooled).
 * DEFINED in ops/q_str.c; declared here (env-safe public reach). ---- */

/* THE single-home STR->charv constructor.  MATERIALIZES (one O(len) memcpy);
 * borrows s, returns an owned fresh charv vector (always a vector). */
ray_t* q_str_charv_of_str(ray_t* s);

/* charv vector or char atom -> owned -RAY_STR atom (for engine internals that
 * need pooled/NUL-terminated physical form).  Borrows x. */
ray_t* q_str_of_charv(ray_t* x);

/* A general list of char vectors -> owned physical RAY_STR column, the same strings in the same order (engine
 * kernels that key strings: the string sort).  Borrows x; NULL = an item is not a char vector, or no memory. */
ray_t* q_str_col_of_charvs(ray_t* x);

/* Text-bytes accessor over all q text forms: -RAY_STR atom, charv vector,
 * char atom.  Borrowed pointer valid while x lives; false = not text. */
bool q_str_text_bytes(ray_t* x, const char** p, int64_t* n);

/* The same, widened to the byte type: where bytes ARE the text (.j.k of read1, vs/sv, the codecs). */
bool q_str_text_or_bytes(ray_t* x, const char** p, int64_t* n);

/* The same minus the byte ATOM: text or a byte VECTOR, what the codecs and the hashes consume. */
bool q_str_text_or_bytevec(ray_t* x, const char** p, int64_t* n);

/* The same, widened to a SYM atom (which reads as its string, the null symbol
 * as "") — "a symbol or character data is one subject", the rule the matching
 * verbs share: like's glob, and rlike/.regex's patterns and subjects. */
bool q_str_subject_bytes(ray_t* x, const char** p, int64_t* n);

/* True iff x iterates as MANY subjects instead of being one piece of text: a
 * general list, a symbol vector, a physical STR column (ref/like.md "Implicit
 * iteration").  A charv vector is ONE subject, which is the whole subtlety. */
bool q_str_subject_many(ray_t* x);

/* THE implicit-iteration home for a per-subject function — `like`, `rlike` and
 * every `.regexp` verb share it, so distributing over a collection is ONE call
 * with the pattern compiled once rather than a q-level dispatch per element.
 * A DICT keeps its keys and maps its values; a collection maps elementwise and
 * collapses a homogeneous atom run; one piece of text goes straight to `one`.
 * Everything else — a table, a nested collection, a non-text element — reaches
 * `one`, whose 'type is the answer.  Which is why nesting is the CALLER's call:
 * pass a re-entrant `one` to recurse (like), a strict one to reject (regexp).
 * `empty_tag` types the answer for a collection of NONE, where collapse has
 * nothing to infer from; 0 means a general list. */
ray_t* q_str_subject_map(ray_t* x, ray_t* (*one)(ray_t* e, void* ctx), void* ctx,
                         int8_t empty_tag);

/* THE symbol-domain law: a function of a symbol is a function of its id, so `one` — which must answer for the item
 * alone and do NOTHING else — runs once per DISTINCT id of a symbol or enumeration vector x, and every item takes
 * its id's answer.  Owned: the distinct answers gathered by item, so a typed vector where they collapse to one and
 * otherwise a list whose items SHARE an answer per id, which the caller collapses as it does its own walk's list;
 * or the error of the first item to raise one.  NULL = not taken, the caller's walk stands and may ask `one`
 * again: any other x, a short one, `u#` or too few repeated ids met, an enumeration far smaller than its domain or
 * over no symbol list. */
ray_t* q_str_sym_domain_map(ray_t* x, ray_t* (*one)(ray_t* e, void* ctx), void* ctx);

/* read0's lines from bytes: split on '\n', a trailing '\r' stripped from each, a single trailing empty line
 * dropped; -RAY_STR atoms (q_str_charv_out gives the q form).  The spans form is the same lines in place, in a
 * malloc'd *out: their count, -1 out of memory. */
typedef struct { const char* p; size_t n; } q_str_span;
ray_t* q_str_split_lines(const char* y, size_t yl);
int64_t q_str_line_spans(const char* y, size_t yl, q_str_span** out);

/* Boundary-out walk: CONSUMES r, returns owned.  -RAY_STR atom -> charv;
 * RAY_STR vector -> 0h list of charv; LIST/DICT values converted (in place
 * only at rc==1); TABLE (incl. keyed-table value side) passes untouched. */
ray_t* q_str_charv_out(ray_t* r);

/* Inverse adapter for legacy string-verb bodies: BORROWS x, returns OWNED
 * legacy form (charv/char atom -> -RAY_STR atom, LIST recursed). */
ray_t* q_str_in(ray_t* x);

/* ---- enumerations (kdb 20h; ops/q_enum.c — THE enum home).  ONE reference
 * structure: a domain-name sym id (aux 8-15) paired with i64 positions —
 * symlist enums, FK columns and index-link columns alike (2026-08-23 rework).
 * Everything derives LAZILY from the domain's CURRENT shape via the one
 * classifier below.  Callers: the apply module's routing, q_fmt, the $/?/!
 * operator arms, amend coercion, wire + wirefile. */
typedef enum {
    Q_EDOM_UNBOUND,    /* name unbound */
    Q_EDOM_SYMLIST,    /* symlist global — the classic enum domain */
    Q_EDOM_KEYED1,     /* keyed table, one key column (FK; any key type) */
    Q_EDOM_KEYEDN,     /* keyed table, compound key (compound FK) */
    Q_EDOM_TABLE,      /* unkeyed table / mapped splay (link target) */
    Q_EDOM_OTHER       /* bound to anything else */
} q_edom_t;
q_edom_t q_enum_domain_kind(int64_t dom, ray_t** vals); /* *vals = borrowed VALUE LIST (SYMLIST/KEYED1) */
int     q_enum_is(ray_t* x);                       /* vec 20h / atom -20h */
int64_t q_enum_domain(ray_t* x);                   /* domain-name sym id (slice-aware, letter masked) */
char    q_enum_attr(ray_t* x);                     /* the domain slot's vouched `s`, 0 = none (u/g/p: q_attr_letter) */
int     q_enum_attr_set(ray_t* x, char letter);    /* EXCLUSIVE x: stamp/clear the letter */
ray_t*  q_enum_stamp(ray_t* v, int64_t dom);       /* consumes owned i64 value -> enum */
ray_t*  q_enum_positions(ray_t* e);                /* owned plain-i64 copy */
ray_t*  q_enum_positions_view(ray_t* e);           /* owned plain-i64 VIEW of a 20h vector's cells: for a gather */
ray_t*  q_enum_resolve(ray_t* e);                  /* owned TOTAL-resolved values; NULL = no value list */
ray_t*  q_enum_val_image(ray_t* e);                /* resolved values, else positions; owned */
ray_t*  q_enum_meet(ray_t* a, ray_t* b, int ordered, ray_t* out[2]); /* THE meeting law: one domain -> positions, else values; NULL or the owned error */
ray_t*  q_enum_decay(ray_t* e);                    /* val image; an UNBOUND domain signals its name */
ray_t*  q_enum_coerce(int64_t dom, ray_t* y);      /* values/enum/positions -> owned positions; 'cast/'type */
ray_t*  q_enum_dollar(ray_t* x, ray_t* y);         /* `d$y  Enumerate (the one validator) */
ray_t*  q_enum_extend_try(ray_t* x, ray_t* y);     /* `d?y  Enum Extend; NULL = not that shape */
ray_t*  q_enum_ref(int64_t dom, ray_t* y);         /* `d!ints — env-blind reference construction (R2) */
/* Consumes an exclusive i64 vector. Only i32 input may alias it, in the second half of its storage. */
ray_t*  q_enum_finish_indices(ray_t* out, int64_t dom, const uint8_t* p, int w);
ray_t*  q_enum_from_indices(int64_t dom, const uint8_t* p, int64_t n, int w);
ray_t*  q_enum_cmp(ray_t* e, ray_t* y, int op);    /* position-space =/<>/in scan; NULL = not that shape */
ray_t*  q_enum_keys(ray_t* e, ray_t* y);           /* sym/s -> owned positions, an index's keys; NULL = not that shape */
ray_t*  q_enum_find(ray_t* e, ray_t* y);           /* e?y off e's index; NULL = the decay law answers */
ray_t*  q_enum_col_concat(ray_t* oc, ray_t* pc);   /* insert law: positions ++ coerced payload (plain i64) */
ray_t*  q_enum_col_ingest(ray_t* oc, ray_t* pc);   /* a payload column coerced into oc's domain -> 20h */
ray_t*  q_enum_deref(ray_t* v, int64_t fld);       /* v.fld reference gather; NULL = not referential */
ray_t*  q_enum_take(ray_t* y, ray_t* n);           /* n#y for reference-carrying shapes; NULL = plain */
char    q_enum_meta_f(ray_t* col, int64_t* f_out); /* meta f target + FK t-char override (0 = keep) */
ray_t*  q_enum_null_atom(int64_t dom);             /* the ` null cell as -20h */
ray_t*  q_enum_null_col(int64_t dom, int64_t n);   /* n null positions as a 20h column */

/* The loader cell parser, DEFINED in io/q_csv.c: shape is per-format, what a cell
 * MEANS is not, so `.j.read` reads `"2011-01-01"` as `.csv.read` reads those bytes.
 * The bodies stay in q_csv.c because detect's claims and cell_atom's acceptances
 * must move together — split them across files and they drift. */

/* TWO ordered runs are load-bearing: BOOL < I64 < F64 (numeric promotion) and
 * MINUTE < SECOND < TIME < TIMESPAN (the widest WRITTEN form wins, never truncation).
 * GUID and BYTE join NEITHER run — they promote with nothing but themselves — and sit
 * after TIMESPAN so both runs and CT_STR's dominance are untouched.  INF (0W) joins DATE..TIMESPAN, else text. */
typedef enum { CT_UNKNOWN = 0, CT_BOOL, CT_I64, CT_F64, CT_DATE, CT_MONTH, CT_TS,
               CT_MINUTE, CT_SECOND, CT_TIME, CT_TIMESPAN, CT_GUID, CT_BYTE, CT_INF, CT_STR } ct_t;

#define Q_CSV_FMT_MAX 64

/* the caller's dateformat / timestampformat overrides; pass a ZEROED value when
 * neither is active — one representation of absence, never NULL */
typedef struct { char datefmt[Q_CSV_FMT_MAX]; char tsfmt[Q_CSV_FMT_MAX]; } q_csv_fmt_t;

int  q_csv_fmt_valid(const char* s, size_t n, int want_time);        /* the dateformat/timestampformat subset */
ct_t q_csv_detect(const q_csv_fmt_t* fmt, const char* f, size_t n);  /* CT_UNKNOWN = a null token */
ct_t q_csv_promote(ct_t cur, ct_t obs);      /* STR dominates: a mixed column is text */
char q_csv_resolve(ct_t t);                  /* the frozen type char; the .csv.info 's' advice stays private */

/* one cell -> an OWNED atom under the FROZEN type char, or 'csv.  Whatever
 * q_csv_detect types this must accept: a second caller must not break that pairing. */
ray_t* q_csv_cell_atom(const q_csv_fmt_t* fmt, char c, const char* f, size_t n);

/* Column attribute as kdb's single letter: 's'/'u'/'g'/'p', or 0 for none.
 * Reads the block markers/kind DIRECTLY (the kdb u#/p# policy is composed in the
 * q layer, not the rayfall-native engine `.attr.get`, so a hash-backed u#/p#
 * must be labelled by its marker, not the RAY_IDX_HASH kind — see q_registry.c).
 * Shared by the `attr` verb wrapper AND q_fmt's `` `s#``/`u#``/`g#``/`p# ``
 * display prefix so both agree on one mapping.  Borrows v. */
char q_attr_letter(ray_t* v);
ray_t* q_attr_stamp_trusted(ray_t* v, char letter);   /* OWNED v: the caller's word for `s`; any other letter dropped */
ray_t* q_attr_rebuild(ray_t* v, char letter);         /* OWNED v: verify + hash u/g/p, drop what cannot build (decode door) */

/* kdb's attribute BYTE (0 none, 1 `s, 2 `u, 3 `p, 4 `g) — one spelling shared by the IPC wire
 * (kb/serialization.md:39) and the kx on-disk header.  It COLLIDES with rayforce's attrs bits, so both
 * directions go through the letter above and never copy the bitfield.  q_attr_byte borrows v;
 * q_attr_stamp_byte is the WIRE decoder's door onto q_attr_rebuild; q_attr_stamp_disk is the file readers', which
 * trusts the byte as kdb does (no verifying scan).  Both consume an owned v. */
uint8_t q_attr_byte(ray_t* v);
ray_t* q_attr_stamp_byte(ray_t* v, uint8_t byte);
ray_t* q_attr_stamp_disk(ray_t* v, uint8_t byte);
/* A kx `p#` column file: the letter first (a marker, nothing read), then its index adopted from the file's own
 * trailer on first use — contracts at the definitions (ops/q_attr.c). */
ray_t* q_attr_parted_pending(ray_t* v);
void   q_attr_parted_adopt(ray_t* v, const uint8_t* vals, int w, int64_t n, const uint8_t* starts);

/* Set a column attribute via the q `#` surface (`s`/`u`/`g`/`p`, or 0 to clear).
 * The kdb u#/p# accelerator (find-hash + marker) is COMPOSED in the q layer here,
 * not baked into the frozen engine.  Borrows vec; returns an owned attributed
 * column (or a remapped q error).  Exposed for the attribute-acceleration
 * C-unit (test/q_attr_accel.c) to exercise the real q set-attribute path. */
ray_t* q_attr_set_letter(char letter, ray_t* vec);
ray_t* q_attr_sort_key(ray_t* y);   /* the in-place half of `s#` on a dict or keyed table: borrows y; NULL or the owned error */

/* q `ssr[s;p;r]` — string search-and-replace (feat/q-string-fns).  Exposed so
 * q_builtins_register can env-bind it (a triadic prefix keyword: the parser
 * name-refs `ssr[a;b;c]`, so it resolves through the env, not the registry). */
ray_t* q_ssr_wrap(ray_t** args, int64_t n);

/* `x,:y` on a name — THE Append home, type law included (ref/join.md: a simple
 * list takes only its own type, where `,` boxes).  exclusive = the caller PARKED
 * the name and holds *px's only ref: *px is then CONSUMED on success, the
 * caller's on error, and may have MOVED either way (re-read it).  Result owned. */
ray_t* q_join_amend(ray_t** px, ray_t* y, int exclusive);

/* Plain `,` (the `x[i],:y` leaf, no Append law) on a value the caller owns outright: same contract, grows in place. */
ray_t* q_join_grow(ray_t** px, ray_t* y);
/* Its in-place half alone: NULL when x cannot grow where it stands (the caller's fallback decides). */
ray_t* q_join_grow_inplace(ray_t** px, ray_t* y);

/* q join family bracket forms (feat/q-joins-rebuild) — triadic/quaternary
 * prefix keywords env-bound by q_builtins_register (the ssr precedent):
 * ej[c;t1;t2], aj[c;t1;t2] + variants, wj/wj1[w;f;t;(q;aggs..)]. */
ray_t* q_ej_wrap(ray_t** args, int64_t n);
ray_t* q_aj_wrap(ray_t** args, int64_t n);
ray_t* q_aj0_wrap(ray_t** args, int64_t n);
ray_t* q_ajf_wrap(ray_t** args, int64_t n);
ray_t* q_ajf0_wrap(ray_t** args, int64_t n);
ray_t* q_wj_wrap(ray_t** args, int64_t n);
ray_t* q_wj1_wrap(ray_t** args, int64_t n);

/* Universal table row indexing (uniform-structure-dispatch stage 0; defined
 * in ops/q_table.c).  q_table_at: t[idx] for an integer atom (-> the row
 * dict) or an integer vector (-> row gather, misses null-filled per the
 * basics/application.md out-of-bounds law); returns NULL to DECLINE any
 * other index shape.  q_table_row_at: the row-dict arm — row < 0 (incl.
 * int nulls) or >= count t yields the typed all-null row. */
ray_t* q_table_at(ray_t* t, ray_t* idx);
ray_t* q_table_row_at(ray_t* t, int64_t row);

/* THE boxed item of any sequence (ops/q_join.c) — an owned atom off a typed vector, an enum item still
 * stamped with its domain.  Homed here because the DuckDB record codec builds its dict cells from it. */
ray_t* q_join_item(ray_t* x, int64_t i);

/* `cols x` / `meta x` (ops/q_table.c) — env-bound by q_builtins_register, and
 * q_cols_fn is qSQL's column-name home too.  A dict answers with its keys; a
 * keyed table answers with EVERY column, key ++ value. */
ray_t* q_cols_fn(ray_t* x);
ray_t* q_meta_fn(ray_t* x);
/* THE ([c] t;f;a) meta-result assembler (consumes all four columns) — every
 * meta producer rides it so the shape can never fork. */
ray_t* q_table_meta_assemble(ray_t* cvec, ray_t* tvec, ray_t* fvec, ray_t* avec);

/* q `read0 x` (feat/q-file-text) — exposed so q_builtins can ALSO env-bind it
 * for the bracket-call form `read0[(f;o)]` (the ssr/value precedent: two fn
 * objects, one implementation). */
ray_t* q_read0_wrap(ray_t* x);

/* q `hopen`/`hclose` wrappers (q_handles.c): IPC sockets plus the `:path` /
 * `:fifo://path` filesystem transports (feat/q-ipc-client; hsym Bundle 2b).
 * Exposed so the apply module's one-shot sync request (`` `:host:port "query" ``) can
 * REUSE the exact hopen normalization + restricted gate + fd/selector handle
 * translation rather than duplicating them.  q_hopen_wrap: descriptor/port ->
 * owned int fd handle (or error, incl. clean 'nyi for deferred transports).
 * q_hclose_wrap: fd handle -> closed (no-op on a dead/console handle). */
ray_t* q_hopen_wrap(ray_t* x);
ray_t* q_hclose_wrap(ray_t* x);

/* q `hsym x` / `attr x` verb implementations — exported so the q_bang.c
 * internal-fn aliases (`-1!` -> hsym, `-2!` -> attr) route to the SAME single
 * home the registry verb uses (Direction B). */
ray_t* q_hsym_wrap(ray_t* x);
ray_t* q_attr_wrap(ray_t* x);

/* q `enlist` vary wrapper (base ray_enlist_fn + dict -> 1-row table arm) —
 * env-bound by q_builtins_register before registry init so both `enlist`
 * and monadic `,` share it. */
ray_t* q_enlist_wrap(ray_t** args, int64_t n);

#endif /* Q_PRIM_H */
