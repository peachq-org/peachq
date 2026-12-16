/* q op registry — parse-time (q-name, valence) -> ray_t function value.
 *
 * A separate q-owned table layered over rayfall; it does NOT mutate rayfall's
 * global env (see ADR 0001, ADR 0002).  Each entry reuses a rayfall builtin
 * (identity- or rename-reuse) or is a thin q-semantics wrapper.  Verb values
 * are snapshotted immutably at init: a later user `set +` on g_env does NOT
 * change what the registry returns — the registry is the authoritative,
 * immutable verb source.
 *
 * Valence-split: lookup is keyed by (name, valence) because the parser emits
 * bare glyphs with no monad/dyad tag and most q glyphs mean different things
 * monadically vs dyadically.
 *
 * Ownership / lifetime:
 *   ray_lang_init -> q_registry_init -> (lookup/use) -> q_registry_destroy -> ray_env_destroy
 * The registry RETAINS one ref per stored value (both env snapshots and
 * wrappers).  q_registry_lookup* returns a BORROWED ref; a consumer that
 * embeds a value into an AST must retain it.  q_registry_destroy releases
 * every retained entry and MUST run before ray_env_destroy (the q runtime
 * factory pair q_runtime_create / q_runtime_destroy enforces this ordering). */
#ifndef Q_REGISTRY_H
#define Q_REGISTRY_H

#include <rayforce.h>
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "qlang/q_ops.h"   /* q_family_t */

typedef enum { Q_MONADIC = 1, Q_DYADIC = 2 } q_valence_t;

/* First-class q-surface provenance carried alongside each registry value.
 * The value's rayfall aux-name is its LOWERING name (canonical rayfall verb,
 * e.g. q `=` lowers as "=="); provenance records the ORIGINAL q spelling and
 * valence so the 2b formatter can render the q glyph without depending on the
 * (routing-purposed) aux-name.  `is_wrapper` distinguishes a bespoke
 * q-semantics op from a pass-through/rename. */
typedef struct {
    const char* spelling;    /* q surface name, e.g. "=", "#", "%"        */
    q_valence_t valence;     /* the valence this value serves             */
    const char* lower_name;  /* canonical rayfall routing name, e.g. "==" */
    int         is_wrapper;  /* 1 = bespoke q wrapper; 0 = pass-through    */
} q_provenance_t;

/* Build the table once, AFTER ray_lang_init has populated g_env.  Idempotent:
 * a second call while already initialised is a no-op returning RAY_OK.  Fails
 * fast (RAY_ERR_DOMAIN) if an audited builtin source is absent or a wrapper
 * allocation fails — the roster is bound against verified registrations, so a
 * miss is a bug, not a soft skip. */
ray_err_t q_registry_init(void);

/* Install the QK_QSRC manifest cells: for every row whose recipe is marked
 * value-from-q.q, snapshot the (now-loaded) `.q.<target>` binding as the
 * cell's immutable value.  Called once by q_runtime_create AFTER the q.q
 * bootstrap load (the definitions cannot exist at q_registry_init time).
 * Fails fast (RAY_ERR_DOMAIN) on a missing `.q` binding — a q.q/manifest
 * drift bug, mirroring q_registry_init's missing-builtin policy. */
ray_err_t q_registry_bind_qsrc(void);

/* True once q_registry_init has completed.  The PARSER embeds registry values
 * at verb heads, so q_parse fails fast when this is false (codex #1: value
 * embedding must never run against a cold registry). */
bool q_registry_ready(void);

/* Borrowed ref, or NULL on miss.  A miss is NOT an error — it means "not a
 * registry verb at this valence," and the caller keeps the token a
 * name-reference (ADR 0002's unknown->name-ref rule). */
ray_t* q_registry_lookup(int64_t sym_id, q_valence_t valence);

/* Convenience over q_registry_lookup: interns s[0..n) to a sym-id first.
 * Interning the probed name is the canonical key derivation — the parser
 * interns every verb via ray_sym_intern_runtime, and interning is idempotent
 * for any real verb.  A genuinely novel miss adds one sym-table entry, which
 * matches parser behaviour and is intentional. */
ray_t* q_registry_lookup_name(const char* s, size_t n, q_valence_t valence);

/* (value, manifest-row) pair lookup for the fresh evaluator (eval-rebuild
 * finding 2: family/mono attach at registration, keyed per entry — never
 * recovered post-hoc through q_registry_provenance's first-spelling rule).
 * Same borrowed-value contract as q_registry_lookup; *row_out gets the
 * entry's Q_OPS[] row (NULL only for values with no manifest row). */
struct q_op;
ray_t* q_registry_lookup_row(int64_t sym_id, q_valence_t valence,
                             const struct q_op** row_out);

/* Manifest row for a PARSER-EMBEDDED head value at the given valence.
 * Exact for wrapper/QSRC cells unique to one row; a primitive several rows
 * share answers the row registry.c's row_prefer picks.  A pass-through env value
 * aliased by several rows at that valence returns NULL — ambiguous by
 * construction (the `#`-monadic vs `count` class); the fresh apply module
 * then dispatches on the value's own attrs (RAY_FN_ATOMIC) alone. */
const struct q_op* q_registry_row_of(const ray_t* value, q_valence_t valence);

/* Manifest row for an ADVERB OPERAND.  `+/` derives from the dyad, so the
 * dyadic reading wins — but a monad-only verb (`sum`, `avg`, `first`) has no
 * dyadic entry, and answering NULL there drops the row's `family` and with it
 * the container lift the per-item apply needs (`sum each t`). */
const struct q_op* q_registry_operand_row(const ray_t* value);

/* A Q_OPS[] row's family, derived once at q_registry_init; Q_FAM_UNSET for NULL, any other row, or a cold registry. */
q_family_t q_registry_family(const struct q_op* row);

/* True iff sym_id is a manifest row (any valence, values or not), a syntax word or, once sealed, a q.q builtin `.q`
 * name.  O(1), for the lexical assign gates — what they make of it is theirs.  False before q_registry_init. */
int q_registry_is_reserved(int64_t sym_id);

/* True iff sym_id is one of the seven syntax words, Q_SYM_DO..Q_SYM_DELETE (q_ops.h). */
int q_registry_is_syntax_word(int64_t sym_id);

/* End of bootstrap: record every `.q` name defined so far as builtin, with its value (locked from here, so the
 * reads below take it from the registry), and engage q_registry_locked.  Before it, q.q is still defining its own
 * `.q` entries. */
void q_registry_seal(void);
/* A write landed in `.q`: once sealed, the reads below look in `.q` for a name the seal did not record. */
void q_registry_dotq_written(void);
/* True once the bootstrap has sealed: a core file's own writes come before it. */
bool q_registry_sealed(void);

/* True iff sym_id is a reserved word or a builtin `.q` name, once sealed.  Callers apply it: q_env_set to a root or
 * `.q.<sym_id>` target (and to each entry of a whole-`.q` write). */
int q_registry_locked(int64_t sym_id);

/* THE keyword lookup the parser binds by: a manifest verb's value (the monadic cell, else the dyadic), else the `.q`
 * entry of that name (a q.q builtin, or a user extension once sealed), BORROWED; NULL for any other name. */
ray_t* q_registry_keyword(int64_t sym_id);

/* A USER `.q` entry (a key of the live `.q` that is no builtin): its value, BORROWED; NULL otherwise and before the
 * seal.  Such a name is a keyword from the moment it exists: the parser binds it and every `name:` spelling of it is
 * refused, so a call never consults `.q`. */
ray_t* q_registry_dotq_ext(int64_t sym_id);

/* The infix rule: s[0..n) is infix iff its `.q` entry has rank >= 2.  A keyword's entry is the immutable
 * registry value, so the manifest answers for it; any other name's entry is q_registry_keyword's, read without interning. */
int q_registry_is_infix(const char* s, size_t n);

/* The live `.q` the three reads above take, BORROWED; NULL for none. */
ray_t* q_registry_dotq(void);

/* Borrowed value for a MANIFEST ROW at one valence — the row-pointer twin of
 * q_registry_lookup; NULL when the row has no value at that valence (or the
 * registry is down).  `row` MUST be a Q_OPS[] row (q_ops_find/q_ops_table) —
 * static storage, so callers may hold one across calls. */
ray_t* q_registry_row_value(const struct q_op* row, q_valence_t valence);

/* The unary C kernel a glyph+adverb arm monomorphizes to for a `mono`/`mono_scan` row: a QR_COVER row's kernel
 * (its value is the extension itself, so applying that would recurse), else the row's monadic value (`sum`).
 * Borrowed; NULL when the row has no monadic cell. */
ray_t* q_registry_row_kernel(const struct q_op* row);

/* The C kernel a cover or composition row runs when its structured value is applied at this valence (`<>` is
 * `'[not;=]`, its dyadic kernel q_ne_wrap); NULL when the row has none there.  Borrowed. */
ray_t* q_registry_row_kernel_at(const struct q_op* row, q_valence_t valence);

/* The registry carrier that fresh, a just-built composition, projection or derived function (its carrier kind and
 * slot-0 head passed in, as the constructor has them), structurally IS (a user's `'[not;=]` is `<>`), so every
 * construction of a keyword's structure is the one registry value.  Borrowed; NULL when fresh matches none. */
ray_t* q_registry_intern_carrier(ray_t* fresh, int kind, ray_t* head);

/* THE fn-value -> kdb primitive code home (`value +` and the wire's 101h/102h
 * byte share it): the value's manifest row's kdb_op column, falling back for an
 * aliased env snapshot (`count` and monadic `#` are one kernel) to the code its
 * rows agree on.  -1 when no row claims the value, or they disagree, or the row
 * has no code.  *valence_out (optional)
 * gets the MANIFEST cell the value was found in — the 101h/102h class, which for
 * an arity-less ray_fn_vary value the C signature cannot supply. */
int q_registry_kdb_op_of(const ray_t* value, q_valence_t* valence_out);

/* The kdb_op column read BACKWARDS (the wire-decode direction): borrowed
 * value of the first manifest row carrying primitive `code` with a value at
 * `valence` — same-code rows are interchangeable spellings of ONE kdb
 * primitive, glyph rows leading (101h code 13 decodes as `#:`, not `count`).
 * NULL when no row serves it. */
ray_t* q_registry_kdb_op_value(int code, q_valence_t valence);

/* Recover the q-surface provenance of a registry value (by pointer identity).
 * Returns true and fills *out on a hit; false if `value` is not a registry
 * value.  Consumed by the 2b formatter to print the original q glyph.
 *
 * For a WRAPPER value, the first row registered with it (a shared primitive's
 * glyph: `neg` names `-`).  Pass-through/rename values are the
 * shared env builtin object, and several q spellings may alias one env object
 * (e.g. `#`-monadic and `count`); for those, this returns the first-registered
 * spelling — 2b disambiguates aliased pass-throughs from the parse-site glyph,
 * not from this value-keyed lookup. */
bool q_registry_provenance(const ray_t* value, q_provenance_t* out);


/* Release every retained entry and reset.  Idempotent; also serves as
 * partial-cleanup on a failed init.  Must run before ray_env_destroy. */
void q_registry_destroy(void);

/* PARSER-EMBEDDED marker heads (borrowed; NULL before q_registry_init).
 * q_eval intercepts the literal-ctor value by pointer identity and builds
 * natively; q_fmt renders it `enlist` (table literals need no marker — they
 * parse to plain dict-then-flip trees).
 *   list    — paren-list literal `(1;2;3)` (the head value is what
 *             distinguishes a literal from the shape-identical (v;i)).  It IS
 *             the `enlist` row's monadic value, NOT a spelling-less twin: one
 *             value, so it carries a manifest row and thus a wire code, and
 *             `(enlist)~first parse"(1 2;3 4)"` holds.  Applying it (each/
 *             projection/`.`) runs real enlist — only a tree HEAD is intercepted.
 *   compose — `'[f;g;…]` bracket form (the apply module's compose_apply) */
ray_t* q_registry_list_value(void);
ray_t* q_registry_compose_value(void);

/* The six ITERATOR values (103h) by adverb id (0=' 1=/ 2=\ 3=': 4=/: 5=\:);
 * borrowed, NULL before q_registry_init or out of range.  The parser emits
 * these for a `'`/`/`/`\`/`':`/`/:`/`\:` token in BOTH term and postfix
 * position, so `+/`, `(/;+)` and `(/)[+]` are one shape. */
ray_t* q_registry_iter_value(int adv);
int    q_registry_iter_of(const ray_t* v);

/* q_registry_name_sanitize answers an interned symbol id by the `.Q.id` atom rule.
 * q_registry_names_id is `.Q.id`'s table rule over n names, in place: each is sanitized, a reserved word or `i`
 * gains "1", then every repeat of a name gains its occurrence number until all differ
 * (releases/ChangesIn4.1.md#qid; `x`x1`x is `x`x1`x11, KxSystems/csv test.q:134).
 * q_name_dedup answers a generated name that clashes with none of the previous ones, appending 1,2,... */
int64_t q_registry_name_sanitize(int64_t sym_id);
void    q_registry_names_id(int64_t* names, int64_t n);
int64_t q_name_dedup(int64_t sym_id, const int64_t* previous, int64_t n_previous);

/* kdb's keywords, unordered and owned: the syntax words and the keyword rows kdb codes as a word (23 and up, the
 * QKOP note in q_ops.c).  `.Q.res` shows them; no parse decision reads them. */
ray_t* q_registry_name_keywords(void);

/* The `.q` roster: an OWNED derived namespace view (caller releases; the
 * leading empty-sym :: marker entry rides along), NULL before q.q loads —
 * introspection reads the namespace here rather than opening its own path to
 * the env from ops/. */
ray_t* q_registry_qsrc_ns(void);

#endif /* Q_REGISTRY_H */
