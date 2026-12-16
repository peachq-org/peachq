/* q op manifest — the SINGLE authoritative table of every C-rostered q verb.
 *
 * One source, two consumers (spec 2026-07-03-q-op-registry-complete-design.md,
 * "Bootstrap — split lexical metadata from runtime values"):
 *   1. the LEXER (src/qlang/q_parse.c) — a keyword's infix-ness, static, via
 *      q_lex_is_kw_infix() (a non-keyword asks `.q` at run time: q_registry_is_infix);
 *   2. the REGISTRY builder (src/qlang/q_registry.c) — builds the runtime
 *      (name, valence) -> ray_t function value + q-surface provenance, by
 *      iterating q_ops_table().
 *
 * Scope: every C-rostered q verb, including the type-dispatch glyphs (`! ? $ @ .
 * _`, landed in 2c-2+).  NOT every q KEYWORD: q.q-hosted keywords with no lexer
 * or registry involvement and default purity (med, md5, ...) have no row — they resolve as
 * `.q` entries (q_eval's bare-name `.q.<name>` fallback).
 * A registry miss still means "not resolvable at that valence."  Cells whose
 * q semantics have NO clean rayfall target stay QR_NONE rather than a guessed
 * binding — currently the reserved `any`/`all` rows and monadic `:`; qSQL
 * statement forms are parse shapes awaiting the plan-router wave, not
 * registry cells.  A GLYPH row's monadic cell is its k UNARY FORM
 * (basics/exposed-infrastructure.md) and is OPERATIVE at one argument: see the
 * unary-form rule in q_eval_apply.c. */
#ifndef Q_OPS_H
#define Q_OPS_H

#include <stddef.h>
#include "rayforce.h"   /* ray_t (the q_ops_identity* accessors) */
#include <stdint.h>

/* Lexical class — how the scanner treats the token: glyphs are the CL_VERB chars, adverbs the CL_ADVERB chars.
 * Whether a keyword is INFIX is not a class: it is the row's valence (q_lex_is_kw_infix). */
typedef enum {
    QLEX_GLYPH = 1,     /* +, -, =, #, <=, ... (single/multi-char verb glyph) */
    QLEX_KW,            /* alnum keyword (div, til, count, ...)               */
    QLEX_ADVERB         /* / \ ' /: \: ':                                       */
} q_lex_class;

/* How the registry builds the value for one (row, valence).  No per-verb kinds
 * (the per-verb QK_* members were retired 2026-07-14 — rows now carry the
 * wrapper FUNCTION POINTER directly, so adding a common verb is one manifest
 * row + one wrapper body + one decl, with no enum member or switch case): */
typedef enum {
    QK_NONE = 0,        /* no value at this valence (deferred / not applicable) */
    QK_ENV,             /* reuse env builtin named `target` (pass-through/rename)*/
    QK_FN,              /* bespoke q-semantics wrapper: bind the row's fn per
                         * its arity/atomic fields (see q_recipe_t)             */
    QK_QSRC,            /* value is the q.q definition `.q.<target>`: skipped at
                         * registry init (q.q loads after), installed by the
                         * post-bootstrap q_registry_bind_qsrc pass             */
    QK_COMP,            /* value is the composition of the rows named in
                         * `target` (space-separated, in `'[…]` order), every
                         * part monadic but the last, which is at this cell's
                         * valence, built once every row is.  `fn` is the C
                         * kernel the apply module runs for it                */
    QK_ALIAS            /* SHARE the value already built for row `target` at
                         * THIS valence — a second reserved spelling, never a
                         * second object (`not` is `~:`, `type` is `@:`).  The
                         * alias contributes a NAME only: value identity
                         * (display, wire op, provenance) stays with the target,
                         * so the target row must precede the alias here.      */
} q_build_kind;

/* Wrapper-fn carrier for the manifest rows.  A generic function-pointer type
 * so this header stays free of runtime types (ray_t) for the lexer's sake;
 * q_registry.c casts back to the exact ray_{unary,binary,vary}_fn signature
 * selected by `arity` before binding (round-tripping a function pointer
 * through another function-pointer type is well-defined C). */
typedef void (*q_wrap_fn_t)(void);

/* One (row, valence) build recipe.  `target` is the rayfall env name (QK_ENV)
 * or the canonical rayfall LOWERING name for a wrapper (QK_FN) — the aux-name
 * the compiler/query DAG route on (RAY_FN_Q_LOWER) — or the ALIASED ROW's q
 * spelling (QK_ALIAS); NULL when QK_NONE. */
typedef struct {
    q_build_kind kind;
    const char*  target;
    q_wrap_fn_t  fn;      /* QK_FN: the wrapper body (decl: q_registry_internal.h) */
    uint8_t      arity;   /* QK_FN: 1 = ray_unary_fn, 2 = ray_binary_fn, 0 = vary  */
    uint8_t      atomic;  /* QK_FN: build with RAY_FN_ATOMIC (eval auto-broadcast) */
} q_recipe_t;

/* Row-recipe constructors — the manifest's whole build vocabulary.
 * A = RAY_FN_ATOMIC (eval broadcasts over vectors/structures; wrappers
 * without it drive their own iteration or are shape-changing). */
#define QR_NONE       { QK_NONE, NULL, NULL,               0, 0 }
#define QR_ENV(t)     { QK_ENV,  (t),  NULL,               0, 0 }
#define QR_FN1(t, f)  { QK_FN,   (t),  (q_wrap_fn_t)(f),   1, 0 }
#define QR_FN1A(t, f) { QK_FN,   (t),  (q_wrap_fn_t)(f),   1, 1 }
#define QR_FN2(t, f)  { QK_FN,   (t),  (q_wrap_fn_t)(f),   2, 0 }
#define QR_FN2A(t, f) { QK_FN,   (t),  (q_wrap_fn_t)(f),   2, 1 }
/* FNV = FN at Vary arity (ray_vary_fn, args+n), NOT the FNV hash: one entry
 * point per overloaded glyph (`?` `!` `@` `.`) dispatching on call rank */
#define QR_FNV(t, f)  { QK_FN,   (t),  (q_wrap_fn_t)(f),   0, 0 }
#define QR_QSRC(t)    { QK_QSRC, (t),  NULL,               0, 0 }
/* COVER = a QSRC cell whose `.q.<t>` value is kdb's structure for the keyword (`sums` IS `+\`,
 * exposed-infrastructure.md:72; `union` IS `'[distinct;,]`) and whose `f` is the C kernel the apply module runs
 * when that value is applied at this valence (q_registry_row_kernel_at); COMP2 = the same for a glyph, which q.q
 * cannot name as a `.q` entry (`<>` IS `'[not;=]`) */
#define QR_COVER(t, f)  { QK_QSRC, (t), (q_wrap_fn_t)(f),   1, 0 }
#define QR_COVERA(t, f) { QK_QSRC, (t), (q_wrap_fn_t)(f),   1, 1 }
#define QR_COVER2(t, f) { QK_QSRC, (t), (q_wrap_fn_t)(f),   2, 0 }
#define QR_COMP2(t, f)  { QK_COMP, (t), (q_wrap_fn_t)(f),   2, 0 }
#define QR_ALIAS(t)   { QK_ALIAS,(t),  NULL,               0, 0 }

/* One manifest row: a q verb, its lexical class, its monadic/dyadic build recipes
 * (QR_* above), and the introspection metadata surfaced verbatim as the `.Q.ops[]`
 * columns.  deterministic/sideeffect stay PURE METADATA; family, mono and the
 * keyword-row adverb_hof became OPERATIVE with the eval-rebuild skeleton — the
 * apply module (src/qlang/eval/) dispatches its family lifts, `/`-
 * monomorphization and native HOF routing on them (legacy eval still reads
 * none).  Every row sets all fields explicitly (-Wmissing-field-initializers).
 * Classification rosters + border rulings live in q_ops.c (the deterministic/
 * sideeffect AUDIT and FAMILY AUDIT blocks); the `family` vocabulary is
 * atomic|map|aggregate|index|rowid|structural|irregular|none (defs:
 * git show b3cb3bcae:actionable-plans/2026-07-15-uniform-structure-dispatch.md).  Per-verb help
 * strings live OUTSIDE the binary (help-builtins.tsv). */
/* Rank-2 sub-law of an `aggregate` row — what the L3 lift does with a NESTED
 * argument (a dict's rank-2 values, or a plain nested list).  Zero-default is
 * "no rank-2 law": first/last reduce to an ITEM, not a column (ref/first.md). */
typedef enum {
    QNEST_NONE = 0,
    QNEST_FOLD,     /* reduce the OUTER axis with the atomic dyad this row is the
                     * `mono` of, so nulls propagate through the dyad rather than
                     * being re-implemented.  Exactly basics/math.md's roster
                     * `avg min max sum` — "for nested x these functions preserve
                     * the nulls" (`max (1 2;0N 4)` is `1 4`, `min` is `0N 2`) */
    QNEST_MEAN,     /* QNEST_FOLD over `+`, scaled by the outer count — ref/avg.md
                     * "If x is a nested list, null items make the average null" */
    QNEST_COLUMNS   /* agg each flip x (on a DYAD, BOTH args' columns zipped):
                     * the 4.1t "traverse columns of tables and general/anymap/
                     * nested lists" rule (ref/dev.md, ref/var.md, ref/avg.md).
                     * A unary row takes EVERY general list, nested or not */
} q_nested_law;

/* a `family` spelling as a value; Q_FAM_UNSET = no family (an alias row) or a spelling outside the vocabulary */
typedef enum {
    Q_FAM_UNSET = 0, Q_FAM_ATOMIC, Q_FAM_MAP, Q_FAM_AGGREGATE, Q_FAM_INDEX,
    Q_FAM_ROWID, Q_FAM_STRUCTURAL, Q_FAM_IRREGULAR, Q_FAM_NONE
} q_family_t;
q_family_t q_ops_family_of(const char* family);

typedef struct q_op {
    const char*  name;          /* q surface spelling — the lookup key + registry provenance */
    q_lex_class  lex;           /* how the scanner treats the token (QLEX_* above) */
    q_recipe_t   mon;           /* monadic build recipe (QR_NONE = no value at this valence) */
    q_recipe_t   dyad;          /* dyadic  build recipe */
    const char*  adverb_hof;    /* adverb rows: the rayfall HOF the adverb IS (' map, / fold, \ scan).
                                 * Keyword-HOF rows (each/peach/over/scan/prior) also set it so the
                                 * evaluator routes them to native adverb arms; else NULL */
    uint8_t      deterministic; /* 1 iff the result depends only on the arguments (no RNG/session/env/disk read) */
    uint8_t      sideeffect;    /* 1 iff applying it can change state (assign by name/mutate/IPC/system/I/O) */
    const char*  family;        /* structure-dispatch family (see above); consumed by the apply module */
    const char*  mono;          /* dyad rows: keyword whose kernel a `/`-derivation monomorphizes to
                                 * (`+`->sum `*`->prd `|`->max `&`->min `,`->raze); else NULL */
    const char*  mono_scan;     /* the same for a `\`-derivation (`+`->sums `&`->mins).  Its OWN
                                 * column, never `mono`+"s": `,` reduces to raze and scans to
                                 * nothing, so the spelling rule would name a verb that does not
                                 * exist.  Zero-default; only rows with a running twin set it. */
    uint8_t      name_lift;     /* 1: a sym-atom first arg in this row's amend forms NAMES a global —
                                 * the apply seam resolves it, runs the pure form, rebinds, returns
                                 * the sym (ref/amend.md handle d).  Flag-gated, never sym-sniffed:
                                 * sym atoms are legal data.  Trailing field, zero-default: only
                                 * lifted rows set it (designated init; insert/upsert adopt later). */
    uint8_t      nested;        /* aggregate rows: the QNEST_* rank-2 sub-law above.  Trailing
                                 * field, zero-default (designated init). */
    int8_t       kdb_op1;       /* kdb primitive code PLUS ONE (0 = none) — set via
                                 * QKOP (q_ops.c), read via q_ops_kdb_op below. */
} q_op_t;

/* The row's kdb primitive code — the 101h/102h wire byte and `value +` -> 1 —
 * or -1 when the verb has none.  The numbering is KX's FROZEN historical
 * constant (javakdb c.java operator tables); peachq never allocates into it. */
static inline int q_ops_kdb_op(const struct q_op* row) { return (int)row->kdb_op1 - 1; }

/* The manifest table; sets *n to its length.  Stable storage (static const). */
const q_op_t* q_ops_table(int* n);

/* The manifest row named s[0..len), or NULL if the name is not a C-rostered
 * verb (a q.q-hosted keyword may have none).  The one lookup into Q_OPS[] by
 * spelling (rule 3: never an env lookup by q spelling). */
const q_op_t* q_ops_find(const char* s, int len);

/* Which USE a q_ops_identity caller is — a parameter naming the asking site,
 * never verb knowledge (which verbs seed/fill stays in the q_ops.c table).
 * QI_VALUE: the bare element — empty-Over answer (accumulators.md), which Each
 * Prior reads as its seed (maps.md; ref/deltas.md "The predecessor of the first
 * item is 0", ref/ratios.md "... is 1"), `x op: y` default (ref/assign.md:138).
 * QI_SEED: a non-empty fold's seed — answered only for a two-sided identity
 * (accumulators.md Unary application; `-`/`%` fold from the first item,
 * ref/divide.md:38).  QI_FILL: a dict key-union's missing side — its own
 * per-verb law (ref/subtract.md:46 vs ref/divide.md:65). */
typedef enum { QI_VALUE, QI_SEED, QI_FILL } q_id_use_t;

/* THE identity-element home: a small name-keyed table in q_ops.c BESIDE the
 * manifest, never a Q_OPS[] column (ruling 2026-08-12).  Returns the OWNED
 * element (rc=1), or NULL when q knows none for that use or no single value
 * names it (q_ops_identity_is_null). */
ray_t* q_ops_identity(const char* spelling, q_id_use_t use);

/* 1 when the identity is the OTHER operand's own null, so `null op y` is y. */
int q_ops_identity_is_null(const char* spelling);

/* 1 when a dict key-union's missing cells are the other side's typed nulls instead of a fill identity. */
int q_ops_fill_is_null(const char* spelling);

/* 1 when a dict key-union runs x op y as y op' x, so y's keys come first (x>y is y<x). */
int q_ops_pair_flips(const char* spelling);

/* The row a QK_ALIAS row is a second spelling of, or NULL when `row` is not an
 * alias.  Every dispatch column (value, family, recipe shape) is the target's, so
 * both the registry builder and `.Q.ops` resolve through here rather than reading
 * a mirrored copy; only the purity flags are the alias row's own. */
const q_op_t* q_ops_alias_target(const q_op_t* row);

/* The atomic-dyad row that folds `row`'s outer axis under QNEST_FOLD/QNEST_MEAN
 * — the `mono` column read BACKWARDS (`sum`->`+`, `max`->`|`), so the sub-law
 * derives from the manifest and needs no roster.  NULL for the other laws. */
const q_op_t* q_ops_nested_dyad(const q_op_t* row);

/* True iff s[0..len) is a keyword row with a dyadic recipe — the builtin half of the infix rule
 * (q_registry_is_infix).  Static-only: no runtime registry dependency. */
int q_lex_is_kw_infix(const char* s, int len);

/* THE fixed symbols: every runtime interns the empty symbol, these names, then every Q_OPS[] row in row order
 * (q_ops_seed_syms), so each ID is a constant and a row's ID is Q_SYM_OPS0 plus its index.  DO..DELETE are the
 * reserved words that are SYNTAX, not functions, which alone the parser refuses; the .z.p* run is IPC_HOOK_* order. */
#define Q_SYM_NAMES(X) \
    X(DO, "do") X(IF, "if") X(WHILE, "while") X(SELECT, "select") X(EXEC, "exec") X(UPDATE, "update") \
    X(DELETE, "delete") X(SEMI, ";") X(SELF, ".z.s") X(ZVS, ".z.vs") X(DOTQ, ".q") X(PQ, "pq") X(Z, "z") X(Q, "q") \
    X(ZPO, ".z.po") X(ZPC, ".z.pc") X(ZPG, ".z.pg") X(ZPS, ".z.ps") X(ZPW, ".z.pw") X(ZBM, ".z.bm") \
    X(ARGX, "x") X(ARGY, "y") X(DCOLON, "::") X(BY, "by") X(FROM, "from")
#define Q_SYM_ENUM(name, spelling) Q_SYM_##name,
enum { Q_SYM_EMPTY, Q_SYM_NAMES(Q_SYM_ENUM) Q_SYM_OPS0 };

/* Interns the fixed symbols into a fresh interner; nonzero if any ID differs from its constant. */
int q_ops_seed_syms(void);
/* A fixed name's spelling (below Q_SYM_OPS0), else NULL. */
const char* q_ops_fixed_name(int64_t id);
int64_t q_ops_sym(const q_op_t* row);
/* The row whose fixed ID is id, else NULL. */
const q_op_t* q_ops_row_of_sym(int64_t id);

/* True iff s[0..len) is a RESERVED q verb name (any manifest row).  q reserves
 * its primitives — `div:5` raises 'assign (ADR 0003 Decision 1).  Static-only. */
int q_ops_is_reserved(const char* s, int len);

#endif /* Q_OPS_H */
