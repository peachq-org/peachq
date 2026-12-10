// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* q op registry — see q_registry.h for the contract.
 *
 * The roster is now DRIVEN BY THE SINGLE-SOURCE MANIFEST (src/qlang/q_ops.c
 * Q_OPS[]).  q_registry_init iterates the manifest and, for every (row,
 * valence) whose build-kind is not QK_NONE, builds the owned rayfall function
 * VALUE and records its q-surface provenance.  The lexer derives its keyword
 * classification from the SAME manifest (q_lex_is_kw_infix), so the parser's
 * verb set and eval's verb set can never drift.
 *
 * Ground truth for the roster + the deferred glyphs lives in q_ops.c.  The
 * non-obvious mechanics the wrappers depend on:
 *   - rayfall `%` is MODULO and `/` is FLOAT-DIVIDE, so q `%` renames `/`.
 *   - q `#`/`_` cannot reuse rayfall `take`/`remove` verbatim (opposite arg
 *     order / dict-key semantics), so they are wrappers with the arg-swap /
 *     range-drop baked in.  q monadic `-` is negate (aliased to `neg`).
 *
 * LOWERING METADATA: each wrapper's rayfall aux-name is set to the CANONICAL
 * rayfall verb it lowers as (== != take drop) and it carries RAY_FN_Q_LOWER
 * (RAY_FN_Q_LOWER, lang/eval.h), so the compiler + query DAG dispatch on that name
 * (q `=` hits ray_eq) instead of declining every non-canonical
 * value head to the eval fallback.  Pass-through/rename values ARE the env
 * builtin object, so they name-route via the existing canonical-identity path.
 *
 * REGISTRY-INIT PRECONDITION (codex #1): value embedding requires an
 * initialised registry, and a registry builder MUST NEVER call q_parse during
 * bootstrap (it would recurse into a not-yet-ready registry).  Builders here
 * touch ray_env_get / ray_fn_* and the apply module's compose head — never the parser.  A debug re-entry
 * guard (g_building) marks the bootstrap window and is the seam 2b's
 * parser-flip enforcement extends. */
#define _POSIX_C_SOURCE 200809L
#define Q_OPS_ENV_GRANDFATHER /* legitimate owner: registry QR_ENV recipes snapshot env values */
#include "qlang/q_count.h"
#include "qlang/q_registry_internal.h" /* the split's shared surface — brings qlang/q_registry.h + qlang/q_ops.h */
#include "qlang/base/q_err.h"
#include "qlang/q_env.h"   /* q_env_get — q-bound builtins are snapshot sources too; q_env_ns_probe/_member */
#include "lang/env.h"      /* ray_env_get (bootstrap catalogue); ray_fn_unary/binary/vary */
#include "lang/eval.h"     /* RAY_FN_ATOMIC/SPECIAL_FORM/Q_LOWER — attrs stamped on built values */
#include "lang/internal.h" /* ray_sym_str — name display */
#include "table/sym.h"     /* ray_sym_intern_runtime, RAY_SYM_W64 — name interning */
#include "store/serde.h"   /* ray_serde_set_fn_hooks — fn-value serde round-trip */
#include "qlang/eval/q_eval.h" /* q_eval_apply_iter_new — the iterator carriers */
#include "qlang/base/q_type.h"  /* q_type_init — bakes the result-type matrix */
#include "qlang/q_prim.h"       /* q_match_rec — carrier interning */
#include <assert.h>
#include <stdint.h>        /* INT64_MAX */
#include <stdio.h>         /* snprintf */
#include <string.h>
#include <stdlib.h>

typedef struct {
    int64_t     sym_id;
    q_valence_t valence;
    ray_t*      value;       /* owned (rc>=1) */
    ray_t*      kernel;      /* a cover or QR_COMP2 cell: the owned C kernel under the structured value; else NULL */
    const q_recipe_t* recipe; /* the cell this entry was built from */
    const q_op_t* row;       /* the manifest row this entry was built from */
    /* provenance */
    const char* spelling;    /* q surface name (static, from the manifest) */
    const char* lower_name;  /* canonical rayfall routing name             */
    int         is_wrapper;
    const q_op_t* alias_of;  /* QK_ALIAS: the row this entry is a second NAME for,
                              * else NULL.  An alias contributes a name and nothing
                              * else, so the target row is what lookups dispatch on
                              * and what the value index + provenance keep naming —
                              * the alias can then never diverge from the glyph. */
} entry_t;

/* Row cap: every manifest row can contribute at most two entries; every
 * capacity below derives from this ONE constant.  Grown 96->128 (list-verb
 * 2026-07-06)->256 (2026-07-07: set-ops+sort+control-flow+atomic-math pushed
 * the row count past 128). */
#define REG_ROW_CAP 256
static entry_t g_entries[2 * REG_ROW_CAP];
static int     g_count    = 0;
static bool    g_inited   = false;
static bool    g_sealed   = false;   /* reserved names locked (q_registry_seal) */
static int64_t g_dotq;
static bool    g_building = false;   /* debug re-entry guard (see header note) */

/* ---- O(1) resolution indexes -------------------------------------------
 * Derived from the manifest/entries at init (rule 3: no second home for verb
 * spellings) and torn down with the registry, so the cached sym ids die with
 * the runtime's sym table.  Open-addressed, power of two, load <= 1/2 at
 * the row/entry caps. */

#define SYM_SLOTS (2 * REG_ROW_CAP)     /* keys: the manifest rows plus the reserve_name words */
typedef struct {
    int64_t       sym_id;
    const q_op_t* row;      /* non-NULL == occupied: a manifest row or a reserve_name marker */
    int16_t       ent[3];   /* [valence] -> g_entries idx, -1 = no value  */
} sym_slot_t;
static sym_slot_t g_sym_idx[SYM_SLOTS];
static int        g_sym_used = 0;

#define VAL_SLOTS (4 * REG_ROW_CAP)     /* keys: one per (value, valence) entry */
typedef struct {
    const ray_t*  value;    /* key (with valence); non-NULL == occupied */
    const q_op_t* row;      /* NULL once aliased at this valence        */
    q_valence_t   valence;
    uint8_t       aliased;
} val_slot_t;
static val_slot_t g_val_idx[VAL_SLOTS];
static int        g_val_used = 0;

/* manifest-row index x valence -> g_entries idx (q_registry_row_value) */
static const q_op_t* g_ops_base;
static int           g_ops_n;
static int16_t       g_row_ent[REG_ROW_CAP][3];
static uint8_t       g_row_fam[REG_ROW_CAP];

/* the values that are a composition, projection or derived function, by carrier kind, scanned on every such
 * construction (q_registry_intern_carrier): head is the primitive at slot 0, which a match must share, else NULL */
typedef struct { ray_t* value; ray_t* head; } car_ent_t;
static car_ent_t g_car[Q_EVAL_CAR_COMP + 1][REG_ROW_CAP];
static int       g_car_n[Q_EVAL_CAR_COMP + 1];

static size_t idx_hash(uint64_t k, size_t mask) {
    return (size_t)((k * 0x9E3779B97F4A7C15ull) >> 32) & mask;
}

static sym_slot_t* sym_slot(int64_t sym_id, int insert) {
    for (size_t i = idx_hash((uint64_t)sym_id, SYM_SLOTS - 1);;
         i = (i + 1) & (SYM_SLOTS - 1)) {
        sym_slot_t* s = &g_sym_idx[i];
        if (!s->row) {
            if (!insert) return NULL;
            g_sym_used++;
            assert(g_sym_used <= SYM_SLOTS / 2);
            s->sym_id = sym_id;
            s->ent[Q_MONADIC] = s->ent[Q_DYADIC] = -1;
            return s;   /* caller stamps ->row (the occupancy marker) */
        }
        if (s->sym_id == sym_id) return s;
    }
}

/* a name with no manifest row holds a valueless slot: a syntax word, or a q.q-defined `.q` name once sealed */
static const q_op_t SYNTAX_WORD, DOTQ_BUILTIN;
static void reserve_name(int64_t sym_id, const q_op_t* mark) {
    sym_slot_t* s = sym_slot(sym_id, 1);
    if (!s->row) s->row = mark;
}

static val_slot_t* val_slot(const ray_t* value, q_valence_t valence, int insert) {
    if (!value) return NULL;
    uint64_t k = (uint64_t)(uintptr_t)value ^ ((uint64_t)valence << 60);
    for (size_t i = idx_hash(k, VAL_SLOTS - 1);; i = (i + 1) & (VAL_SLOTS - 1)) {
        val_slot_t* s = &g_val_idx[i];
        if (!s->value) {
            if (!insert) return NULL;
            g_val_used++;
            assert(g_val_used <= VAL_SLOTS / 2);
            s->value   = value;
            s->valence = valence;
            return s;
        }
        if (s->value == value && s->valence == valence) return s;
    }
}

/* Two rows can share one value at one valence (`reverse` and `|`-monadic are one
 * env object; `$` and `mmu` one primitive).  A two-valence row's `family` describes
 * its DYAD, so it is the wrong answer for the monad and the right one for the dyad:
 * the monad prefers the row with no dyad, the dyad the row with both, and only a
 * pair with no such winner stays undecidable. */
static const q_op_t* row_prefer(const q_op_t* a, const q_op_t* b, q_valence_t v) {
    int a2 = a->mon.kind != QK_NONE && a->dyad.kind != QK_NONE;
    int b2 = b->mon.kind != QK_NONE && b->dyad.kind != QK_NONE;
    if (a2 == b2) return NULL;
    return (v == Q_DYADIC) == (a2 != 0) ? a : b;
}

/* Register g_entries[idx] in every index.  The sharing verdict is a static
 * property of the built registry, computed HERE once, so q_registry_row_of
 * is one probe yet still answers NULL for a pair row_prefer cannot separate. */
static void idx_add_entry(int idx) {
    entry_t* e = &g_entries[idx];
    sym_slot_t* s = sym_slot(e->sym_id, 1);
    s->row = e->row;
    s->ent[e->valence] = (int16_t)idx;
    if (!e->alias_of) {   /* a QK_ALIAS name must not blank the target's verdict */
        val_slot_t* v = val_slot(e->value, e->valence, 1);
        /* hof_row (q_eval_apply.c) probes only boot lambdas for a keyword-HOF row */
        assert(!(e->valence == Q_DYADIC && e->row->adverb_hof && e->row->lex == QLEX_KW) ||
               q_eval_apply_carrier_kind(e->value) != Q_EVAL_CAR_LAMBDA ||
               q_eval_apply_lambda_is_boot((ray_t*)e->value));
        if (!v->aliased && !v->row) v->row = e->row;
        else if (v->row && v->row != e->row) {
            const q_op_t* keep = row_prefer(v->row, e->row, e->valence);
            if (keep) v->row = keep;
            else { v->row = NULL; v->aliased = 1; }
        }
    }
    ptrdiff_t r = e->row - g_ops_base;
    if (r >= 0 && r < g_ops_n) g_row_ent[r][e->valence] = (int16_t)idx;
    q_car_kind_t k = q_eval_apply_carrier_kind(e->value);
    if (!e->alias_of && (k == Q_EVAL_CAR_COMP || k == Q_EVAL_CAR_PROJ || k == Q_EVAL_CAR_DERIV)) {
        ray_t* h = q_eval_apply_car_head(e->value);
        g_car[k][g_car_n[k]++] = (car_ent_t){ e->value, q_eval_apply_is_fnval(h) ? h : NULL };
    }
}

/* The built entry for (row, valence), or NULL — the one read of g_row_ent. */
static entry_t* row_entry(const q_op_t* row, q_valence_t valence) {
    if (!row || !g_ops_base || (valence != Q_MONADIC && valence != Q_DYADIC))
        return NULL;
    ptrdiff_t i = row - g_ops_base;   /* row is &Q_OPS[i] (see q_registry.h) */
    if (i < 0 || i >= g_ops_n) return NULL;
    int16_t e = g_row_ent[i][valence];
    return e < 0 ? NULL : &g_entries[e];
}

static void idx_reset(void) {
    memset(g_sym_idx, 0, sizeof g_sym_idx);
    memset(g_val_idx, 0, sizeof g_val_idx);
    memset(g_row_ent, 0xFF, sizeof g_row_ent);   /* -1 fill */
    g_sym_used = g_val_used = 0;
    memset(g_car_n, 0, sizeof g_car_n);
    g_ops_base = NULL;
    g_ops_n    = 0;
}

/* ===== registry SPECIALS — internal (spelling-less) fn-values ==============
 * ONE plain data table drives the g_specials[] slots, the init build loop,
 * the teardown release loop, and the borrowed-ref accessors below.  Since the
 * eval-rebuild cutover the survivor is the `'[f;g;…]` compose head, which the
 * apply module claims by pointer identity, so its body never runs.
 * Accessors return BORROWED refs, NULL before init. */
enum { SPEC_compose, SPEC_N };

enum spec_kind { SK_UNARY, SK_BINARY, SK_VARY };   /* -> ray_fn_unary/binary/vary */

static ray_t* spec_nyi(ray_t** args, int64_t n) {
    (void)args; (void)n;
    return q_err(QE_NYI);
}

typedef struct { const char* wire; uint8_t kind; uint32_t flags; void* fn; } q_special_t;

static const q_special_t SPECIALS[SPEC_N] = {
    /* compose `'[f;g;…]` head — the apply module's compose_apply claims it */
    [SPEC_compose]     = { "q.compose",   SK_VARY, RAY_FN_NONE,         (void*)spec_nyi },
};
_Static_assert(sizeof SPECIALS / sizeof SPECIALS[0] == SPEC_N, "SPECIALS row count must match SPEC_* enum");

static ray_t* g_specials[SPEC_N];

/* the six iterator values (adv 0=' 1=/ 2=\ 3=': 4=/: 5=\:) — immutable
 * singletons like the specials, so `~` settles them on pointer identity */
static ray_t* g_iters[6];

/* the paren-literal ctor head: BORROWED alias of the `enlist` row's monadic
 * entry (q_registry_init), cached because q_eval probes it on every list node */
static ray_t* g_list_ctor;

ray_t* q_registry_list_value(void)          { return g_list_ctor; }                    /* borrowed */
ray_t* q_registry_compose_value(void)       { return g_specials[SPEC_compose]; }
ray_t* q_registry_iter_value(int adv) {
    return (adv >= 0 && adv < 6) ? g_iters[adv] : NULL;
}

/* the inverse: which iterator IS this value (pointer identity), or -1 */
int q_registry_iter_of(const ray_t* v) {
    for (int a = 0; a < 6; a++)
        if (v && g_iters[a] == v) return a;
    return -1;
}

/* ---- shared q-name sanitization (.Q.id + construction clash repair) ------ */

static int name_char_ok(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

static int name_prev_contains(const int64_t* previous, int64_t n_previous,
                                int64_t sym_id) {
    for (int64_t i = 0; i < n_previous; i++)
        if (previous[i] == sym_id) return 1;
    return 0;
}

static int64_t name_append_suffix(int64_t sym_id, int64_t suffix) {
    ray_t* s = ray_sym_str(sym_id);
    if (!s) return sym_id;
    const char* p = ray_str_ptr(s);
    size_t n = ray_str_len(s);
    char stack[128];
    char* buf = stack;
    int need = snprintf(NULL, 0, "%.*s%lld", (int)n, p, (long long)suffix);
    if (need < 0) { ray_release(s); return sym_id; }
    if ((size_t)need + 1 > sizeof stack) {
        buf = (char*)malloc((size_t)need + 1);
        if (!buf) { ray_release(s); return sym_id; }
    }
    snprintf(buf, (size_t)need + 1, "%.*s%lld", (int)n, p, (long long)suffix);
    int64_t out = ray_sym_intern_runtime(buf, (size_t)need);
    if (buf != stack) free(buf);
    ray_release(s);
    return out;
}

int64_t q_registry_name_sanitize(int64_t sym_id) {
    ray_t* s = ray_sym_str(sym_id);
    if (!s) return ray_sym_intern_runtime("a", 1);
    const char* p = ray_str_ptr(s);
    size_t n = ray_str_len(s);
    char stack[128];
    char* buf = (n + 2 <= sizeof stack) ? stack : (char*)malloc(n + 2);
    if (!buf) { ray_release(s); return ray_sym_intern_runtime("a", 1); }
    size_t w = 0;
    for (size_t i = 0; i < n; i++)
        if (name_char_ok(p[i])) buf[w++] = p[i];
    if (w == 0) buf[w++] = 'a';
    if (buf[0] == '_' || (buf[0] >= '0' && buf[0] <= '9')) {
        memmove(buf + 1, buf, w);
        buf[0] = 'a';
        w++;
    }
    int64_t out = ray_sym_intern_runtime(buf, w);
    if (buf != stack) free(buf);
    ray_release(s);
    return out;
}

void q_registry_names_id(int64_t* nm, int64_t n) {
    int64_t row = ray_sym_intern_runtime("i", 1);
    for (int64_t i = 0; i < n; i++) {
        nm[i] = q_registry_name_sanitize(nm[i]);
        if (q_registry_is_reserved(nm[i]) || nm[i] == row) nm[i] = name_append_suffix(nm[i], 1);
    }
    for (int moved = 1; moved;) {
        moved = 0;
        for (int64_t i = n - 1; i > 0; i--) {   /* last first: the names before i are still this pass's */
            int64_t k = 0;
            for (int64_t j = 0; j < i; j++) k += nm[j] == nm[i];
            int64_t was = nm[i];
            if (k) nm[i] = name_append_suffix(was, k);
            moved |= nm[i] != was;   /* a pass that renames nothing is the last */
        }
    }
}

int64_t q_name_dedup(int64_t base, const int64_t* previous, int64_t n_previous) {
    if (!name_prev_contains(previous, n_previous, base)) return base;
    for (int64_t i = 1; i < INT64_MAX; i++) {
        int64_t cand = name_append_suffix(base, i);
        if (!name_prev_contains(previous, n_previous, cand)) return cand;
    }
    return base;
}

static ray_t* name_append(ray_t* names, const char* s) {
    int64_t id = ray_sym_intern_runtime(s, strlen(s));
    return names && !RAY_IS_ERR(names) ? ray_vec_append(names, &id) : names;
}

ray_t* q_registry_name_keywords(void) {
    int n = 0;
    const q_op_t* ops = q_ops_table(&n);
    ray_t* out = ray_sym_vec_new(RAY_SYM_W64, 64);
    for (int i = 0; q_ops_syntax_word(i); i++) out = name_append(out, q_ops_syntax_word(i));
    for (int i = 0; i < n; i++)
        if (ops[i].lex == QLEX_KW && q_ops_kdb_op(&ops[i]) >= 23) out = name_append(out, ops[i].name);
    return out ? out : q_err(QE_OOM);
}

/* ---- value builders keyed by manifest build-kind ---- */

/* Identity/rename-reuse: snapshot a builtin value by name — q's own bindings
 * (q_builtins) first, then the rayfall kernel catalogue (the ONE bootstrap
 * window where it is still consulted) — and retain it (the registry owns one
 * ref).  Returns NULL if the audited source is absent — a real bug, so
 * q_registry_init fails fast. */
static ray_t* build_env(const char* env_name) {
    int64_t id = ray_sym_intern(env_name, strlen(env_name));
    ray_t* e = q_env_get(id);
    if (!e) e = ray_env_get(id);
    if (!e) return NULL;
    ray_retain(e);
    return e;
}

/* Bespoke wrapper: the manifest row carries the wrapper FUNCTION POINTER and
 * its binding shape (q_recipe_t arity/atomic) — no per-verb enum dispatch.
 * aux-name = the canonical rayfall lowering name; flagged RAY_FN_Q_LOWER so
 * the compiler/query DAG name-route it.
 *
 * SERDE LIMITATION (codex P1, deferred to 2b): generic function serialization
 * (src/store/serde.c) writes ray_fn_name and deserializes via ray_env_get, so a
 * serialized wrapper would come back as the plain like-named builtin (losing the
 * q string/arg-swap semantics), and `_`->"drop" has no env binding at all.  This
 * is NOT reachable in stage 2a: with no parser flip, wrapper VALUES never become
 * user-visible or serializable — they exist only inside the registry and the
 * transient AST the evaluator consumes.  (The pre-2a wrappers, named
 * "="/"#"/"_", were equally non-round-trippable — env has no such names.)  2b,
 * which makes value heads user-visible, must teach serde to recognise
 * RAY_FN_Q_LOWER and re-derive the wrapper from the registry; that fix has a
 * testable surface only once the parser embeds these values. */
static ray_t* build_wrapper(const q_recipe_t* r) {
    uint8_t attrs = (uint8_t)((r->atomic ? RAY_FN_ATOMIC : RAY_FN_NONE) | RAY_FN_Q_LOWER);
    switch (r->arity) {
    case 1:  return ray_fn_unary (r->target, attrs, (ray_unary_fn)r->fn);
    case 2:  return ray_fn_binary(r->target, attrs, (ray_binary_fn)r->fn);
    default: return ray_fn_vary  (r->target, attrs, (ray_vary_fn)r->fn);
    }
}

static int recipe_same(const q_recipe_t* a, const q_recipe_t* b) {
    return a->kind == b->kind && a->fn == b->fn && a->arity == b->arity && a->atomic == b->atomic &&
           (a->target == b->target || (a->target && b->target && strcmp(a->target, b->target) == 0));
}

static const entry_t* code_entry(int code, q_valence_t valence) {
    int n = 0;
    const q_op_t* ops = q_ops_table(&n);
    for (int i = 0; code >= 0 && i < n; i++) {
        const entry_t* e = q_ops_kdb_op(&ops[i]) == code ? row_entry(&ops[i], valence) : NULL;
        if (e) return e;
    }
    return NULL;
}

/* Append and index one entry owning val (and kernel); tgt is the row a QK_ALIAS cell shares, else NULL. */
static void push_entry(const q_op_t* op, q_valence_t valence, const q_recipe_t* r, int64_t sym_id, ray_t* val,
                       ray_t* kernel, const entry_t* tgt) {
    entry_t* e    = &g_entries[g_count++];
    e->sym_id     = sym_id;
    e->valence    = valence;
    e->value      = val;
    e->kernel     = kernel;
    e->recipe     = r;
    e->row        = op;
    e->spelling   = op->name;
    e->lower_name = tgt ? tgt->lower_name : r->target;  /* rayfall routing name */
    e->is_wrapper = tgt ? tgt->is_wrapper : (r->kind != QK_ENV);
    e->alias_of   = tgt ? tgt->row : NULL;
    idx_add_entry(g_count - 1);
}

/* Record one (name, valence) entry.  Returns RAY_OK, or RAY_ERR_DOMAIN if the
 * builder produced NULL/err for a non-QR_NONE recipe (audited source missing). */
static ray_err_t add_entry(const q_op_t* op, q_valence_t valence,
                           const q_recipe_t* r, int64_t sym_id) {
    /* Bootstrap invariant (codex #1): entries are only ever built inside
     * q_registry_init's build window, and a builder must never re-enter the
     * parser.  The builders below touch only ray_env_get / ray_fn_* — never
     * q_parse — so this holds by construction; the assert pins it. */
    assert(g_building);
    if (r->kind == QK_NONE) return RAY_OK;              /* nothing at this valence */
    if (r->kind == QK_QSRC) return RAY_OK;              /* value comes from q.q —
                                                         * installed post-bootstrap
                                                         * by q_registry_bind_qsrc */
    if (r->kind == QK_COMP) return RAY_OK;              /* built by add_comp once
                                                         * every row is       */
    /* QK_ALIAS shares the target's already-built value, so the target row must
     * come EARLIER in the manifest; if it has not been built yet the lookup
     * misses and init fails fast rather than binding a half-built registry. */
    const entry_t* tgt = (r->kind == QK_ALIAS)
        ? row_entry(q_ops_alias_target(op), valence) : NULL;
    if (r->kind == QK_ALIAS && !tgt) return RAY_OK;     /* add_late_alias settles it */
    /* One value per primitive: a row whose kdb code an earlier row already holds at this valence IS that value,
     * so `neg~(-:)`.  It keeps its own row (the value index prefers it as the one-valence spelling); a recipe that
     * disagrees with the holder's is a manifest bug. */
    const entry_t* prim = !tgt ? code_entry(q_ops_kdb_op(op), valence) : NULL;
    if (prim && !recipe_same(prim->recipe, r)) return RAY_ERR_DOMAIN;
    const entry_t* src = tgt ? tgt : prim;
    ray_t* val = src ? (ray_retain(src->value), src->value)
               : (r->kind == QK_ENV) ? build_env(r->target) : build_wrapper(r);
    if (!val || RAY_IS_ERR(val)) return RAY_ERR_DOMAIN; /* fail-fast: audited bug */
    push_entry(op, valence, r, sym_id, val, NULL, tgt);
    return RAY_OK;
}

/* A cell whose value is a structure, owned here (a q.q snapshot or a composition), with the kernel its recipe names.
 * It counts as a wrapper: the value is unique per cell, so pointer-identity provenance is exact
 * (q_registry_provenance).  Serde is UNTOUCHED by that: the `q!…` fn-hook fires only for RAY_FN_Q_LOWER function
 * values; carriers keep riding whatever generic carrier serde exists. */
static ray_err_t add_structure(const q_op_t* op, q_valence_t valence, const q_recipe_t* r, ray_t* val) {
    /* a primitive is never a structure, and one structure is one row: a duplicate would answer the earlier row */
    if ((r->fn && q_ops_kdb_op(op) >= 0) ||
        q_registry_intern_carrier(val, q_eval_apply_carrier_kind(val), q_eval_apply_car_head(val))) {
        ray_release(val);
        return RAY_ERR_DOMAIN;
    }
    ray_t* kernel = r->fn ? build_wrapper(r) : NULL;
    if (r->fn && (!kernel || RAY_IS_ERR(kernel))) { ray_release(val); return RAY_ERR_DOMAIN; }
    push_entry(op, valence, r, ray_sym_intern(op->name, strlen(op->name)), val, kernel, NULL);
    return RAY_OK;
}

static ray_err_t add_comp(const q_op_t* op, q_valence_t valence, const q_recipe_t* r) {
    if (r->kind != QK_COMP) return RAY_OK;
    ray_t* parts[4];
    int n = 0;
    for (const char* p = r->target; *p && n < 4; n++) {
        const char* sp = strchr(p, ' ');
        size_t len = sp ? (size_t)(sp - p) : strlen(p);
        parts[n] = q_registry_lookup_name(p, len, sp ? Q_MONADIC : valence);
        if (!parts[n]) return RAY_ERR_DOMAIN;
        p += len + (sp != NULL);
    }
    ray_t* val = q_eval_apply_value(g_specials[SPEC_compose], parts, n);
    if (!val || RAY_IS_ERR(val)) return RAY_ERR_DOMAIN;
    return add_structure(op, valence, r, val);
}

/* An alias of a composition (`>>` is `<>`) shares a value only add_comp builds; a target still unbuilt fails. */
static ray_err_t add_late_alias(const q_op_t* op, q_valence_t valence, const q_recipe_t* r) {
    if (r->kind != QK_ALIAS || row_entry(op, valence)) return RAY_OK;
    ray_err_t e = add_entry(op, valence, r, ray_sym_intern(op->name, strlen(op->name)));
    return e == RAY_OK && row_entry(op, valence) ? RAY_OK : RAY_ERR_DOMAIN;
}

/* ---- serde hooks: q wrappers round-trip through the registry -------------
 * A RAY_FN_Q_LOWER wrapper serialized by aux-name would deserialize as the
 * like-named env builtin (wrong arg order for `#`, no binding at all for
 * `_`->"drop"), silently losing q semantics.  The writer claims registry
 * wrappers with a `q!<spelling>!<valence>` wire name (fits the standard
 * 15-byte slot); the reader decodes it back to THE registry value.  Internal
 * spelling-less values (scan/list) have no provenance and fall through to
 * the env path — documented, not silently wrong (env scan/list exist). */

static int serde_fn_writer(ray_t* fn, char out[16]) {
    if (!fn || !(fn->attrs & RAY_FN_Q_LOWER)) return 0;
    q_provenance_t pv;
    if (!q_registry_provenance(fn, &pv) || !pv.is_wrapper) return 0;
    int n = snprintf(out, 16, "q!%s!%d", pv.spelling, (int)pv.valence);
    return n > 0 && n < 16;
}

static ray_t* serde_fn_reader(const char* name) {
    if (!name || name[0] != 'q' || name[1] != '!') return NULL;
    const char* sp = name + 2;
    const char* bang = strrchr(sp, '!');
    if (!bang || bang == sp) return NULL;
    q_valence_t v = (q_valence_t)atoi(bang + 1);
    if (v != Q_MONADIC && v != Q_DYADIC) return NULL;
    ray_t* hit = q_registry_lookup_name(sp, (size_t)(bang - sp), v);
    if (!hit) return NULL;      /* falls through to the env path -> name error */
    ray_retain(hit);
    return hit;                 /* owned, per the hook contract */
}

/* ---- API ---- */

ray_err_t q_registry_init(void) {
    if (g_inited) return RAY_OK;   /* idempotent */
    q_type_init();                 /* the result-type matrix, before any verb runs */
    g_count    = 0;
    g_building = true;
    int n = 0;
    const q_op_t* ops = q_ops_table(&n);
    /* Cap check: g_entries sized for 2 per row.  Static roster, so this is a
     * build-time invariant, asserted for future growth. */
    assert(2 * n <= (int)(sizeof g_entries / sizeof g_entries[0]));
    assert(n <= (int)(sizeof g_row_ent / sizeof g_row_ent[0]));
    idx_reset();
    g_ops_base = ops;
    g_ops_n    = n;
    for (int i = 0; i < n; i++) g_row_fam[i] = (uint8_t)q_ops_family_of(ops[i].family);
    /* internal (spelling-less) specials — ONE build loop over SPECIALS[]; the
     * failed-build error path is written once (RAY_FN_Q_LOWER stamped here). */
    for (int s = 0; s < SPEC_N; s++) {
        const q_special_t* sp = &SPECIALS[s];
        uint8_t attrs = (uint8_t)(sp->flags | RAY_FN_Q_LOWER);
        ray_t* v;
        switch ((enum spec_kind)sp->kind) {
        case SK_UNARY:  v = ray_fn_unary (sp->wire, attrs, (ray_unary_fn)sp->fn);  break;
        case SK_BINARY: v = ray_fn_binary(sp->wire, attrs, (ray_binary_fn)sp->fn); break;
        default:        v = ray_fn_vary  (sp->wire, attrs, (ray_vary_fn)sp->fn);   break;
        }
        if (!v || RAY_IS_ERR(v)) {
            g_building = false; q_registry_destroy(); return RAY_ERR_DOMAIN;
        }
        g_specials[s] = v;
    }
    for (int a = 0; a < 6; a++) {
        ray_t* v = q_eval_apply_iter_new(a);
        if (!v || RAY_IS_ERR(v)) {
            if (v) ray_release(v);
            g_building = false; q_registry_destroy(); return RAY_ERR_DOMAIN;
        }
        g_iters[a] = v;
    }
    for (int i = 0; i < n; i++) {
        const q_op_t* op = &ops[i];
        int64_t sid = ray_sym_intern(op->name, strlen(op->name));
        /* every manifest name gets a slot — reserved-ness by sym id, even for
         * rows whose value q.q supplies later (`any`/`all`) */
        sym_slot(sid, 1)->row = op;
        if (add_entry(op, Q_MONADIC, &op->mon, sid)  != RAY_OK) {
            g_building = false; q_registry_destroy(); return RAY_ERR_DOMAIN;
        }
        if (add_entry(op, Q_DYADIC,  &op->dyad, sid) != RAY_OK) {
            g_building = false; q_registry_destroy(); return RAY_ERR_DOMAIN;
        }
    }
    for (int i = 0; i < n; i++) {
        if (add_comp(&ops[i], Q_MONADIC, &ops[i].mon) != RAY_OK ||
            add_comp(&ops[i], Q_DYADIC, &ops[i].dyad) != RAY_OK) {
            g_building = false; q_registry_destroy(); return RAY_ERR_DOMAIN;
        }
    }
    for (int i = 0; i < n; i++) {
        if (add_late_alias(&ops[i], Q_MONADIC, &ops[i].mon) != RAY_OK ||
            add_late_alias(&ops[i], Q_DYADIC, &ops[i].dyad) != RAY_OK) {
            g_building = false; q_registry_destroy(); return RAY_ERR_DOMAIN;
        }
    }
    for (int i = 0; q_ops_syntax_word(i); i++)
        reserve_name(ray_sym_intern(q_ops_syntax_word(i), strlen(q_ops_syntax_word(i))), &SYNTAX_WORD);
    g_dotq = ray_sym_intern(".q", 2);
    /* the paren-literal ctor IS the `enlist` verb's value (ADR: one value, not
     * a spelling-less twin), so the wire codec can read code 41 off its row */
    g_list_ctor = q_registry_row_value(q_ops_find("enlist", 6), Q_MONADIC);
    if (!g_list_ctor) { g_building = false; q_registry_destroy(); return RAY_ERR_DOMAIN; }
    g_building = false;
    g_inited   = true;
    ray_serde_set_fn_hooks(serde_fn_writer, serde_fn_reader);
    return RAY_OK;
}

bool q_registry_ready(void) {
    return g_inited;
}

/* Install the QK_QSRC cells from the loaded q.q definitions (contract in q_registry.h): the value is a SNAPSHOT of
 * the `.q.<target>` env binding — a `.q` builtin entry is a binding no write may change. */
static ray_err_t bind_qsrc_one(const q_op_t* op, q_valence_t valence,
                               const q_recipe_t* r) {
    if (r->kind != QK_QSRC) return RAY_OK;
    char full[64];
    size_t tl = strlen(r->target);
    if (tl + 3 >= sizeof full) return RAY_ERR_DOMAIN;
    memcpy(full, ".q.", 3);
    memcpy(full + 3, r->target, tl);
    ray_t* val = q_env_get(ray_sym_intern(full, tl + 3));     /* borrowed */
    if (!val || RAY_IS_ERR(val)) return RAY_ERR_DOMAIN;       /* q.q drift bug */
    ray_retain(val);
    return add_structure(op, valence, r, val);
}

ray_err_t q_registry_bind_qsrc(void) {
    if (!g_inited) return RAY_ERR_DOMAIN;
    int n = 0;
    const q_op_t* ops = q_ops_table(&n);
    for (int i = 0; i < n; i++) {
        /* idempotent per runtime: a cell already present was bound earlier */
        if (ops[i].mon.kind == QK_QSRC &&
            !q_registry_lookup_name(ops[i].name, strlen(ops[i].name), Q_MONADIC) &&
            bind_qsrc_one(&ops[i], Q_MONADIC, &ops[i].mon) != RAY_OK)
            return RAY_ERR_DOMAIN;
        if (ops[i].dyad.kind == QK_QSRC &&
            !q_registry_lookup_name(ops[i].name, strlen(ops[i].name), Q_DYADIC) &&
            bind_qsrc_one(&ops[i], Q_DYADIC, &ops[i].dyad) != RAY_OK)
            return RAY_ERR_DOMAIN;
    }
    return RAY_OK;
}

/* MARKER-FREE `.q` roster: the stored namespace dict minus its ` -> ::
 * entry, so callers never re-derive "is this the marker" per key. */
ray_t* q_registry_qsrc_ns(void) {
    ray_t* v = q_env_ns_view(ray_sym_intern(".q", 2));    /* owned stored dict */
    if (!v || RAY_IS_ERR(v) || v->type != RAY_DICT) return NULL;
    ray_t* marker = ray_sym(ray_sym_intern("", 0));
    if (!marker || RAY_IS_ERR(marker)) { ray_release(v); return NULL; }
    ray_t* d = ray_dict_remove(v, marker);                /* consumes v */
    ray_release(marker);
    return (d && !RAY_IS_ERR(d)) ? d : NULL;
}

ray_t* q_registry_lookup(int64_t sym_id, q_valence_t valence) {
    return q_registry_lookup_row(sym_id, valence, NULL);
}

ray_t* q_registry_lookup_name(const char* s, size_t n, q_valence_t valence) {
    return q_registry_lookup(ray_sym_intern(s, n), valence);
}

ray_t* q_registry_lookup_row(int64_t sym_id, q_valence_t valence,
                             const q_op_t** row_out) {
    if (row_out) *row_out = NULL;
    if (valence != Q_MONADIC && valence != Q_DYADIC) return NULL;
    sym_slot_t* s = sym_slot(sym_id, 0);
    if (!s || s->ent[valence] < 0) return NULL;
    entry_t* e = &g_entries[s->ent[valence]];
    /* an alias name dispatches on the row it aliases, so `not x` and `~:x` take
     * one path — the recipe shape (mon.atomic) and family live only there */
    if (row_out) *row_out = e->alias_of ? e->alias_of : e->row;
    return e->value;   /* borrowed */
}

int q_registry_is_reserved(int64_t sym_id) {
    return sym_slot(sym_id, 0) != NULL;
}

int q_registry_is_syntax_word(int64_t sym_id) {
    sym_slot_t* s = sym_slot(sym_id, 0);
    return s && s->row == &SYNTAX_WORD;
}

void q_registry_seal(void) {
    ray_t* ns = q_registry_qsrc_ns();
    ray_t* k = ns ? ray_dict_keys(ns) : NULL;
    for (int64_t i = 0; k && i < q_count(k); i++)
        reserve_name(ray_read_sym(ray_data(k), i, RAY_SYM, k->attrs), &DOTQ_BUILTIN);
    if (ns) ray_release(ns);
    g_sealed = true;
}

ray_t* q_registry_keyword(int64_t sym_id) {
    ray_t* v = q_registry_lookup(sym_id, Q_MONADIC);
    if (!v) v = q_registry_lookup(sym_id, Q_DYADIC);
    sym_slot_t* s = sym_slot(sym_id, 0);
    if (v || (s && s->row == &SYNTAX_WORD) || sym_id == q_env_marker_sym()) return v;
    return q_env_ns_member(g_dotq, sym_id);
}

ray_t* q_registry_dotq_ext(int64_t sym_id) {
    if (!g_sealed || sym_slot(sym_id, 0) || sym_id == q_env_marker_sym()) return NULL;
    return q_env_ns_member(g_dotq, sym_id);
}

ray_t* q_registry_dotq(void) { return q_env_peek(g_dotq); }

bool q_registry_sealed(void) { return g_sealed; }

int q_registry_locked(int64_t sym_id) {
    return g_sealed && q_registry_is_reserved(sym_id);
}

int q_registry_is_infix(const char* s, size_t n) {
    if (q_ops_find(s, (int)n)) return q_lex_is_kw_infix(s, (int)n);
    ray_t* v = q_env_ns_probe(g_dotq, s, n);
    return v && q_eval_apply_rank(v) >= 2;
}

ray_t* q_registry_row_value(const q_op_t* row, q_valence_t valence) {
    entry_t* e = row_entry(row, valence);
    return e ? e->value : NULL;   /* borrowed */
}

ray_t* q_registry_row_kernel(const q_op_t* row) {
    entry_t* e = row_entry(row, Q_MONADIC);
    return !e ? NULL : e->kernel ? e->kernel : e->value;   /* borrowed */
}

ray_t* q_registry_row_kernel_at(const q_op_t* row, q_valence_t valence) {
    entry_t* e = row_entry(row, valence);
    return e ? e->kernel : NULL;   /* borrowed */
}

ray_t* q_registry_intern_carrier(ray_t* fresh, int k, ray_t* head) {
    if (k != Q_EVAL_CAR_COMP && k != Q_EVAL_CAR_PROJ && k != Q_EVAL_CAR_DERIV) return NULL;
    for (int i = 0; i < g_car_n[k]; i++) {
        const car_ent_t* c = &g_car[k][i];
        if ((!c->head || c->head == head) && q_match_rec(c->value, fresh)) return c->value;
    }
    return NULL;
}

/* One env kernel shared by two manifest rows (`count` and monadic `#`) has no
 * EXACT row, but interchangeable spellings of one kdb primitive agree on the
 * code — and the code is all the caller wanted.  Disagreement stays -1. */
static int kdb_op_by_alias(const ray_t* value, q_valence_t valence) {
    int n = 0, code = -1;
    const q_op_t* ops = q_ops_table(&n);
    for (int i = 0; i < n; i++) {
        if (q_registry_row_value(&ops[i], valence) != value) continue;
        int c = q_ops_kdb_op(&ops[i]);
        if (c < 0 || (code >= 0 && c != code)) return -1;
        code = c;
    }
    return code;
}

int q_registry_kdb_op_of(const ray_t* value, q_valence_t* valence_out) {
    if (!value) return -1;
    /* Probe the arity the ray type implies first, then the other one: a VARY
     * value carries no arity (the `enlist` ctor and the overloaded glyphs are
     * all ray_fn_vary), so the MANIFEST cell that holds the value is what says
     * which primitive class it is — not the C signature it was built with. */
    q_valence_t first = value->type == RAY_UNARY ? Q_MONADIC : Q_DYADIC;
    q_valence_t other = first == Q_MONADIC ? Q_DYADIC : Q_MONADIC;
    const q_op_t* row = q_registry_row_of(value, first);
    if (!row) { row = q_registry_row_of(value, other); first = other; }
    if (!row) {
        int code = kdb_op_by_alias(value, Q_MONADIC);
        first = Q_MONADIC;
        if (code < 0) { code = kdb_op_by_alias(value, Q_DYADIC); first = Q_DYADIC; }
        if (code >= 0 && valence_out) *valence_out = first;
        return code;
    }
    if (valence_out) *valence_out = first;
    return q_ops_kdb_op(row);
}

ray_t* q_registry_kdb_op_value(int code, q_valence_t valence) {
    const entry_t* e = code_entry(code, valence);
    return e ? e->value : NULL;
}

/* Exact for unique values; NULL when several rows alias one env object at
 * this valence (see q_registry.h) — the verdict was settled at idx_add_entry. */
const q_op_t* q_registry_row_of(const ray_t* value, q_valence_t valence) {
    val_slot_t* s = val_slot(value, valence, 0);
    return s ? s->row : NULL;
}

q_family_t q_registry_family(const q_op_t* row) {
    uintptr_t p = (uintptr_t)row, b = (uintptr_t)g_ops_base, off = p - b;
    if (!row || !g_ops_base || p < b || off >= (uintptr_t)g_ops_n * sizeof *row || off % sizeof *row)
        return Q_FAM_UNSET;
    return (q_family_t)g_row_fam[off / sizeof *row];
}

const q_op_t* q_registry_operand_row(const ray_t* value) {
    const q_op_t* row = q_registry_row_of(value, Q_DYADIC);
    return row ? row : q_registry_row_of(value, Q_MONADIC);
}

bool q_registry_provenance(const ray_t* value, q_provenance_t* out) {
    /* A wrapper value is unique to its primitive: rows sharing a kdb code share
     * it, and the first-registered (the glyph) names it.  Pass-through/rename values ARE the shared env builtin
     * object, and several q spellings can alias one env object (e.g. `#`-monadic
     * and `count` both embed env `count`; `-`-monadic and `neg` both embed env
     * `neg`).  For those, pointer identity alone cannot recover THE q spelling —
     * an inherent limitation of the reuse-the-env-object design.  So: prefer the
     * first WRAPPER entry; for an aliased pass-through, return
     * the first-registered spelling (2b's formatter disambiguates aliased
     * pass-throughs from the parse-site glyph, not from this value-keyed API).
     * QK_ALIAS entries are skipped outright: they are a second NAME for a value
     * whose provenance belongs to the row they alias. */
    int first = -1;
    for (int i = 0; i < g_count; i++) {
        if (g_entries[i].value != value || g_entries[i].alias_of) continue;
        if (g_entries[i].is_wrapper) { first = i; break; }   /* unique — exact */
        if (first < 0) first = i;                            /* remember first */
    }
    if (first < 0) return false;
    if (out) {
        out->spelling   = g_entries[first].spelling;
        out->valence    = g_entries[first].valence;
        out->lower_name = g_entries[first].lower_name;
        out->is_wrapper = g_entries[first].is_wrapper;
    }
    return true;
}

/* Idempotent; also serves as partial-cleanup on a failed init (guards on
 * g_count, not g_inited, so a half-built table is fully released). */
void q_registry_destroy(void) {
    ray_serde_set_fn_hooks(NULL, NULL);   /* hooks read g_entries — detach first */
    g_list_ctor = NULL;                   /* borrowed from an entry released below */
    for (int i = 0; i < g_count; i++) {
        if (g_entries[i].value) ray_release(g_entries[i].value);
        if (g_entries[i].kernel) ray_release(g_entries[i].kernel);
    }
    for (int s = 0; s < SPEC_N; s++)
        if (g_specials[s]) { ray_release(g_specials[s]); g_specials[s] = NULL; }
    for (int a = 0; a < 6; a++)
        if (g_iters[a]) { ray_release(g_iters[a]); g_iters[a] = NULL; }
    g_count  = 0;
    g_inited = false;
    g_sealed = false;
    idx_reset();   /* cached sym ids die with the runtime's sym table */
}
