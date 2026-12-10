// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* ops/q_dotq.c — the .Q introspection surface: .Q.ty / .Q.qt / .Q.S / .Q.s2
 * (via the .Q.c.* C seam) and .Q.ops (the whole verb surface as a read-only
 * table: the C manifest unioned with the q-source stdlib).
 * Evicted from q_builtins.c; the type-letter kernel (q_ty_char) stays there. */
#include "qlang/q_count.h"
#include "qlang/q_builtins.h"   /* q_ty_char + this file's decls */
#include "qlang/base/q_err.h"
#include "qlang/q_ops.h"        /* q_ops_table — the .Q.ops source */
#include "qlang/base/q_type.h"       /* q_type_is_keyed — .Q.qt keyed arm */
#include "qlang/q_fmt.h"        /* .Q.S / .Q.s2 — the q console display lines */
#include "qlang/io/q_io.h"      /* q_io_module_path — .Q.c.rp */
#include "qlang/q_prim.h"       /* q_str_text_bytes */
#include "qlang/eval/q_eval.h"  /* q_eval_apply_rank — .Q.ops q-side valence */
#include "qlang/q_registry.h"   /* q_registry_qsrc_ns — the `.q` roster */
#include "qlang/io/q_splay.h"   /* q_splay_zblocks/_asks — .Q.c.zblocks, .Q.c.asks */
#include "table/dict.h"         /* ray_dict_find_sym — the `.q` roster probe */
#include "mem/heap.h"           /* ray_tl_heap / BSIZEOF — .Q.gc pool bytes */
#include "table/sym.h"
#include <string.h>
#include <stdlib.h>

/* (.Q.ty x) — q_ty_char's letter as a char ATOM, so `.Q.ty each` packs to one char vector ("jc JC" in the doc's own
 * example). */
ray_t* q_dotq_ty_fn(ray_t* x) {
    return ray_char((uint8_t)q_ty_char(x));
}

/* (.Q.qt x) — is-table predicate (ref/dotq.md `qt`): 1b if x is a table
 * (simple OR keyed), else 0b. */
ray_t* q_dotq_qt_fn(ray_t* x) {
    return ray_bool(x && (x->type == RAY_TABLE || q_type_is_keyed(x)));
}

/* (.Q.c.rp x) — text x with its leading `::` resolved beside the loading module; any other text is itself (.Q.rp) */
static ray_t* dotq_rp(ray_t* x, ray_t* (*beside)(const char*, size_t)) {
    const char* p; int64_t n;
    if (!q_str_text_bytes(x, &p, &n)) return q_err(QE_TYPE);
    ray_t* r = beside(p, (size_t)n);
    if (!r) ray_retain(x);
    return r ? q_str_charv_out(r) : x;
}

ray_t* q_dotq_rp_fn(ray_t* x) { return dotq_rp(x, q_io_module_path); }

/* (.Q.c.beside x) — .Q.c.rp with a plain script standing in when no module loads: a dotted `use` name's start */
ray_t* q_dotq_beside_fn(ray_t* x) { return dotq_rp(x, q_io_loading_path); }

/* (.Q.c.module f) — f (a file symbol's text as a symbol, ` for none) is the module being loaded; the previous one */
ray_t* q_dotq_module_fn(ray_t* x) {
    if (!x || x->type != -RAY_SYM) return q_err(QE_TYPE);
    int64_t none = ray_sym_intern_runtime("", 0), prev = q_io_module(x->i64 == none ? 0 : x->i64);
    return ray_sym(prev ? prev : none);
}

/* (.Q.c.plat[]) — the tag KX's C modules name a library by: the OS letter l, m or w, then a64 on ARM, else i64 */
ray_t* q_dotq_plat_fn(ray_t** args, int64_t nargs) {
    (void)args; (void)nargs;
#if defined(__APPLE__)
    const char os = 'm';
#elif defined(_WIN32) || defined(RAY_OS_WINDOWS)
    const char os = 'w';
#else
    const char os = 'l';
#endif
#if defined(__aarch64__) || defined(__arm64__) || defined(_M_ARM64)
    const char tag[4] = { os, 'a', '6', '4' };
#else
    const char tag[4] = { os, 'i', '6', '4' };
#endif
    return q_str_charv_out(ray_str(tag, 4));
}

/* (.Q.c.mp x) — the module path of file x: x less its `.q`, a folder module's `/init.q` (.Q.m.mp) */
ray_t* q_dotq_mp_fn(ray_t* x) {
    const char* p; int64_t n;
    if (!q_str_text_bytes(x, &p, &n)) return q_err(QE_TYPE);
    return q_str_charv_out(ray_str(p, q_io_module_stem(p, (size_t)n)));
}

/* (.Q.s x) — x as the classic console prints it, `\c`-clipped and line-terminated (ref/dotq.md `.Q.s`), whatever the
 * display mode: the returned string is data.  The lines of `.Q.S[(."\\c")-2 1;0]` joined, kept in C because
 * a q lambda cannot take the elided hole `(value(1;))2` without projecting. */
ray_t* q_dotq_s_fn(ray_t* x) {
    if (q_fmt_shows_nothing(x)) return ray_charv("", 0);
    return q_fmt_display_charv(x, 0);
}

/* (.Q.c.S[(rows;cols);x]) — x's classic console lines within the bounds, whatever the display mode: `.Q.S` without
 * its start row (KX wp/permissions .h.jx).  The returned strings are data. */
ray_t* q_dotq_S_fn(ray_t** args, int64_t nargs) {
    if (nargs != 2) return q_err(QE_RANK);
    ray_t* b = args[0];
    if (!q_type_is_int_vec(b)) return q_err(QE_TYPE);
    if (q_count(b) != 2) return q_err(QE_LENGTH);
    int64_t rc[2];
    for (int64_t i = 0; i < 2; i++) rc[i] = q_type_vec_is_null(b, i) ? NULL_I64 : q_type_ivec_get(b, i);
    return q_fmt_lines(args[1], rc[0], rc[1]);
}

/* (.Q.c.cells v) — a vector's elements as the strings its table cells show (.Q.s2 of a simple vector). */
ray_t* q_dotq_cells_fn(ray_t* x) {
    if (!x || !ray_is_vec(x) || x->type == RAY_LIST) return q_err(QE_TYPE);
    return q_fmt_cells(x);
}

/* ---- .Q.ops — the whole verb surface as a read-only introspection table ----
 * (.Q.ops[]) materializes the roster fresh each call, so user code can query it
 * without any path into the immutable registry — mutating the returned table
 * cannot change how verbs resolve.  OWNER RULING 2026-07-14: lives under `.Q`
 * (peachq extension beside .Q.qt/.Q.qp; kdb has no .Q.ops).
 * The surface has TWO homes and this is their UNION (`impl` says which):
 *   `c  a Q_OPS[] row (src/qlang/q_ops.c) carrying a C build recipe;
 *   `q  the definition is q source in q.q.  A prefix keyword defined there gets
 *       no manifest row unless its purity is non-default — the bare name
 *       resolves through `.q` — so they are gathered from that namespace,
 *       as are the QK_QSRC rows (a lexer row over a q.q body).
 * Columns: name lexclass monadic dyadic deterministic sideeffect family impl.
 * `monadic`/`dyadic` for an `impl`q` row is the RANK of the value that actually
 * runs (0b/0b when it has no fixed rank); for an `impl`c` row it is "the
 * manifest gives a recipe at that slot" — for the VARY prefix keywords
 * (ej/aj/wj...) that means "resolvable in prefix position", not arity 1.
 * `deterministic`/`sideeffect`/`family` are manifest data: an `impl`q` row with
 * no manifest row of its own carries 1b/0b, audited pure by the roster in
 * .qopsTest, and a NULL family — `none is an operative lift-law value (exception-catalogue membership),
 * so family is inapplicable here, not unclassified.
 * The x argument (`.Q.ops[]` passes `::`) is ignored. */
static const char* dotq_lexclass_name(q_lex_class c, int64_t nm) {
    ray_t* s = c == QLEX_KW ? ray_sym_str(nm) : NULL;
    int infix = s && q_registry_is_infix(ray_str_ptr(s), ray_str_len(s));
    if (s) ray_release(s);
    switch (c) {
    case QLEX_GLYPH:  return "glyph";
    case QLEX_KW:     return infix ? "kw_infix" : "kw_prefix";
    case QLEX_ADVERB: return "adverb";
    }
    return "unknown";
}

#define DOTQ_OPS_NCOLS 8

static void dotq_ops_row(ray_t** c, int* ok, int64_t nm, const char* lex,
                         uint8_t mon, uint8_t dya, uint8_t det, uint8_t eff,
                         const char* fam, const char* impl) {
    if (!*ok) return;
    int64_t lexi = ray_sym_intern(lex, strlen(lex));
    int64_t fami = ray_sym_intern(fam, strlen(fam));
    int64_t impi = ray_sym_intern(impl, strlen(impl));
    const void* cell[DOTQ_OPS_NCOLS] =
        { &nm, &lexi, &mon, &dya, &det, &eff, &fami, &impi };
    for (int i = 0; i < DOTQ_OPS_NCOLS; i++) {
        c[i] = ray_vec_append(c[i], cell[i]);
        if (!c[i] || RAY_IS_ERR(c[i])) { *ok = 0; return; }
    }
}

ray_t* q_dotq_ops_fn(ray_t** args, int64_t nargs) {
    (void)args; (void)nargs;                   /* `.Q.ops[]` / `.Q.ops x` — arg ignored */
    int n = 0;
    const q_op_t* ops = q_ops_table(&n);
    ray_t* ns   = q_registry_qsrc_ns();            /* owned, marker-free */
    ray_t* nsk  = ns ? ray_dict_keys(ns) : NULL;   /* borrowed */
    ray_t* nsv  = ns ? ray_dict_vals(ns) : NULL;   /* borrowed */
    int64_t nsn = nsk ? q_count(nsk) : 0;
    int64_t cap = n + nsn > 0 ? n + nsn : 1;
    ray_t* c[DOTQ_OPS_NCOLS];
    for (int i = 0; i < DOTQ_OPS_NCOLS; i++)
        c[i] = (i == 2 || i == 3 || i == 4 || i == 5) ? ray_vec_new(RAY_BOOL, cap)
                                                      : ray_sym_vec_new(RAY_SYM_W64, cap);
    uint8_t* taken = calloc(nsn > 0 ? (size_t)nsn : 1, 1);
    int ok = taken != NULL;
    for (int i = 0; i < DOTQ_OPS_NCOLS; i++)
        if (!c[i] || RAY_IS_ERR(c[i])) ok = 0;
    for (int i = 0; i < n && ok; i++) {
        int64_t nm = ray_sym_intern(ops[i].name, strlen(ops[i].name));
        uint8_t bm = ops[i].mon.kind  != QK_NONE;
        uint8_t bd = ops[i].dyad.kind != QK_NONE;
        /* a row is q-implemented only when NO slot carries a C recipe */
        int has_c = (ops[i].mon.kind  != QK_NONE && ops[i].mon.kind  != QK_QSRC) ||
                    (ops[i].dyad.kind != QK_NONE && ops[i].dyad.kind != QK_QSRC);
        int64_t qi = ray_dict_find_sym(ns, nm);
        if (qi >= 0) taken[qi] = 1;
        if (qi >= 0 && !has_c) {
            int64_t r = q_eval_apply_rank(ray_list_get(nsv, qi));
            bm = r == 1;
            bd = r == 2;
        }
        /* an alias row shares the family of the verb it names, but declares its own purity */
        const q_op_t* md = q_ops_alias_target(&ops[i]);
        if (!md) md = &ops[i];
        dotq_ops_row(c, &ok, nm, dotq_lexclass_name(ops[i].lex, nm), bm, bd,
                     ops[i].deterministic != 0, ops[i].sideeffect != 0,
                     md->family, qi >= 0 && !has_c ? "q" : "c");
    }
    for (int64_t j = 0; j < nsn && ok; j++) {
        if (taken[j]) continue;
        int64_t nm = ray_read_sym(ray_data(nsk), j, RAY_SYM, nsk->attrs);
        int64_t r = q_eval_apply_rank(ray_list_get(nsv, j));
        dotq_ops_row(c, &ok, nm, dotq_lexclass_name(QLEX_KW, nm), r == 1, r == 2, 1, 0, "", "q");
    }
    free(taken);
    if (ns) ray_release(ns);
    if (!ok) {
        for (int i = 0; i < DOTQ_OPS_NCOLS; i++)
            if (c[i] && !RAY_IS_ERR(c[i])) ray_release(c[i]);
        return q_err(QE_WSFULL);
    }
    static const char* colnames[DOTQ_OPS_NCOLS] =
        { "name", "lexclass", "monadic", "dyadic", "deterministic", "sideeffect",
          "family", "impl" };
    ray_t* t = ray_table_new(DOTQ_OPS_NCOLS);
    for (int i = 0; i < DOTQ_OPS_NCOLS; i++) {
        if (!RAY_IS_ERR(t))               /* stop adding once errored... */
            t = ray_table_add_col(t, ray_sym_intern(colnames[i], strlen(colnames[i])), c[i]);
        ray_release(c[i]);                /* ...but always drop our ref (add_col retains) */
    }
    return t;
}

/* (.Q.c.zblocks[]) — cumulative compressed blocks inflated (internal witness:
 * the splay-lazy suites assert per-gather deltas). */
ray_t* q_dotq_zblocks_fn(ray_t** args, int64_t nargs) {
    (void)args; (void)nargs;
    return ray_i64(q_splay_zblocks());
}

/* (.Q.c.asks[]) — how often a value was tested for being a deferred table (internal witness: zero over plain lists) */
ray_t* q_dotq_asks_fn(ray_t** args, int64_t nargs) {
    (void)args; (void)nargs;
    return ray_i64(q_splay_asks());
}

/* (.Q.gc[]) — run garbage collection, return the bytes of heap handed back to
 * the OS (ref/dotq.md#gc-garbage-collect; its own example returns 0 when
 * nothing was).  The figure is the caller-heap pool-map delta across
 * ray_heap_gc(): its pass 4 munmaps empty oversized pools — the only phase
 * that shrinks the map (pass 5's madvise keeps it), so this is rough-but-
 * honest.  Only ray_tl_heap is walked: reading other registry heaps' pool
 * tables here would race their owners, and gc only reclaims worker-heap pools
 * when workers are idle anyway — an undercount, never a fabrication. */
static int64_t dotq_pool_bytes(void) {
    ray_heap_t* h = ray_tl_heap;
    int64_t total = 0;
    for (uint32_t p = 0; h && p < h->pool_count; p++)
        total += (int64_t)BSIZEOF(h->pools[p].pool_order);
    return total;
}

ray_t* q_dotq_gc_fn(ray_t** args, int64_t nargs) {
    (void)args; (void)nargs;
    int64_t before = dotq_pool_bytes();
    ray_heap_gc();
    int64_t freed = before - dotq_pool_bytes();
    return ray_i64(freed > 0 ? freed : 0);
}
