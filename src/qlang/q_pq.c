// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* q_pq — the standard library's C floor, none of it run at q_runtime_create:
 * the `.pq` AUTOLOAD (the first reference to a `.pq` name, read or write, loads
 * `.pq` once — q_env's hook fires it), the library AUTOLOAD (a missing
 * `.<file>…` read runs `\l pq/<file>.q` once), the per-file load record `.pq.load`
 * reads, the `.pq.load_natives` root every
 * native-backed library file opens with (so a file loaded from disk carries its
 * natives as the bundle member does), and the bundle MEMBER door behind
 * `\l pq/<file>.q`.  The load SEQUENCE is q — `.pq.load`; `\l pq`
 * runs `.pq.i.run` over every file.  Every file runs as its own NAMED script through
 * the multiline seam, so the doc store's file column names the file and each
 * header is captured.  The help-db seam is bound at boot, loaded at first help
 * access — by neither event. */
#include "qlang/q_count.h"
#include "qlang/q_pq.h"
#include "qlang/base/q_err.h"  /* q_err_name — the unknown-set 'name */
#include "qlang/ops/q_sys.h"   /* q_sys_load / _load_find — the `\l` loader and its search */
#include "qlang/q_ctx.h"       /* q_ctx_run_src / _named_src / _run_abort — THE script seam */
#include "qlang/q_comment.h"   /* q_comment_drain — the doc records a load left, fired at the first read */
#include "qlang/q_prim.h"      /* q_str_subject_bytes — the set name, a symbol or a string */
#include "qlang/io/q_duckdb.h" /* q_duckdb_register — the .duckdb.c.* natives */
#include "qlang/io/q_conn.h"   /* q_conn_pq_register — the .pq.c.conns native */
#include "qlang/io/q_provider.h" /* q_provider_pq_register — the .pq.c.load native */
#include "qlang/q_console.h"   /* q_console_pq_register — the .pq.c.termsize native */
#include "qlang/q_fmt.h"       /* q_fmt_pq_register — the .pq.c.facts native */
#include "qlang/net/q_tls.h"   /* q_tls_pq_register — the .pq.c.tlsinfo native */
#include "qlang/parse/q_syntax.h" /* q_syntax_pq_register — the .pq.c.syntax native */
#include "qlang/parse/q_outline.h" /* q_outline_pq_register — the .pq.c.outline native */
#include "qlang/io/q_csv.h"    /* q_csv_register — the .csv.c.* natives */
#include "qlang/io/q_io.h"     /* q_io_fs_register — the .fs.c.rmtree native */
#include "qlang/io/q_json.h"  /* q_json_register — the .j.c.* natives */
#include "qlang/io/q_md.h"    /* q_md_register — the .md.c.* natives */
#include "qlang/io/q_zip.h"    /* q_zip_register — the .zip.c.info native */
#include "qlang/io/q_s3.h"     /* q_s3_register — the .s3.c.* natives */
#include "qlang/io/q_ffi.h"    /* q_ffi_register — the .ffi.c.* natives */
#include "qlang/io/q_termbox.h" /* q_termbox_register — the .termbox.c.* natives */
#include "qlang/io/q_beep.h"    /* q_beep_register — the .termbox.c.beep native */
#include "qlang/io/q_crypto.h" /* q_crypto_register — the .crypto.c.* natives */
#include "qlang/io/q_kafka.h"  /* q_kafka_register — the .kafka.c.* natives */
#include "qlang/ops/q_hash.h"  /* q_hash_register — the .hash.c.hash native */
#include "qlang/ops/q_regex.h" /* q_regex_register — the .regexp.c.* natives */
#include "qlang/ops/q_strfmt.h" /* q_strfmt_register — the .str.c.printf/.format natives */
#include "qlang/ops/q_strns.h" /* q_strns_register — the .str.c.* strip natives */
#include "qlang/lib_gen.h"     /* PEACHQ_LIB_FILES — the codegen'd bundle, one entry per file */
#include "qlang/helpdb_gen.h"  /* PEACHQ_HELPDB_BOOTSTRAP — the codegen'd builtin help data */
#include "qlang/q_env.h"       /* q_env_bind_native / q_env_ident_ok — the native bindings, a namespace name */
#include "qlang/eval/q_profile.h"
#include "qlang/eval/q_eval.h" /* q_eval_apply_ranks — the .pq.c.valence native */
#include "lang/env.h"          /* ray_fn_unary — the native values */
#include "core/pardbg.h"
#include "lang/eval.h"         /* RAY_FN_NONE — no dispatch attrs on those values; the restricted and blocked modes */
#include <stdio.h>
#include <string.h>

/* one string of q through the script seam, answering its abort as `\l` does */
static ray_t* pq_run(const char* src) {
    ray_t* esig = NULL;
    int rc = q_ctx_run_src(src, stdout, stderr, &esig);
    return q_ctx_run_abort(rc, esig);
}

static void pq_bind(const char* nm, ray_unary_fn fn) {
    ray_t* obj = ray_fn_unary(nm, RAY_FN_NONE, fn);
    q_env_bind_native(nm, obj, 1);
    ray_release(obj);
}

/* The builtin help DATA, split from the always-on machinery (src/qlang/help.q).
 * FIRST HELP ACCESS is the only thing that brings it in (owner 2026-09-03): not
 * bare boot, and NOT `\l pq` — every reader door calls `.help.c.loaddb`, and the
 * once-per-runtime flag loads it once (the drain runs every call).  A FAILED load is
 * not a load — it stays retryable, because caching an abort would starve help for
 * the life of the runtime; RUNNING is its own state so a re-entrant call (which
 * the generated block cannot make today) can never recurse. */
enum { LOAD_COLD, LOAD_RUNNING, LOAD_DONE };
static int g_helpdb_state, g_pq_state;

static ray_t* pq_helpdb_fn(ray_t* x) {
    (void)x;
    q_comment_drain();   /* the user's docs land first: the db never overwrites a captured name (.help.i.r) */
    if (g_helpdb_state == LOAD_COLD) {
        g_helpdb_state = LOAD_RUNNING;
        ray_t* e = pq_run(PEACHQ_HELPDB_BOOTSTRAP);
        g_helpdb_state = e ? LOAD_COLD : LOAD_DONE;
        if (e) return e;
    }
    ray_retain(RAY_NULL_OBJ);
    return RAY_NULL_OBJ;
}

void q_pq_helpdb_register(void) { pq_bind(".help.c.loaddb", pq_helpdb_fn); }

/* The per-file load record: a file is LOADED once `\l pq/<file>.q` has run it (a failed run too: no retry); a MISS is a
 * namespace with no library file, remembered so a probed-for name costs its stats once until the search path moves; an
 * OWNED namespace is one the user wrote into first, which no autoload ever runs into. */
static ray_t *g_loaded, *g_misses, *g_owned;

static int pq_has(ray_t* v, int64_t sym) {
    for (int64_t i = 0; v && i < v->len; i++) if (((int64_t*)ray_data(v))[i] == sym) return 1;
    return 0;
}

static void pq_note(ray_t** v, int64_t sym) {
    if (pq_has(*v, sym)) return;
    ray_t* r = ray_vec_append(*v ? *v : ray_sym_vec_new(RAY_SYM_W64, 8), &sym);
    if (r && !RAY_IS_ERR(r)) *v = r;
}

static void pq_drop(ray_t** v) { if (*v) ray_release(*v); *v = NULL; }
static uint32_t g_miss_gen = 1;

uint32_t q_pq_miss_gen(void) { return g_miss_gen; }

void q_pq_path_changed(void) { pq_drop(&g_misses); g_miss_gen++; }

void q_pq_reset(void) {
    g_helpdb_state = g_pq_state = LOAD_COLD;
    pq_drop(&g_loaded); pq_drop(&g_misses); pq_drop(&g_owned);
    g_miss_gen++;
}

void q_pq_claim_ns(int64_t ns) { if (!pq_has(g_loaded, ns)) pq_note(&g_owned, ns); }

/* `.pq.c.loaded[]` — the files the record holds as loaded, in load order */
static ray_t* pq_loaded_fn(ray_t* x) {
    (void)x;
    if (!g_loaded) return ray_sym_vec_new(RAY_SYM_W64, 1);
    ray_retain(g_loaded);
    return g_loaded;
}

/* `.pq.c.par[]` — the morsel programme's knobs and counters, and the Each sites one direct call answered */
static ray_t* pq_dbg_par_fn(ray_t* x) {
    (void)x;
    static const char* const names[] = { "dispatches", "tasks", "parMin", "taskMorsels", "parked", "taskRows",
                                         "replaced" };
    int64_t vals[] = { (int64_t)atomic_load_explicit(&ray_pardbg_dispatches, memory_order_relaxed),
                       (int64_t)atomic_load_explicit(&ray_pardbg_tasks, memory_order_relaxed),
                       ray_pardbg_min(RAY_PARALLEL_THRESHOLD), ray_pardbg_task_morsels,
                       (int64_t)atomic_load_explicit(&ray_pardbg_parked, memory_order_relaxed), ray_pardbg_task_rows,
                       (int64_t)q_adverb_replaced() };
    enum { N = sizeof names / sizeof *names };
    _Static_assert(N == sizeof vals / sizeof *vals, "one value per name");
    ray_t* keys = ray_sym_vec_new(RAY_SYM_W64, N);
    for (int i = 0; i < N && keys && !RAY_IS_ERR(keys); i++) {
        int64_t id = ray_sym_intern_runtime(names[i], strlen(names[i]));
        keys = ray_vec_append(keys, &id);
    }
    return ray_dict_new(keys, ray_vec_from_raw(RAY_I64, vals, N));
}

/* The native sets by file stem: `.pq.load_natives`csv` binds what `.csv`
 * calls.  `pq` is the session set `.pq` needs (connections, the provider
 * load, the terminal, the syntax tree, rank); `str` is both string engines; `termbox` includes the
 * beep.  Re-binding is idempotent, so a reload costs nothing but the bind. */
static void pq_set_pq(void)      { q_conn_pq_register(); q_provider_pq_register(); q_console_pq_register(); q_fmt_pq_register();
                                   q_ctx_pq_register(); q_tls_pq_register(); q_syntax_pq_register();
                                   q_outline_pq_register(); q_profile_pq_register();
                                   pq_bind(".pq.c.loaded", pq_loaded_fn); pq_bind(".pq.c.valence", q_eval_apply_ranks);
                                   pq_bind(".pq.c.par", pq_dbg_par_fn); }
static void pq_set_str(void)     { q_strfmt_register(); q_strns_register(); }
static void pq_set_termbox(void) { q_termbox_register(); q_beep_register(); }
static const struct { const char* name; void (*bind)(void); } PQ_SETS[] = {
    { "pq", pq_set_pq },            { "crypto", q_crypto_register }, { "csv", q_csv_register },
    { "duckdb", q_duckdb_register }, { "ffi", q_ffi_register },     { "fs", q_io_fs_register },
    { "hash", q_hash_register },    { "j", q_json_register },      { "kafka", q_kafka_register },
    { "md", q_md_register },        { "regexp", q_regex_register }, { "str", pq_set_str },
    { "s3", q_s3_register },        { "termbox", pq_set_termbox }, { "zip", q_zip_register },
};

/* `.pq.load_natives`name` — the C root of a native-backed library file, its FIRST
 * statement.  A symbol or string names the set; an unknown one is 'name, as an
 * undefined word is. */
static ray_t* pq_load_natives_fn(ray_t* x) {
    const char* p; int64_t n;
    if (!q_str_subject_bytes(x, &p, &n) || n == 0) return q_err(QE_TYPE);
    size_t i = 0, nsets = sizeof PQ_SETS / sizeof *PQ_SETS;
    while (i < nsets && (strlen(PQ_SETS[i].name) != (size_t)n || memcmp(PQ_SETS[i].name, p, (size_t)n) != 0)) i++;
    if (i == nsets) return q_err_name(p, (size_t)n);
    PQ_SETS[i].bind();
    ray_retain(RAY_NULL_OBJ);
    return RAY_NULL_OBJ;
}

/* No code loads during a restricted evaluation, by `\l` or by a reference (owner 2026-11-14): under -u 1, -b or reval
 * only what the process loaded beforehand answers. */
static ray_t* pq_refused(const char* stem, size_t n) {
    if (!ray_eval_get_restricted() && !ray_eval_get_blocked()) return NULL;
    char msg[160];
    int k = snprintf(msg, sizeof msg, "access: autoload of .%.*s refused under restricted evaluation; load it at startup (\\l pq)",
                     (int)n, stem);
    ray_t* why = ray_charv(msg, k < (int)sizeof msg ? k : (int)sizeof msg - 1);
    ray_t* e = q_err_signal(QE_ACCESS, why);
    if (why && !RAY_IS_ERR(why)) ray_release(why);
    return e;
}

ray_t* q_pq_autoload(void) {
    if (g_pq_state != LOAD_COLD) return NULL;
    ray_t* refused = pq_refused("pq", 2);
    if (refused) return refused;
    ray_t* e = q_sys_load("pq/pq.q", 7);
    if (e && !RAY_IS_ERR(e)) { ray_release(e); e = NULL; }
    return e;
}

ray_t* q_pq_load(void) { return pq_run(".pq.i.run .pq.i.files;"); }

/* the bundle member whose basename is `<stem>.q` */
static const char* pq_member(const char* stem, size_t n, const char** src) {
    for (size_t i = 0; i < sizeof PEACHQ_LIB_FILES / sizeof *PEACHQ_LIB_FILES; i++) {
        const char* base = strrchr(PEACHQ_LIB_FILES[i].name, '/') + 1;
        if (strncmp(base, stem, n) == 0 && strcmp(base + n, ".q") == 0)
            return *src = PEACHQ_LIB_FILES[i].src, PEACHQ_LIB_FILES[i].name;
    }
    return NULL;
}

static bool g_bundle_only;
void q_pq_bundle_only(void) { g_bundle_only = true; }

ray_t* q_pq_load_file(const char* lit, size_t alen, const char* path) {
    if (g_bundle_only) path = NULL;
    const char* stem = lit + 3;                     /* past "pq/" */
    size_t n = alen - 3;
    if (n > 2 && memcmp(stem + n - 2, ".q", 2) == 0) n -= 2;
    const char* src = NULL;
    const char* nm = path ? NULL : pq_member(stem, n, &src);
    if (!path && !nm) return q_err_name(lit, alen); /* kdb: 'path as given */
    pq_note(&g_loaded, ray_sym_intern_runtime(stem, n));
    int self = g_pq_state == LOAD_COLD && n == 2 && memcmp(stem, "pq", 2) == 0;
    if (self) {                                     /* THE autoload: pq.q's first line can already see the root */
        g_pq_state = LOAD_RUNNING;
        pq_bind(".pq.load_natives", pq_load_natives_fn);
    }
    ray_t* esig = NULL;
    int rc = path ? q_ctx_run_file(path, stdout, stderr, &esig)
                  : q_ctx_run_named_src(nm, src, strlen(src), stdout, stderr, &esig);
    if (self) g_pq_state = LOAD_DONE;               /* a failed load displayed its error; no retry */
    return q_ctx_run_abort(rc, esig);
}

ray_t* q_pq_autoload_ns(const char* stem, size_t n) {
    if (n > 64 || (n == 2 && memcmp(stem, "pq", 2) == 0) || !q_env_ident_ok(stem, n)) return NULL;
    int64_t sym = ray_sym_intern_runtime(stem, n);
    if (pq_has(g_loaded, sym) || pq_has(g_misses, sym) || pq_has(g_owned, sym)) return NULL;
    char lit[80];
    const char* src;
    int len = snprintf(lit, sizeof lit, "pq/%.*s.q", (int)n, stem);
    if (!pq_member(stem, n, &src) && (g_bundle_only || !q_sys_load_find(lit, (size_t)len, NULL))) {
        pq_note(&g_misses, sym);
        return NULL;
    }
    ray_t* refused = pq_refused(stem, n);
    if (refused) return refused;
    ray_t* e = q_pq_autoload();                     /* `.pq` first: every autoload bootstraps the library root */
    if (!e) e = q_sys_load(lit, (size_t)len);       /* `\l`, not `.pq.load`: a failing file names its own line */
    if (e && !RAY_IS_ERR(e)) { ray_release(e); e = NULL; }
    if (e) return e;
    ray_retain(RAY_NULL_OBJ);
    return RAY_NULL_OBJ;
}
