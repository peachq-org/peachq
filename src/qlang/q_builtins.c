/* q_builtins — register q's own builtins into q's env (q_env).  Rayfall's env
 * is a bootstrap-only kernel catalogue: capture_base and the registry snapshot
 * it here, then q never consults it. */
#define _POSIX_C_SOURCE 200809L
#include "qlang/q_count.h"
#include "qlang/io/q_io.h"      /* q_io_member_fn — .Q.c.member */
#include "qlang/q_builtins.h"
#include "qlang/base/q_err.h"
#include "qlang/eval/q_eval.h" /* q_eval_value_wrap / the carrier predicates */
#include "qlang/eval/q_dbg.h"  /* .Q.c.trp/.Q.c.sbt/.Q.c.bt bodies (basics/debug.md) */
#include "qlang/parse/q_parse.h"
#include "qlang/net/q_http_client.h" /* .Q.c.hg / .Q.c.hp — outbound HTTP client */
#include "qlang/net/q_http.h"        /* .Q.c.rd — the hardened docroot read */
#include "qlang/net/q_wire.h"        /* q_wire_keyword_lambda — a keyword with no wire code is 100h */
#define Q_OPS_ENV_GRANDFATHER /* base-kernel snapshots (capture_base) read the bootstrap catalogue */
#include "qlang/q_registry_internal.h" /* q_registry_init (shared; brings q_registry.h) */
#include "qlang/q_env.h"      /* q_env_bind — q's own name surface */
#include "qlang/ops/q_sys.h"      /* q_system_fn — the q-owned `system` verb */
#include "qlang/q_console.h"  /* q_console_show — show's display sink */
#include "qlang/q_ctx.h"      /* q_ctx_ld_fn — .Q.c.ld, the load's grouping */
#include "qlang/base/q_type.h"     /* q_type_char / q_type_mapped_type — the type-axis home */
#include "qlang/io/q_provider.h"     /* provider carriers: 98h, count via provider */
#include "qlang/io/q_splay.h"        /* q_splay_part_fn — .Q.c.part */
#include "ops/ops.h"                 /* ray_is_lazy / ray_lazy_materialize */
#include "lang/env.h"       /* ray_fn_unary; ray_env_get = bootstrap catalogue reads */
#include "lang/eval.h"      /* RAY_FN_NONE */
#include "table/sym.h"      /* ray_sym_vec_cell */
#include <rayforce.h>
#include <assert.h>
#include <stdlib.h>
#include <string.h>

/* q_parse needs a NUL-terminated C string; a RAY_STR atom's bytes are not guaranteed terminated. */
static ray_t* on_text(ray_t* x, ray_t* (*f)(const char*, int64_t)) {
    const char* sp; int64_t sn;
    if (!q_str_text_bytes(x, &sp, &sn)) return q_err(QE_TYPE);
    if (!sp) return q_err(QE_DOMAIN);
    char* src = malloc((size_t)sn + 1);
    if (!src) return q_err(QE_WSFULL);
    memcpy(src, sp, (size_t)sn);
    src[sn] = '\0';
    ray_t* r = f(src, sn);
    free(src);
    return r;
}

/* a failure hands the debugger its text and die token: `[2] text` + `(.q.parse)` frames (basics/debug.md §Trap) */
static ray_t* parse_src(const char* src, int64_t n) {
    ray_t* pos = NULL;
    ray_t* ast = q_parse_at(src, &pos);
    if (!ast) ast = q_err(QE_PARSE);
    /* handed out as DATA: empty statements become () (kdb parse ";") */
    if (!RAY_IS_ERR(ast)) q_ast_fill_empty_stmts(ast);
    else q_dbg_parse_fail(ast, src, n, pos);
    if (pos) ray_release(pos);
    return ast;
}

/* (parse str) — overrides rayfall's lisp parse.  Exported (q_builtins.h) so the `-5!` alias single-homes here. */
ray_t* q_parse_builtin_fn(ray_t* x) { return on_text(x, parse_src); }

ray_t* q_tokens_fn(ray_t* x) { return on_text(x, q_parse_tokens); }


/* (show x) — print x's q console display as a SIDE EFFECT (written through the
 * q console sink), then return generic null.  Overrides rayfall's `show`, which
 * uses the rayfall formatter (`[1 2 3]`) rather than q_fmt.  qdoc/repl print
 * nothing for the null result, so the row shows only the display. */
static ray_t* show_fn(ray_t* x) {
    if (q_console_show(x)) return q_err(QE_WSFULL);
    ray_retain(RAY_NULL_OBJ);
    return RAY_NULL_OBJ;
}

static ray_t* id_table(ray_t* x) {
    int64_t nc = ray_table_ncols(x);
    ray_t* out = ray_table_new(nc);
    int64_t stack[64];
    int64_t* used = (nc <= 64) ? stack : (int64_t*)malloc((size_t)nc * sizeof(int64_t));
    if (!used) { ray_release(out); return q_err(QE_WSFULL); }
    for (int64_t c = 0; c < nc; c++) {
        int64_t nm = q_registry_name_sanitize(ray_table_col_name(x, c));
        nm = q_name_dedup(nm, used, c, 1);
        used[c] = nm;
        out = ray_table_add_col(out, nm, ray_table_get_col_idx(x, c));
        if (!out || RAY_IS_ERR(out)) break;
    }
    if (used != stack) free(used);
    return out;
}

static ray_t* id_dict(ray_t* x) {
    ray_t* k = ray_dict_keys(x);
    ray_t* v = ray_dict_vals(x);
    if (!k || k->type != RAY_SYM)
        return q_err(QE_TYPE);
    int64_t n = q_count(k);
    ray_t* nk = ray_sym_vec_new(RAY_SYM_W64, n);
    int64_t stack[64];
    int64_t* used = (n <= 64) ? stack : (int64_t*)malloc((size_t)n * sizeof(int64_t));
    if (!used) { ray_release(nk); return q_err(QE_WSFULL); }
    for (int64_t i = 0; i < n; i++) {
        ray_t* ks = ray_sym_vec_cell(k, i);
        int64_t id = ray_sym_intern_runtime(ray_str_ptr(ks), ray_str_len(ks));
        id = q_registry_name_sanitize(id);
        id = q_name_dedup(id, used, i, 1);
        used[i] = id;
        nk = ray_vec_append(nk, &id);
        if (!nk || RAY_IS_ERR(nk)) break;
    }
    if (used != stack) free(used);
    if (!nk || RAY_IS_ERR(nk)) return nk ? nk : q_err(QE_OOM);
    ray_retain(v);
    return ray_dict_new(nk, v);   /* consumes nk, retained v */
}

static ray_t* id_fn(ray_t* x) {
    if (!x) return q_err(QE_TYPE);
    if (x->type == -RAY_SYM) return ray_sym(q_registry_name_sanitize(x->i64));
    if (x->type == RAY_TABLE) return id_table(x);
    if (x->type == RAY_DICT)  return id_dict(x);
    return q_err(QE_TYPE);
}

/* ---- function-value introspection (stage 2): type / count / value ------- */

static ray_unary_fn g_base_type  = NULL;
static ray_unary_fn g_base_count = NULL;

/* q `type` as the kdb short: FUNCTION values report 100h lambda (a keyword with no wire code too) / 101h unary
 * primitive (incl. the generic null) / 102h binary+overload primitive / 103h
 * iterator / 104h projection / 106+adv derived; every other value's internal tag ALREADY IS its kdb type
 * number (long 7, sym 11, list 0, table 98, dict 99), atoms stored NEGATIVE.
 * A native -RAY_STR string reports -10h (char ATOM) vs kdb's 10h char VECTOR —
 * a recorded string-model divergence (ARCHITECTURE.md).  Carrier classification
 * is the apply module's to answer, which is why this cannot sit in base/. */
static int8_t type_of(ray_t* x) {
    if (Q_IS_GENERIC_NULL(x)) return 101;
    switch (q_eval_apply_carrier_kind(x)) {
    case Q_EVAL_CAR_LAMBDA: {                  /* a primitive whose body q.q hosts (`wsum`) is still a primitive */
        q_valence_t val = Q_DYADIC;
        return q_registry_kdb_op_of(x, &val) < 0 ? 100 : val == Q_MONADIC ? 101 : 102;
    }
    case Q_EVAL_CAR_PROJ:   return 104;
    case Q_EVAL_CAR_ITER:   return 103;
    /* ONE type over two internal shapes: kdb spells a `2:`-loaded function and an extension's
     * foreign wrapper alike (basics/datatypes.md:365 — ``type(`f 2:`f,1)`` is 112h). */
    case Q_EVAL_CAR_KFN:
    case Q_EVAL_CAR_FOREIGN: return 112;
    case Q_EVAL_CAR_DERIV: {
        ray_t** c = (ray_t**)ray_data(x);
        int adv = c[2] ? (int)c[2]->i64 : 0;
        return (int8_t)(106 + (adv >= 0 && adv < 6 ? adv : 0));
    }
    case Q_EVAL_CAR_NONE: case Q_EVAL_CAR_COMP: case Q_EVAL_CAR_VIEW: break;
    }
    if (x->type == RAY_LAMBDA) return 100;
    char kw[Q_WIRE_KW_LAMBDA_CAP];
    if (q_wire_keyword_lambda(x, kw, sizeof kw)) return 100;
    if (x->type == RAY_UNARY) return 101;
    if (x->type == RAY_VARY) {
        q_valence_t val = Q_DYADIC;
        return q_registry_kdb_op_of(x, &val) >= 0 && val == Q_MONADIC ? 101 : 102;
    }
    if (x->type == RAY_BINARY) return 102;
    if (q_provider_carrier_is(x))
        return 98;                             /* a bound provider pointer IS a table (its flip is the 99h pair) */
    return x->type;
}

static ray_t* type_fn(ray_t* x) {
    uint8_t mapped = q_type_mapped_type(x);
    if (mapped) return ray_i16(mapped);
    if (x) return ray_i16(type_of(x));
    return g_base_type ? g_base_type(x)      /* base-verb fallback for NULL x */
                       : q_err(QE_TYPE);
}

int q_type_is_fn(ray_t* x) {
    if (!x) return 0;
    int8_t t = type_of(x);
    return t >= 100 && t <= 112;
}

int8_t q_builtins_type_num(ray_t* x) { return x ? type_of(x) : 0; }

/* ---- table introspection (type-output feature) --------------------------- */
/* The tag -> type-char map is q_type_char (q_type.c, the type-axis home). */

static char ty_upper(int8_t tag) {
    char lc = q_type_char(tag);
    return lc ? (char)(lc - 'a' + 'A') : ' ';
}

/* type char of one value, as `.Q.ty` and `meta` both see it: a vector is lower case, an atom upper case, and a
 * general list is its FIRST item's letter upper case when that item is a vector, else blank — never a uniformity
 * scan (ref/meta.md: "only the first item in each column is examined"). -RAY_STR is a char VECTOR, not an atom. */
char q_ty_char(ray_t* x) {
    if (!x) return ' ';
    if (x->type == -RAY_STR) return 'c';
    if (ray_is_vec(x) || x->type == RAY_ENUM) return q_type_char((int8_t)x->type);
    if (ray_is_atom(x)) return ty_upper(x->type);
    ray_t* e0 = x->type == RAY_LIST && q_count(x) ? ((ray_t**)ray_data(x))[0] : NULL;
    if (e0 && e0->type == -RAY_STR) return ty_upper(RAY_STR);
    return e0 && ray_is_vec(e0) ? ty_upper(e0->type) : ' ';
}


/* q `count` as a value: carriers answer through the provider, lazy values stay lazy. */
ray_t* q_count_fn(ray_t* x) {
    if (x && q_provider_carrier_is(x)) return q_provider_carrier_count(x);
    if (ray_is_lazy(x)) return g_base_count(x);              /* stays in the chain */
    int64_t n = q_count(x);
    return n < 0 ? q_err(QE_TYPE) : ray_i64(n);
}

/* q_count's tail: the shapes whose count is not a field read. */
int64_t q_builtins_count_boxed(ray_t* x) {
    if (q_provider_carrier_is(x)) {
        ray_t* c = q_provider_carrier_count(x);
        int64_t n = (c && c->type == -RAY_I64) ? c->i64 : -1;
        ray_release(c);
        return n;
    }
    if (ray_is_lazy(x)) {
        ray_retain(x);                                           /* materialize consumes */
        ray_t* v = ray_lazy_materialize(x);
        int64_t n = q_count(v);
        ray_release(v);
        return n;
    }
    return ray_is_atom(x) ? 1 : -1;
}

/* Capture a base unary's fn pointer AND attrs — a wrapper must be bound with
 * the base flags (count is RAY_FN_AGGR | RAY_FN_LAZY_AWARE; dropping them
 * would de-aggregate count in the planner and force lazy materialization —
 * codex stage-2 finding). */
static void capture_base(const char* name, ray_unary_fn* out, uint8_t* attrs) {
    ray_t* v = ray_env_get(ray_sym_intern(name, strlen(name)));
    if (v && v->type == RAY_UNARY) {
        *out = (ray_unary_fn)(uintptr_t)v->i64;
        if (attrs) *attrs = v->attrs;
    }
}

static void bind_unary(const char* name, ray_unary_fn fn) {
    ray_t* obj = ray_fn_unary(name, RAY_FN_NONE, fn);
    q_env_bind_native(name, obj, 1);
    ray_release(obj);
}

static void bind_vary(const char* name, int rank, ray_vary_fn fn) {
    ray_t* obj = ray_fn_vary(name, RAY_FN_NONE, fn);
    q_env_bind_native(name, obj, rank);
    ray_release(obj);
}

static void bind_value(const char* name, ray_t* val) {
    q_env_bind(ray_sym_intern(name, strlen(name)), val);
    ray_release(val);
}


void q_builtins_register(void) {
    /* q keywords with no rayfall counterpart — q-owned env bindings,
     * snapshotted by the registry as QK_ENV rows. */
    bind_unary("string", q_string_fn);
    bind_unary("upper",  q_upper_fn);
    bind_unary("lower",  q_lower_fn);
    bind_unary("trim",   q_trim_fn);
    bind_unary("ltrim",  q_ltrim_fn);
    bind_unary("rtrim",  q_rtrim_fn);
    bind_vary ("ssr",    3, q_ssr_wrap);
    /* bracket-form joins (feat/q-joins-rebuild): triadic/quaternary prefix
     * keywords resolve through the env (the ssr precedent); implementations
     * in q_registry.c over the engine join machinery. */
    bind_vary ("ej",     3, q_ej_wrap);
    bind_vary ("aj",     3, q_aj_wrap);
    bind_vary ("aj0",    3, q_aj0_wrap);
    bind_vary ("ajf",    3, q_ajf_wrap);
    bind_vary ("ajf0",   3, q_ajf0_wrap);
    bind_vary ("wj",     4, q_wj_wrap);
    bind_vary ("wj1",    4, q_wj1_wrap);
    bind_unary("show",   show_fn);
    /* `system "…"` — q-owned string form; single-homes with the `\`-slash
     * dispatcher (q_sys.c). QK_ENV row in q_ops.c snapshots this binding. */
    bind_unary("system", q_system_fn);
    /* File Text companions (feat/q-file-text): `read0[(f;o)]` bracket calls
     * name-ref through the env (the ssr precedent — same C fn as the registry
     * row). */
    bind_unary("read0",  q_read0_wrap);
    bind_unary("read1",  q_read1_wrap);
    bind_unary("hdel",   q_hdel_wrap);
    /* Table introspection — q-owned, snapshotted by the registry's QK_ENV rows
     * (q_ops.c) so the parser embeds these over the base env `meta`/(absent)
     * `cols`.  Bound BEFORE q_registry_init, like `string`/`show`. */
    bind_unary("meta",   q_meta_fn);
    bind_unary("cols",   q_cols_fn);
    /* Function-value introspection wrappers.  Bound BEFORE q_registry_init so
     * the registry's QK_ENV rows (`#` monadic = count) snapshot the WRAPPED
     * values — one home for the carrier special-cases. */
    uint8_t type_attrs = RAY_FN_NONE, count_attrs = RAY_FN_NONE;
    capture_base("type",  &g_base_type,  &type_attrs);
    capture_base("count", &g_base_count, &count_attrs);
    {
        ray_t* tv = ray_fn_unary("type", type_attrs, type_fn);
        q_env_bind(ray_sym_intern("type", 4), tv);
        ray_release(tv);
        ray_t* cv = ray_fn_unary("count", count_attrs, q_count_fn);
        q_env_bind(ray_sym_intern("count", 5), cv);
        ray_release(cv);
    }
    /* `value` — the one-apply home (eval/q_eval.c).  Env-bound so a bare
     * `value` operand and the manifest row share it. */
    bind_unary("value", q_eval_value_wrap);
    /* `enlist` — q dict arm (1-row table); the `,` monadic QK_ENV snapshot
     * inherits it (bound before q_registry_init, q_eval_value_wrap precedent). */
    bind_vary ("enlist", 0, q_enlist_wrap);
    /* Build q's verb table over the now-populated g_env (ray_lang_init has run).
     * The registry is the authoritative, immutable verb source; it snapshots
     * builtin values and must be torn down via q_runtime_destroy before the
     * runtime.  Fail fast: a missing audited builtin is a bug. */
    assert(q_registry_init() == RAY_OK);
    /* `.q` holds q's named functions (ref/key.md): every keyword's immutable registry value; q.q adds the rest */
    int nops = 0;
    const q_op_t* ops = q_ops_table(&nops);
    for (int i = 0; i < nops; i++) {
        ray_t* v = ops[i].lex != QLEX_KW ? NULL : q_registry_row_value(&ops[i], Q_MONADIC);
        if (!v && ops[i].lex == QLEX_KW) v = q_registry_row_value(&ops[i], Q_DYADIC);
        if (v) q_env_bind(q_env_qualify(ray_sym_intern(".q", 2), ray_sym_intern(ops[i].name, strlen(ops[i].name))), v);
    }
    /* .Q.c.* — the raw C primitives behind the .Q namespace (internal/unstable).
     * dotq.q delegates each public `.Q.<name>` to these (rule 6, loaded next) →
     * dotq.q is the single .Q manifest.  The value keeps its true `.Q.c.<name>`
     * identity, so `.Q.qt` displays <.Q.c.qt> (owner: show the implementation, it's
     * fine).  New C-backed .Q members (queued .Q.hg/.Q.hp) bind HERE, pre-bootstrap. */
    /* .Q.btoa/.Q.sha1 are NOT here: their C home is the `-32!`/`-33!` bang, and
     * dotq.q delegates `.Q.btoa:-32!` / `.Q.sha1:-33!` (the bang is the single
     * home).  .Q.c.atob stays C-bound — it has no bang twin. */
    static const struct { const char* name; ray_unary_fn fn; } dotq_c_unary[] = {
        { ".Q.c.id",   id_fn        }, { ".Q.c.ty",   q_dotq_ty_fn   },
        { ".Q.c.qt",   q_dotq_qt_fn   },
        { ".Q.c.s",    q_dotq_s_fn    }, { ".Q.c.atob", q_dotq_atob_fn },
        { ".Q.c.cells", q_dotq_cells_fn },
        { ".Q.c.hg",   q_dotq_hg_fn   },   /* HTTP GET (ref/dotq.md) */
        { ".Q.c.hap",  q_dotq_hap_fn  },
        { ".Q.c.ld",   q_ctx_ld_fn    },
        { ".Q.c.member", q_io_member_fn }, /* an archive member: .Q.fsn streams it forward */
        /* No public `.Q` twins — producer seams for q.q's asc/xasc/med, not keywords. */
        { ".Q.c.sorted", q_attr_stamp_sorted },
        { ".Q.c.parted", q_attr_stamp_parted },
        { ".Q.c.asc", q_sort_asc_values }, { ".Q.c.desc", q_sort_desc_values },
        { ".Q.c.mid", q_agg_mid }, { ".Q.c.rp", q_dotq_rp_fn }, { ".Q.c.mp", q_dotq_mp_fn },
        { ".Q.c.beside", q_dotq_beside_fn }, { ".Q.c.module", q_dotq_module_fn },
    };
    for (size_t i = 0; i < sizeof dotq_c_unary / sizeof *dotq_c_unary; i++)
        bind_unary(dotq_c_unary[i].name, dotq_c_unary[i].fn);
    bind_vary (".Q.c.ops", 1, q_dotq_ops_fn);   /* niladic .Q.ops[] + unary .Q.ops x */
    bind_vary (".Q.c.S",   2, q_dotq_S_fn);     /* console lines within bounds (wp/permissions .h.jx) */
    bind_vary (".Q.c.gc",  1, q_dotq_gc_fn);    /* garbage collect (ref/dotq.md) */
    bind_vary (".Q.c.zblocks", 1, q_dotq_zblocks_fn); /* inflated-blocks witness (internal) */
    bind_vary (".Q.c.plat", 1, q_dotq_plat_fn);       /* the platform tag of a C module's library (dotq.q .Q.i.modlib) */
    bind_vary (".Q.c.asks", 1, q_dotq_asks_fn);       /* deferred-table tests witness (internal) */
    bind_vary (".Q.c.part", 3, q_splay_part_fn);      /* one partition's columns, mapped (dotq.q .Q.i.part) */
    bind_vary (".Q.c.hp", 3, q_dotq_hp_fn);     /* HTTP POST [url;mime;body] (ref/dotq.md) */
    bind_vary (".Q.c.hmb", 3, q_dotq_hmb_fn);   /* HTTP [url;method;body] -> (header;content) */
    bind_vary (".Q.c.gz", 1, q_dotq_gz_fn);     /* GZip ::/inflate/deflate (ref/dotq.md) */
    bind_vary (".Q.c.trp", 3, q_dbg_trp_fn);    /* trap-at + backtrace (ref/dotq.md) */
    bind_vary (".Q.c.trpd", 3, q_dbg_trpd_fn);  /* trap + backtrace, any rank (ref/dotq.md) */
    bind_unary(".Q.c.sbt", q_dbg_sbt_fn);    /* string backtrace (ref/dotq.md) */
    bind_unary(".Q.c.Ll", q_dbg_ll_fn);      /* the live stack's frame records (SO 76408267) */
    bind_unary(".Q.c.btx", q_dbg_btx_fn);
    bind_vary (".Q.c.bt",  1, q_dbg_bt_fn);     /* dump backtrace (ref/dotq.md) */
    bind_value(".Q.c.res", q_registry_name_keywords());
    /* `.Q.c.rd` — the hardened docroot read h.q's default `.z.ph` serves through.
     * It sits in THIS tier, not under `.h`, because binding an `.h.*` name here
     * would create `.h` ahead of `.q` and reorder `key `` ` ``. */
    bind_unary(".Q.c.rd", q_http_read_doc_fn);
    /* .Q.pn stays UNBOUND (ref/dotq.md): `` `pn in key `.Q `` must be 0b — qStudio's safeCount relies on it. */
    /* .j JSON namespace (.j.j/.j.k/.j.jd) is defined in q — src/qlang/j.q, loaded
     * at q_runtime_create; the C homes are the `-31!`/`-29!` bangs (q_bang.c). */
    /* The `.duckdb.c.*` natives bind at the `\l pq` GATE (q_pq.c), not here:
     * duckdb is a virtual-table provider, and the pre-gate env stays kdb-clean. */
}
