// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* q_env — q's K-tree as NESTED DICTS.  See q_env.h for the model.
 *
 * The two NAME-FACING verbs live here rather than in ops/: `key` and `set`
 * read and write the tree itself (root roster, context members), so their
 * bodies belong beside the tree, not beside the table kernels their dict arms
 * happen to touch. */
#define _POSIX_C_SOURCE 200809L
#include "qlang/q_count.h"
#include "qlang/q_env.h"
#include "qlang/eval/q_eval.h"      /* Q_EVAL_DEPTH_CEIL — the frame backstop */
#include "qlang/q_registry_internal.h"
#include "qlang/base/q_err.h"
#include "qlang/base/q_type.h"     /* q_type_is_table / _is_keyed — the \v|\a split */
#include "qlang/base/q_symmap.h"
#include "qlang/q_builtins.h"      /* q_type_is_fn — the \f split (needs the apply module) */
#include "qlang/q_comment.h"          /* the armed doc header's one consumption point */
#include "qlang/eval/q_view.h"    /* view hooks: set/unbind invalidation, dot-'nyi */
#include "qlang/eval/q_dbg.h"     /* q_dbg_self — the running lambda, whose namespace `.z.m` is */
#include "qlang/io/q_io.h"        /* q_io_set — `set`'s file half */
#include "qlang/io/q_provider.h"  /* the link seam: q_provider_carrier_is, _link/_unlink — the HOST, never a provider */
#include "qlang/q_dotz.h"         /* q_dotz_user_keys — `z` joins the roster once the user sets a `.z` entry */
#include "qlang/q_pq.h"           /* q_pq_autoload / _autoload_ns — a first `.pq` or missed library reference loads its file */
#include "qlang/q_registry.h"     /* q_registry_sealed, _is_reserved — core-file writes, keyword kernels */
#include "qlang/q_prim.h"         /* q_enum_deref — FK/link dotted-walk gather */
#include "qlang/io/q_splay.h"     /* q_splay_deferred_col — a dotted walk into a deferred table */
#include "lang/internal.h"        /* ray_error */
#include "lang/eval.h"            /* ray_eval_get_blocked — -b and reval refuse a global write */
#include "core/pool.h"            /* ray_pool_admitted_total — whether secondary threads run Each Parallel */
#include "table/sym.h"         /* ray_sym_intern_runtime, ray_sym_str, ray_read_sym */
#include "table/dict.h"        /* ray_dict_* probes/upsert */
#include "ops/linkop.h"        /* ray_link_has / ray_link_deref */
#include "mem/sys.h"
#include "mem/cow.h"           /* ray_rc_sync — the sole-owner test reads a refcount the way ray_cow does */
#include <stdlib.h>            /* qsort — the member listings are sorted */
#include <string.h>

#define ENV_NAME_MAX 256
#define ENV_SEG_MAX 64
#define ENV_CTX_MAX 16
#define ENV_FRAME_MAX Q_EVAL_DEPTH_CEIL   /* a backstop: the walker's depth guard governs, its q)) reserve included */
#define ENV_FRAME_INLINE 16

/* The three directory dicts.  Each carries the load-bearing ` -> :: marker:
 * it keeps the value slot a general RAY_LIST (same-typed members would
 * otherwise collapse to a typed vector, and ray_dict_probe_sym_borrowed
 * refuses non-LIST values — collapse is the MODEL's no-traversal rule). */
static ray_t* env_root;        /* `.` — user root variables */
static ray_t* env_ns;          /* ``  — top-level namespaces (nested dicts) */
static ray_t* env_boot;        /* bootstrap builtins: q_env_bind plain names,
                                * kept out of the user-visible `key `.` roster */
static ray_t* env_local_seed;  /* the () every lambda local starts as; this reference makes a seeded local shared */
/* A context is the ns sym as given (`.a.b`) plus its segment PATH (`a`,`b`), walked down from env_ns.  Deriving the
 * path once per switch keeps a k-level context to k dict probes and NO sym-table round trip (#359). */
typedef struct { int n; int64_t seg[ENV_CTX_MAX]; } env_path_t;
static int64_t    g_ctx, g_scope;       /* the session `\d`; a running lambda's defining context */
static env_path_t g_ctx_path, g_scope_path;
static int        g_scoped;
#define ENV_CTX (g_scoped ? g_scope : g_ctx)
#define ENV_PATH (g_scoped ? &g_scope_path : &g_ctx_path)
#define ENV_DEPTH (ENV_PATH->n)

static int64_t env_marker(void) { return Q_SYM_EMPTY; }

/* q_env_marker_sym — see q_env.h. */
int64_t q_env_marker_sym(void) { return env_marker(); }

/* The root carries no back-reference (uqf tests/q/test_namespaces.q:37 on KDB-X): it is a namespace by identity. */
static ray_t* env_dict(int marked) {
    ray_t* keys = ray_sym_vec_new(RAY_SYM_W64, 1);
    ray_t* vals = ray_list_new(1);
    if (!keys || RAY_IS_ERR(keys) || !vals || RAY_IS_ERR(vals)) {
        if (keys && !RAY_IS_ERR(keys)) ray_release(keys);
        if (vals && !RAY_IS_ERR(vals)) ray_release(vals);
        return NULL;
    }
    if (marked) {
        int64_t m = env_marker();
        keys = ray_vec_append(keys, &m);
        vals = ray_list_append(vals, RAY_NULL_OBJ);
    }
    if (!keys || RAY_IS_ERR(keys) || !vals || RAY_IS_ERR(vals)) {
        if (keys && !RAY_IS_ERR(keys)) ray_release(keys);
        if (vals && !RAY_IS_ERR(vals)) ray_release(vals);
        return NULL;
    }
    ray_t* d = ray_dict_new(keys, vals);
    return (d && !RAY_IS_ERR(d)) ? d : NULL;
}

static ray_t* env_marker_dict(void) { return env_dict(1); }

static int env_is_ns(ray_t* v) {
    if (!v || RAY_IS_ERR(v) || v->type != RAY_DICT) return 0;
    if (v == env_root) return 1;
    ray_t* k = ray_dict_keys(v);
    ray_t* vl = ray_dict_vals(v);
    return k && k->type == RAY_SYM && q_count(k) >= 1 &&
           vl && vl->type == RAY_LIST &&
           ray_read_sym(ray_data(k), 0, RAY_SYM, k->attrs) == env_marker();
}

static ray_t* name_str(int64_t sym, const char** p, size_t* n) {
    ray_t* s = ray_sym_str(sym);
    if (!s) return NULL;
    *p = ray_str_ptr(s);
    *n = ray_str_len(s);
    return s;                                  /* caller releases */
}

/* `.a.b` -> [a,b] from start=1; `..a` -> [a] from start=2 (root-qualified);
 * plain from start=0.  Returns the count, -1 on overflow. */
static int env_segs(const char* p, size_t n, size_t start, int64_t* segs, int max) {
    int k = 0;
    for (size_t i = start; i <= n; ) {
        size_t e = i;
        while (e < n && p[e] != '.') e++;
        if (k == max) return -1;
        if ((segs[k++] = ray_sym_intern_runtime(p + i, e - i)) < 0) return -1;
        i = e + 1;
    }
    return k;
}

static void ctx_path_of(int64_t ns_sym, env_path_t* path) {
    path->n = 0;
    if (!ns_sym) return;
    const char* p; size_t n;
    ray_t* s = name_str(ns_sym, &p, &n);
    if (!s) return;
    if (n > 1 && p[0] == '.' && q_env_ctx_ok(p + 1, n - 1))
        path->n = env_segs(p, n, 1, path->seg, ENV_CTX_MAX);
    if (path->n < 0) path->n = 0;
    ray_release(s);
}

static ray_t* ctx_home(void) {
    const env_path_t* c = ENV_PATH;
    ray_t* v = env_ns;
    for (int i = 0; v && i < c->n; i++) v = ray_dict_probe_sym_borrowed(v, c->seg[i]);
    return v;
}

static size_t env_start(const char* p, size_t n) {
    return p[0] == '.' ? ((n > 1 && p[1] == '.') ? 2 : 1) : 0;
}

/* ---- the name cache: a sym's string never changes, so its parse is computed once ----
 * Entries sit in one array, indexed by sym id through a q_symmap (ids are shared with data symbols, so a direct array
 * would scale with the data); the segments of every name sit end to end in one pool, addressed by offset so an entry
 * copied out stays valid when a re-entrant lookup grows either store. `lib` is the q_pq_miss_gen at which the library
 * autoload last answered NULL for the name: while it stands, the name need not ask again; `claimed` marks a dotted name
 * whose write has claimed its namespace (env_claim), which no search-path move undoes. */
enum { EN_PLAIN = 1, EN_ABS, EN_ROOTQ, EN_ROOT, EN_EMPTY, EN_BAD };   /* a.b  .a.b  ..a  `.`  ``  beyond any count */
typedef struct { uint32_t off, lib; uint16_t n; uint8_t kind, claimed; } env_name_t;
static q_symmap_t g_name_ix;
static env_name_t* g_names;
static uint32_t g_names_cap, g_names_n;
static int64_t* g_segs;
static uint32_t g_segs_cap, g_segs_n;
#define SEG(e, i) (g_segs[(e)->off + (uint32_t)(i)])

static env_name_t* name_entry(int64_t sym) { return &g_names[q_symmap_get(&g_name_ix, sym)]; }

static int names_grow(void) {
    uint32_t nc = g_names_cap ? 2 * g_names_cap : 256;
    env_name_t* nt = (env_name_t*)ray_sys_realloc(g_names, nc * sizeof *nt);
    if (!nt) return 0;
    g_names = nt;
    g_names_cap = nc;
    return 1;
}

static int segs_reserve(uint32_t k) {
    if (g_segs_n + k <= g_segs_cap) return 1;
    uint32_t nc = g_segs_cap ? 2 * g_segs_cap : 2048;
    while (nc < g_segs_n + k) nc *= 2;
    int64_t* ns = (int64_t*)ray_sys_realloc(g_segs, nc * sizeof *ns);
    if (!ns) return 0;
    g_segs = ns;
    g_segs_cap = nc;
    return 1;
}

/* the parse of sym, by value: NULL when the sym is unknown or the entry cannot be stored (nothing is cached then) */
static const env_name_t* env_name(int64_t sym, env_name_t* out) {
    if (sym < 0 || (!g_name_ix.cell && (!names_grow() || !q_symmap_init(&g_name_ix, 512)))) return NULL;
    int64_t at = q_symmap_get(&g_name_ix, sym);
    if (at >= 0) { *out = g_names[at]; return out; }
    const char* p; size_t n;
    ray_t* s = name_str(sym, &p, &n);
    if (!s) return NULL;
    int k = 0;
    uint8_t kind = EN_EMPTY;
    if (n == 1 && p[0] == '.') kind = EN_ROOT;
    else if (n > 0) {
        size_t start = env_start(p, n);
        k = 1;
        for (size_t i = start; i < n; i++) k += p[i] == '.';
        if (k > UINT16_MAX) { k = 0; kind = EN_BAD; }
        else kind = start == 2 ? EN_ROOTQ : start == 1 ? EN_ABS : EN_PLAIN;
        if (k && !segs_reserve((uint32_t)k)) { ray_release(s); return NULL; }
        if (k && env_segs(p, n, start, g_segs + g_segs_n, k) < 0) { ray_release(s); return NULL; }
    }
    ray_release(s);
    int64_t* ord = g_names_n < g_names_cap || names_grow() ? q_symmap_put(&g_name_ix, sym) : NULL;
    if (!ord) return NULL;
    *ord = g_names_n;
    env_name_t* e = &g_names[g_names_n];
    e->off = g_segs_n;
    e->kind = kind;
    e->n = (uint16_t)(k > 0 ? k : 0);
    e->lib = 0;
    e->claimed = 0;
    if (k > 0) g_segs_n += (uint32_t)k;
    g_names_n++;
    *out = *e;
    return out;
}

static void names_free(void) {
    q_symmap_free(&g_name_ix);
    if (g_names) ray_sys_free(g_names);
    if (g_segs) ray_sys_free(g_segs);
    g_names = NULL; g_segs = NULL;
    g_names_cap = g_names_n = g_segs_cap = g_segs_n = 0;
}

/* `.pq` autoloads on its first reference, read or write (owner 2026-09-20) — THE
 * hook, at the seam every name crosses: a dotted `.pq…` name, or a relative one
 * under `\d .pq`.  q_pq_autoload holds the once guard (re-entrant references from
 * pq.q itself answer NULL), so a loaded `.pq` costs one compare. */
static ray_t* env_pq_hook(const env_name_t* e) {
    int hit = e->kind == EN_ABS ? SEG(e, 0) == Q_SYM_PQ : e->kind == EN_PLAIN && ENV_DEPTH && ENV_PATH->seg[0] == Q_SYM_PQ;
    return hit ? q_pq_autoload() : NULL;
}

/* Every other library namespace autoloads on a MISSED read of a dotted name (owner 2026-09-25), never on a write and
 * never into a namespace the user wrote into first (owner 2026-11-09, env_claim): a found name never gets here, so a
 * user's definition wins and core `.j` still gains the library's `.j`.  A NULL answer is final for the name (the
 * library is loaded, missing, claimed, or not one). */
static ray_t* env_lib_hook(int64_t sym, const env_name_t* e) {
    uint32_t gen = q_pq_miss_gen();
    if (e->kind != EN_ABS || e->lib == gen) return NULL;
    ray_t* s = ray_sym_str(SEG(e, 0));
    if (!s) return NULL;
    ray_t* r = q_pq_autoload_ns(ray_str_ptr(s), ray_str_len(s));
    ray_release(s);
    if (!r && q_pq_miss_gen() == gen) name_entry(sym)->lib = gen;
    return r;
}

/* A user's write claims its namespace — dotted, or relative under `\d` — so a later missed read there stays a miss. */
static void env_claim(int64_t sym, const env_name_t* e) {
    if (e->kind == EN_PLAIN && ENV_DEPTH) q_pq_claim_ns(ENV_PATH->seg[0]);
    else if (e->kind == EN_ABS && !e->claimed) {
        q_pq_claim_ns(SEG(e, 0));
        name_entry(sym)->claimed = 1;
    }
}

/* `\d .a.b` re-roots a RELATIVE name: the context path becomes its first steps, so a write lands in — and thereby
 * creates — the namespace and its intermediates.  Returns the new segment count (-1 past ENV_SEG_MAX) and re-points
 * *home; k unchanged at root. */
static int ctx_reroot(int64_t* segs, int k, ray_t*** home) {
    const env_path_t* c = ENV_PATH;
    if (!c->n || k <= 0) return k;
    if (k + c->n > ENV_SEG_MAX) return -1;
    memmove(segs + c->n, segs, (size_t)k * sizeof *segs);
    memcpy(segs, c->seg, (size_t)c->n * sizeof *segs);
    *home = &env_ns;
    return k + c->n;
}

static ray_t* env_get(int64_t sym, int load) {
    env_name_t e;
    if (!env_ns || !env_name(sym, &e)) return NULL;
    if (e.kind == EN_ROOT) return env_root;
    if (e.kind == EN_EMPTY || e.kind == EN_BAD) return NULL;
    ray_t* le = load ? env_pq_hook(&e) : NULL;
    if (le) ray_release(le);                 /* the load displayed it; a borrowed probe answers absence */
    ray_t* v = ray_dict_probe_sym_borrowed(e.kind == EN_ABS ? env_ns : env_root, SEG(&e, 0));
    if (!v && e.kind == EN_PLAIN) v = ray_dict_probe_sym_borrowed(env_boot, SEG(&e, 0));
    for (int i = 1; v && i < e.n; i++)
        v = ray_dict_probe_sym_borrowed(v, SEG(&e, i));
    le = !v && load ? env_lib_hook(sym, &e) : NULL;
    if (le) { ray_release(le); v = env_get(sym, 0); }
    return v;
}

ray_t* q_env_get(int64_t sym)  { return env_get(sym, 1); }
ray_t* q_env_peek(int64_t sym) { return env_get(sym, 0); }

/* ---- assignment: path-copy amend down the dict chain ---- */

/* The provider carrier a leaf amend or remove displaces, retained: the link seam's unlink reads it back out
 * (q_env_set / q_env_unbind).  One probe + one mark test per write is the whole cost to an ordinary assignment. */
static ray_t* env_carrier_of(ray_t* holder, int64_t seg) {
    ray_t* prev = ray_dict_probe_sym_borrowed(holder, seg);
    if (!prev || !q_provider_carrier_is(prev)) return NULL;
    ray_retain(prev);
    return prev;
}

/* Consumes d; owned result, NULL on failure.  Missing ancestors conjure
 * marked dicts (`.fee.fi.fo:42` creates `.fee`, `.fee.fi`); an existing
 * non-dict (or unreachable collapsed slot) intermediate refuses. */
static ray_t* env_amend(ray_t* d, const int64_t* segs, int nseg, int i, ray_t* val, ray_t** disp) {
    ray_t* k = ray_sym(segs[i]);
    if (!k || RAY_IS_ERR(k)) {
        ray_release(d);
        if (k) ray_release(k);
        return NULL;
    }
    ray_t* r;
    if (i == nseg - 1) {
        if (disp) *disp = env_carrier_of(d, segs[i]);
        r = ray_dict_upsert(d, k, val);
    } else {
        ray_t* child = ray_dict_probe_sym_borrowed(d, segs[i]);
        ray_t* sub = NULL;
        if (child && child->type == RAY_DICT && d == env_ns && q_count(child) == 0) sub = env_marker_dict();
        else if (child && child->type == RAY_DICT) { ray_retain(child); sub = child; }
        else if (!child && ray_dict_find_sym(d, segs[i]) < 0) sub = env_marker_dict();
        if (!sub) {
            ray_release(d);
            ray_release(k);
            return NULL;
        }
        ray_t* nd = env_amend(sub, segs, nseg, i + 1, val, disp);
        if (!nd) {
            ray_release(d);
            ray_release(k);
            return NULL;
        }
        r = ray_dict_upsert(d, k, nd);
        ray_release(nd);
    }
    ray_release(k);
    if (r && RAY_IS_ERR(r)) { ray_release(r); r = NULL; }
    return r;
}

/* A node a write may change in place: a value someone holds (`x:.ns`, `value .ns`) must keep reading as it was, so
 * the dict and its value list are both sole-owned; keys of another sym domain would make the id probe below a lie. */
static int env_sole(ray_t* d) {
    if (!d || d->type != RAY_DICT || (d->attrs & RAY_ATTR_ARENA) || !ray_rc_sole(d)) return 0;
    ray_t* k = ray_dict_slots(d)[0];
    ray_t* v = ray_dict_slots(d)[1];
    return k && k->type == RAY_SYM && ray_sym_vec_domain(k) == ray_sym_runtime_domain() &&
           v && v->type == RAY_LIST && ray_rc_sole(v);
}

/* plain storage the appends change only by growing: an attribute, index or mapped-list mark is cleared before the
 * grow, and a failed grow must leave nothing changed */
static int env_growable(ray_t* v) {
    return ray_rc_sole(v) && !v->mmod && !ray_list_mapmark(v) &&
           !(v->attrs & (RAY_ATTR_SLICE | RAY_ATTR_ARENA | RAY_ATTR_HAS_INDEX | RAY_ATTR_SORTED));
}

/* A new name joins a sole-owned namespace as ray_dict_upsert appends it, minus the copy of the whole dict; a key too
 * wide for the key vector, or an emptied namespace awaiting its re-mark, stays on env_amend.  1 when appended. */
static int env_append_inplace(ray_t* d, int64_t sym, ray_t* val) {
    ray_t** sl = ray_dict_slots(d);
    if (!env_is_ns(d) || !env_growable(sl[0]) || !env_growable(sl[1]) ||
        ray_sym_dict_width(sym + 1) > (sl[0]->attrs & RAY_SYM_W_MASK))
        return 0;
    ray_t* k = ray_vec_append(sl[0], &sym);          /* at rc 1 a failed grow leaves the old block in place */
    if (!k || RAY_IS_ERR(k)) { if (k) ray_release(k); return 0; }
    sl[0] = k;
    ray_t* v = ray_list_append(sl[1], val);
    if (!v || RAY_IS_ERR(v)) { if (v) ray_release(v); k->len--; return 0; }
    sl[1] = v;
    return 1;
}

/* The hot write — a name down a sole-owned path — sets or appends its slot in place: nothing on the way can fail
 * without undoing itself, so nothing needs env_amend's path copy, which otherwise copies and frees every dict on the
 * path (two for `.ns.x:v`) on every assignment. */
static int env_store_inplace(ray_t* d, const int64_t* segs, int nseg, ray_t* val, ray_t** disp) {
    for (int i = 0; ; i++) {
        if (!env_sole(d)) return 0;
        int64_t at = ray_dict_find_sym(d, segs[i]);
        if (at < 0) return i == nseg - 1 && env_append_inplace(d, segs[i], val);
        ray_t* vals = ray_dict_slots(d)[1];
        if (i < nseg - 1) { d = ((ray_t**)ray_data(vals))[at]; continue; }
        if (disp) *disp = env_carrier_of(d, segs[i]);
        ray_list_set(vals, at, val);                 /* in place at rc 1; the caller's ref on val outlives the old one */
        return 1;
    }
}

/* The home is retained across the amend so a mid-path failure never loses
 * the tree (upsert consumes and path-copies via ray_cow at rc>1). */
/* An emptied top-level namespace's next write re-marks it, whatever its form (`.ns[`c]:3` rebinds the whole dict).
 * Owned; NULL when val needs no marker. */
static ray_t* env_remarked(ray_t** home, const int64_t* segs, int nseg, ray_t* val) {
    ray_t* prev = home == &env_ns && nseg == 1 ? ray_dict_probe_sym_borrowed(env_ns, segs[0]) : NULL;
    if (!prev || prev->type != RAY_DICT || q_count(prev) || !val || val->type != RAY_DICT || !q_count(val) ||
        env_is_ns(val) || !ray_dict_keys(val) || ray_dict_keys(val)->type != RAY_SYM)
        return NULL;
    ray_t* d = env_marker_dict();
    for (int64_t i = 0, n = q_count(val); d && i < n; i++) {
        ray_t* k = q_join_item(ray_dict_keys(val), i);
        ray_t* v = q_join_item(ray_dict_vals(val), i);
        int ok = k && !RAY_IS_ERR(k) && v && !RAY_IS_ERR(v);
        ray_t* nd = ok ? ray_dict_upsert(d, k, v) : NULL;     /* consumes d */
        if (!ok) ray_release(d);
        if (nd && RAY_IS_ERR(nd)) { ray_release(nd); nd = NULL; }
        d = nd;
        if (k && !RAY_IS_ERR(k)) ray_release(k);
        if (v && !RAY_IS_ERR(v)) ray_release(v);
    }
    return d;
}

static ray_err_t env_store(ray_t** home, const int64_t* segs, int nseg, ray_t* val, ray_t** disp) {
    if (!*home) return RAY_ERR_DOMAIN;
    ray_t* marked = env_remarked(home, segs, nseg, val);
    if (marked) val = marked;
    ray_err_t e = RAY_OK;
    if (!env_store_inplace(*home, segs, nseg, val, disp)) {
        ray_retain(*home);
        ray_t* nd = env_amend(*home, segs, nseg, 0, val, disp);
        if (nd) { ray_release(*home); *home = nd; }
        else e = RAY_ERR_DOMAIN;
    }
    if (marked) ray_release(marked);
    return e;
}

/* a write of `.q` whole is judged by its effect: each builtin entry keeps its very object (NULL drops them all) */
static int env_q_changes_builtin(ray_t* nq) {
    ray_t* q = ray_dict_probe_sym_borrowed(env_ns, Q_SYM_Q);
    ray_t* qk = q ? ray_dict_keys(q) : NULL;
    for (int64_t i = 0; qk && i < q_count(qk); i++) {
        int64_t key = ray_read_sym(ray_data(qk), i, RAY_SYM, qk->attrs);
        if (!q_registry_locked(key)) continue;
        if (!nq || nq->type != RAY_DICT || ray_dict_probe_sym_borrowed(nq, key) != ray_dict_probe_sym_borrowed(q, key))
            return 1;
    }
    return 0;
}

static int env_in_dotq(ray_t** home, const int64_t* segs) { return home == &env_ns && segs[0] == Q_SYM_Q; }

/* Judged by the TARGET after `\d` re-rooting: a `.q` builtin entry, and `.q` itself by effect.  A root reserved
 * word's slot is the user's — the keyword lives in the registry, bound at parse (owner rulings 2026-11-07/08); a
 * colon assignment's bare SPELLING is refused upstream in q_eval. */
static int env_locked(ray_t** home, const int64_t* segs, int k, ray_t* val) {
    if (!env_in_dotq(home, segs)) return 0;
    return k == 1 ? env_q_changes_builtin(val) : q_registry_locked(segs[1]);
}

/* the dict a name's segments are keyed under — a relative name re-rooted by `\d`, a new plain name into the shed */
static ray_t** env_home(uint8_t kind, int64_t* segs, int* k, int boot_new) {
    if (kind != EN_PLAIN) return kind == EN_ABS ? &env_ns : &env_root;
    ray_t** home = &env_root;
    *k = ctx_reroot(segs, *k, &home);
    if (*k <= 0) return NULL;
    /* a sealed keyword's bootstrap kernel is never a user write's target */
    if (home == &env_root && ray_dict_find_sym(env_root, segs[0]) < 0 &&
        !q_registry_locked(segs[0]) && (ray_dict_find_sym(env_boot, segs[0]) >= 0 || boot_new))
        home = &env_boot;
    return home;
}

/* a name's segments in a buffer ctx_reroot may prepend to; 0 for a name no write can address (ENV_SEG_MAX bounds
 * writes, as it always did — a read walks any depth) */
static int env_segs_of(const env_name_t* e, int64_t* segs) {
    if (e->kind == EN_ROOT || e->kind == EN_EMPTY || e->kind == EN_BAD || e->n > ENV_SEG_MAX) return 0;
    memcpy(segs, g_segs + e->off, (size_t)e->n * sizeof *segs);
    return e->n;
}

static ray_err_t env_put(int64_t sym, ray_t* val, int boot_new, ray_t** disp) {
    env_name_t e;
    int64_t segs[ENV_SEG_MAX];
    int k = env_name(sym, &e) ? env_segs_of(&e, segs) : 0;
    ray_t** home = k > 0 ? env_home(e.kind, segs, &k, boot_new) : NULL;
    if (!home || env_locked(home, segs, k, val)) return RAY_ERR_DOMAIN;
    ray_err_t err = env_store(home, segs, k, val, disp);
    if (err == RAY_OK && env_in_dotq(home, segs)) q_registry_dotq_written();
    return err;
}

/* a bind is a park or a bootstrap write, invisible to the link seam as it is to views */
ray_err_t q_env_bind(int64_t sym, ray_t* val) {
    return env_put(sym, val, 1, NULL);
}

typedef struct { int64_t name; ray_t* fn; int rank; } env_native_t;
static env_native_t* g_natives;
static int           g_nnat, g_natcap;

ray_err_t q_env_bind_native(const char* name, ray_t* fn, int rank) {
    int64_t sym = ray_sym_intern_runtime(name, strlen(name));
    int i = 0;
    while (i < g_nnat && g_natives[i].name != sym) i++;
    if (i < g_nnat && g_natives[i].fn->type == fn->type && g_natives[i].fn->i64 == fn->i64 && g_natives[i].rank == rank)
        return q_env_bind(sym, g_natives[i].fn);
    if (i == g_natcap) {
        int nc = g_natcap ? 2 * g_natcap : 64;
        env_native_t* nn = (env_native_t*)ray_sys_alloc(sizeof *nn * (size_t)nc);
        if (!nn) return RAY_ERR_OOM;
        if (g_natives) { memcpy(nn, g_natives, sizeof *nn * (size_t)g_nnat); ray_sys_free(g_natives); }
        g_natives = nn;
        g_natcap = nc;
    }
    ray_retain(fn);
    if (i < g_nnat) ray_release(g_natives[i].fn);
    else g_nnat++;
    g_natives[i] = (env_native_t){ sym, fn, rank };
    q_fn_facts_t f = q_eval_apply_facts(fn);
    f.rank = (int8_t)rank;
    q_eval_apply_facts_set(fn, f);
    q_eval_apply_facts_stamp(fn);
    return q_env_bind(sym, fn);
}

int64_t q_env_native_name(ray_t* fn, int* rank) {
    for (int i = 0; i < g_nnat; i++)
        if (g_natives[i].fn == fn) { *rank = g_natives[i].rank; return g_natives[i].name; }
    return 0;
}

ray_t* q_env_native_get(const char* name, size_t n, int rank) {
    int64_t sym = ray_sym_find(name, n);
    for (int i = 0; sym >= 0 && i < g_nnat; i++)
        if (g_natives[i].name == sym && (rank < 0 || g_natives[i].rank == rank)) return g_natives[i].fn;
    return NULL;
}

/* the link seam: the carrier a write displaced, then the one it bound, under the name the write LANDED on */
static ray_err_t env_link(int64_t sym, ray_t* old, ray_t* val) {
    int64_t full = q_env_fullname(sym, NULL);
    ray_err_t e = old ? q_provider_unlink(full, old) : RAY_OK;
    if (e == RAY_OK && q_provider_carrier_is(val)) e = q_provider_link(full, val);
    return e;
}

static ray_t* env_addr_get(int64_t sym, int load);

static _Thread_local int64_t g_engine_sym = -1;          /* the one write q_env_set_internal is making */
static _Thread_local int64_t g_refused;                  /* the name the last refusal named, for q_env_err; -1 none */
static _Thread_local int g_secondary;                    /* a secondary task runs here (q_env_secondary) */

int q_env_secondary(void) { return g_secondary; }

int q_env_secondary_set(int on) {
    int was = g_secondary;
    g_secondary = on;
    return was;
}

int q_env_secondary_enter(ray_t* x) {
    ray_pool_t* pool = ray_pool_get();
    if (!pool || ray_pool_admitted_total(pool) < 2 || x->type < 0 || q_provider_carrier_is(x)) return -1;   /* maps once */
    return q_count(x) > 1 ? q_env_secondary_set(1) : -1;
}

/* the engine's write q_env_set_internal makes, spent on its first gate so a `.z.vs` hook it fires is the query's */
static int env_engine_admits(int64_t sym) {
    if (sym != g_engine_sym) return 0;
    g_engine_sym = -1;
    return 1;
}

/* THE mutation refusal (ref/eval.md:61, basics/cmdline.md:63): under blocked mode every gate a global write passes —
 * q_env_writable, which a by-name write asks before it computes, then set, unbind and the park — refuses before the
 * binding, a view or `.z.vs` is touched, so a refused write leaves the old value bound and fires nothing. */
static int env_refuses(int64_t sym) {
    if ((!ray_eval_get_blocked() && !g_secondary) || env_engine_admits(sym)) return 0;
    g_refused = g_secondary ? -1 : sym;   /* a secondary thread's refusal names nothing: 'noupdate (basics/peach.md) */
    return 1;
}

ray_err_t q_env_writable(int64_t sym) { return env_refuses(sym) ? RAY_ERR_NOUPDATE : RAY_OK; }

ray_err_t q_env_set_internal(int64_t sym, ray_t* val) {
    int64_t prev = g_engine_sym;
    g_engine_sym = sym;
    ray_err_t e = q_env_set(sym, val);
    g_engine_sym = prev;
    return e;
}

/* q_env_take — see q_env.h.  The park is a plain bind, so it stays invisible
 * to views: only the caller's rebind is an observable write.  The slot parked is the one the bind lands on —
 * under `\d .ns` a relative name's node in the context, where its reads resolve too. */
int q_env_take(int64_t sym, ray_t* cur) {
    if (!cur || env_refuses(sym) || env_addr_get(sym, 0) != cur) return 0;
    if (cur->type == RAY_DICT && !q_count(cur)) return 0;    /* an emptied namespace stays put for env_remarked */
    return q_env_bind(sym, RAY_NULL_OBJ) == RAY_OK;
}

ray_err_t q_env_settle(int64_t sym, int stole, ray_t* val) {
    ray_err_t e = q_env_set(sym, val);
    if (e != RAY_OK && stole) q_env_bind(sym, val);
    return e;
}

/* The scope switch as a saved triple: a handle op restores it byte-for-byte, because a `.z.vs` hook fired
 * mid-call runs a lambda whose exit resets the switch through q_env_scope. */
typedef struct { int64_t scope; env_path_t path; int scoped; } env_scope_t;

static void path_copy(env_path_t* d, const env_path_t* s) {
    d->n = s->n;
    memcpy(d->seg, s->seg, (size_t)s->n * sizeof *s->seg);
}

static env_scope_t env_scope_as(int64_t ctx, int scoped) {
    env_scope_t prev;
    prev.scope = g_scope;
    prev.scoped = g_scoped;
    path_copy(&prev.path, &g_scope_path);
    g_scope = ctx;
    ctx_path_of(ctx, &g_scope_path);
    g_scoped = scoped;
    return prev;
}

static void env_scope_restore(const env_scope_t* prev) {
    g_scope = prev->scope;
    path_copy(&g_scope_path, &prev->path);
    g_scoped = prev->scoped;
}

/* `` `. `` names the root itself, so assigning a dict RESTORES its members as
 * globals (ref/get.md `set`) — a child's ` -> :: marker in d is representation, skipped.
 * Members go back through q_env_set, so each gets the same name policy, AT THE
 * ROOT whatever `\d` or a lambda scope says (`` `. `` is absolute); a member
 * already bound to that very value is the amend's untouched node, not a write.
 * A root name the dict lacks is unbound, so `.[`.;();_;`n]` is `delete n from `.`
 * (ref/delete.md:125). */
static ray_err_t env_root_splat(ray_t* d) {
    if (!d || d->type != RAY_DICT) return RAY_ERR_TYPE;
    ray_t*  dk = ray_dict_keys(d);                  /* borrowed */
    ray_t*  dv = ray_dict_vals(d);                  /* borrowed */
    int64_t n = q_count(d), marker = env_marker();
    ray_err_t e = RAY_OK;
    env_scope_t sc = env_scope_as(0, 1);
    for (int64_t i = 0; i < n && e == RAY_OK; i++) {
        ray_t* k = q_join_item(dk, i);              /* owned */
        ray_t* v = q_join_item(dv, i);              /* owned */
        if (!k || RAY_IS_ERR(k) || k->type != -RAY_SYM || !v || RAY_IS_ERR(v))
            e = RAY_ERR_TYPE;
        else if (k->i64 != marker && q_env_get(k->i64) != v)
            e = q_env_set(k->i64, v);
        if (k && !RAY_IS_ERR(k)) ray_release(k);
        if (v && !RAY_IS_ERR(v)) ray_release(v);
    }
    ray_t* rk = e == RAY_OK ? ray_dict_keys(env_root) : NULL;
    if (rk) ray_retain(rk);
    for (int64_t i = 0, rn = rk ? q_count(rk) : 0; i < rn && e == RAY_OK; i++) {
        int64_t id = ray_read_sym(ray_data(rk), i, RAY_SYM, rk->attrs);
        if (ray_dict_find_sym(d, id) < 0) e = q_env_unbind(id);
    }
    if (rk) ray_release(rk);
    env_scope_restore(&sc);
    return e;
}

/* THE one write home: every q form that binds a name (`:` `::`, indexed and
 * modified assign, `@`/`.` name-amend, `set`) lands here, so the whole TARGET
 * policy is stated once (a colon's spelling lock is q_eval's) — the `` `. `` root splat, and otherwise an ordinary
 * tree amend, settable `.z.*` handlers included: they are plain globals their
 * C fire sites read by name (src/core/ipc.c reads the connection six,
 * q_wirefile the `.z.zd` zip triple).  Both branches converge on `e` so that
 * EVERY successful bind is a definition an armed doc header can name. */
ray_err_t q_env_set(int64_t sym, ray_t* val) {
    if (env_refuses(sym)) return RAY_ERR_NOUPDATE;
    if (!val) return q_env_unbind(sym);
    env_name_t nm;
    if (!env_name(sym, &nm)) return RAY_ERR_DOMAIN;
    if (nm.kind == EN_ABS && nm.n > 2 && SEG(&nm, 0) == Q_SYM_Z) {
        sym = q_env_module_name(sym);
        if (!env_name(sym, &nm)) return RAY_ERR_DOMAIN;
    }
    ray_t* le = env_pq_hook(&nm);
    if (le) ray_release(le);                 /* the load displayed it; the write itself still lands */
    ray_err_t e;
    if (nm.kind == EN_ROOT) e = env_root_splat(val);
    else {
        ray_t* old = NULL;
        e = env_put(sym, val, 0, &old);
        if (e == RAY_OK) {
            q_view_on_global_set(sym);       /* invalidation + .z.vs */
            if (old || q_provider_carrier_is(val)) e = env_link(sym, old, val);
        }
        if (old) ray_release(old);
    }
    if (e == RAY_OK && q_registry_sealed()) env_claim(sym, &nm);   /* the core files' writes are not the user's */
    if (e == RAY_OK) q_comment_on_global_set(sym, val);
    return e;
}

/* q_env_err — see q_env.h. */
ray_t* q_env_err(ray_err_t e) {
    if (e == RAY_ERR_NOUPDATE && g_refused < 0) return q_err(QE_NOUPDATE);
    if (e == RAY_ERR_NOUPDATE) {
        int64_t ns = 0, full = q_env_fullname(g_refused, &ns);
        ray_t* fs = ray_sym_str(full);                          /* borrowed */
        ray_t* nss = ray_sym_str(ns);                           /* borrowed */
        const char* f = fs ? ray_str_ptr(fs) : "";
        size_t fn = fs ? ray_str_len(fs) : 0, cut = fn;
        while (cut && f[cut - 1] != '.') cut--;
        char msg[600];
        int k = snprintf(msg, sizeof msg, "noupdate: `%.*s `%.*s", nss ? (int)ray_str_len(nss) : 0,
                         nss ? ray_str_ptr(nss) : "", (int)(fn - cut), f + cut);
        ray_t* why = ray_charv(msg, k < (int)sizeof msg ? k : (int)sizeof msg - 1);
        ray_t* err = q_err_signal(QE_NOUPDATE, why);
        if (why && !RAY_IS_ERR(why)) ray_release(why);
        return err;
    }
    if (e == RAY_ERR_NYI)  return q_err(QE_NYI);
    if (e == RAY_ERR_TYPE) return q_err(QE_TYPE);
    return q_err(QE_ASSIGN);
}

ray_err_t q_env_unbind(int64_t sym) {
    if (env_refuses(sym)) return RAY_ERR_NOUPDATE;
    env_name_t nm;
    if (!env_name(sym, &nm)) return RAY_ERR_TYPE;
    ray_err_t e = RAY_OK;
    ray_t* old = NULL;
    int64_t segs[ENV_SEG_MAX];
    int k = env_segs_of(&nm, segs);
    if (k > 0) {
        ray_t** home = env_home(nm.kind, segs, &k, 0);
        if (home && env_locked(home, segs, k, NULL)) e = RAY_ERR_DOMAIN;
        else if (home) {
            ray_t* holder = *home;
            for (int i = 0; holder && i < k - 1; i++)
                holder = ray_dict_probe_sym_borrowed(holder, segs[i]);
            if (holder && ray_dict_find_sym(holder, segs[k - 1]) >= 0) {
                ray_t* key = ray_sym(segs[k - 1]);
                if (!key || RAY_IS_ERR(key)) {
                    if (key) ray_release(key);
                    e = RAY_ERR_OOM;
                } else {
                    old = env_carrier_of(holder, segs[k - 1]);
                    ray_retain(holder);
                    ray_t* nd = ray_dict_remove(holder, key);
                    ray_release(key);
                    if (!nd || RAY_IS_ERR(nd)) {
                        if (nd) ray_release(nd);
                        e = RAY_ERR_TYPE;
                    } else if (k == 1) {
                        ray_release(*home);
                        *home = nd;
                    } else {
                        e = env_store(home, segs, k - 1, nd, NULL);
                        ray_release(nd);
                    }
                }
            }
        }
    }
    if (e == RAY_OK) {
        q_view_on_global_unbind(sym);   /* dependents go pending */
        if (old) e = q_provider_unlink(q_env_fullname(sym, NULL), old);
    }
    if (old) ray_release(old);
    return e;
}

/* ---- the handle lane (q_env.h): the ordinary env operations forced to ROOT scope, because a handle names a global ---- */

/* the node a relative name's write LANDS on under `\d .ns` — ctx_reroot's read twin, so read-name == write-name
 * by construction; a dotted name and the root context read as q_env_get */
static ray_t* env_addr_get(int64_t sym, int load) {
    env_name_t e;
    if (!env_name(sym, &e)) return NULL;
    if (!ENV_DEPTH || e.kind != EN_PLAIN) return env_get(sym, load);
    ray_t* v = ctx_home();
    for (int i = 0; v && i < e.n; i++) v = ray_dict_probe_sym_borrowed(v, SEG(&e, i));
    return v;
}

static ray_t* env_handle_addr(int64_t sym, int load) {
    env_scope_t sc = env_scope_as(0, 0);
    ray_t* v = env_addr_get(sym, load);
    env_scope_restore(&sc);
    return v;
}

ray_t* q_env_handle_get(int64_t sym)  { return env_handle_addr(sym, 1); }
ray_t* q_env_handle_peek(int64_t sym) { return env_handle_addr(sym, 0); }

ray_t* q_env_handle_resolve(int64_t sym) {
    env_scope_t sc = env_scope_as(0, 0);
    int32_t floor = q_env_frame_floor(-1);      /* a handle names a global: no local shadows it */
    ray_t* v = q_env_resolve(q_env_fullname(sym, NULL));
    q_env_frame_floor(floor);
    env_scope_restore(&sc);
    return v;
}

ray_err_t q_env_handle_set(int64_t sym, ray_t* val) {
    env_scope_t sc = env_scope_as(0, 0);
    ray_err_t e = q_env_set(sym, val);
    env_scope_restore(&sc);
    return e;
}

int q_env_handle_take(int64_t sym, ray_t* cur) {
    if (!cur || env_refuses(sym)) return 0;
    env_scope_t sc = env_scope_as(0, 0);
    int r = env_addr_get(sym, 0) == cur && q_env_bind(sym, RAY_NULL_OBJ) == RAY_OK;
    env_scope_restore(&sc);
    return r;
}

ray_err_t q_env_handle_settle(int64_t sym, int stole, ray_t* val) {
    env_scope_t sc = env_scope_as(0, 0);
    ray_err_t e = q_env_settle(sym, stole, val);
    env_scope_restore(&sc);
    return e;
}

ray_err_t q_env_handle_bind(int64_t sym, ray_t* val) {
    env_scope_t sc = env_scope_as(0, 0);
    ray_err_t e = q_env_bind(sym, val);
    env_scope_restore(&sc);
    return e;
}

/* A top-level namespace is one by POSITION, as the root is by identity: `delete from `.ns` leaves it unmarked. */
static int env_is_ns_named(int64_t sym, ray_t* v) {
    env_name_t nm;
    if (env_is_ns(v)) return 1;
    return v && v->type == RAY_DICT && env_name(sym, &nm) && nm.kind == EN_ABS && nm.n == 1;
}

int q_env_ns_exists(int64_t path_sym) { return env_is_ns_named(path_sym, q_env_peek(path_sym)); }

ray_t* q_env_ns_member(int64_t ns_sym, int64_t member) {
    ray_t* d = q_env_get(ns_sym);
    return d && d->type == RAY_DICT ? ray_dict_probe_sym_borrowed(d, member) : NULL;
}

ray_err_t q_env_ns_unmark(int64_t path_sym) {
    ray_t* v = q_env_peek(path_sym);
    if (v == env_root || !env_is_ns(v)) return RAY_OK;
    ray_t* key = ray_sym(env_marker());
    if (!key || RAY_IS_ERR(key)) {
        if (key) ray_release(key);
        return RAY_ERR_OOM;
    }
    ray_retain(v);
    ray_t* d = ray_dict_remove(v, key);
    ray_release(key);
    if (!d || RAY_IS_ERR(d)) {
        if (d) ray_release(d);
        return RAY_ERR_OOM;
    }
    ray_err_t e = q_env_set(path_sym, d);
    ray_release(d);
    return e;
}

ray_t* q_env_ns_view(int64_t path_sym) {
    ray_t* v = q_env_get(path_sym);
    if (!v || v->type != RAY_DICT) return NULL;
    ray_retain(v);
    return v;
}

/* ---- local frames ---- */

typedef struct {
    int64_t* keys;
    ray_t**  vals;
    int32_t  n, cap;
    uint8_t  barrier;
    int32_t  saved_view;
    int32_t  nslot;             /* vals[0..nslot) are a lambda's slots, named by tab and never by keys */
    const int64_t* tab;
    ray_t*   watch;
    int64_t  keys_in[ENV_FRAME_INLINE];
    ray_t*   vals_in[ENV_FRAME_INLINE];
} frame_t;

static _Thread_local frame_t* g_frames;
static _Thread_local int32_t g_fdepth, g_fcap;
static _Thread_local int32_t g_fview = Q_ENV_FRAME_VIEW_OFF;
static _Thread_local int32_t g_ffloor;
static _Thread_local int64_t g_watch_hits;

int32_t q_env_frame_depth(void) { return g_fdepth; }

/* A lambda's name -> slot table: a header, the q_symmap cells of its name -> slot map, then the final slot of each
 * declared name.  The names are the params then the locals, one slot each; a name declared twice answers by its
 * LAST slot, and the table says it has one (SLOT_DUP). */
enum { SLOT_MASK, SLOT_NPARAM, SLOT_COUNT, SLOT_DUP, SLOT_HDR };

static inline int32_t slot_of(const int64_t* t, int64_t sym) {
    return (int32_t)q_symmap_cell((const q_symcell_t*)(t + SLOT_HDR), (uint64_t)t[SLOT_MASK], sym)->ord;
}

ray_t* q_env_frame_slots_new(ray_t* params, ray_t* locals) {
    int64_t np = params ? q_count(params) : 0, n = np + (locals ? q_count(locals) : 0), cap = 2;
    while (cap < 2 * n) cap *= 2;
    int64_t len = SLOT_HDR + 2 * cap + n;
    ray_t* tab = ray_vec_new(RAY_I64, len);
    if (!tab || RAY_IS_ERR(tab)) return tab;
    tab->len = len;
    int64_t* t = ray_data(tab);
    t[SLOT_MASK] = cap - 1;
    t[SLOT_NPARAM] = np;
    t[SLOT_COUNT] = n;
    t[SLOT_DUP] = 0;
    q_symcell_t* cell = (q_symcell_t*)(t + SLOT_HDR);
    memset(cell, 0xff, (size_t)cap * sizeof *cell);
    int64_t* last = t + SLOT_HDR + 2 * cap;
    for (int64_t i = 0; i < n; i++) {
        int64_t sym = i < np ? ray_vec_get_sym_id(params, i) : ray_vec_get_sym_id(locals, i - np);
        q_symcell_t* b = q_symmap_cell(cell, (uint64_t)(cap - 1), sym);
        if (b->sym == sym) t[SLOT_DUP] = 1;
        *b = (q_symcell_t){ sym, i };
        last[i] = sym;
    }
    for (int64_t i = 0; i < n; i++) last[i] = slot_of(t, last[i]);
    return tab;
}

int32_t q_env_frame_floor(int32_t floor) {
    int32_t prev = g_ffloor;
    g_ffloor = floor < 0 ? g_fdepth : floor;
    return prev;
}

int32_t q_env_frame_view(int32_t depth) {
    int32_t prev = g_fview;
    g_fview = depth;
    return prev;
}

static frame_t* frame_push(int barrier) {
    if (g_fdepth >= ENV_FRAME_MAX) return NULL;
    if (g_fdepth == g_fcap) {
        int32_t nc = g_fcap ? g_fcap * 2 : 32;
        frame_t* nf = (frame_t*)ray_sys_alloc(sizeof(frame_t) * (size_t)nc);
        if (!nf) return NULL;
        if (g_fdepth) memcpy(nf, g_frames, sizeof(frame_t) * (size_t)g_fdepth);
        /* re-point inline storage: frames moved */
        for (int32_t i = 0; i < g_fdepth; i++) {
            if (g_frames[i].keys == g_frames[i].keys_in) nf[i].keys = nf[i].keys_in;
            if (g_frames[i].vals == g_frames[i].vals_in) nf[i].vals = nf[i].vals_in;
        }
        if (g_frames) ray_sys_free(g_frames);
        g_frames = nf; g_fcap = nc;
    }
    frame_t* f = &g_frames[g_fdepth++];
    f->keys = f->keys_in;
    f->vals = f->vals_in;
    f->cap = ENV_FRAME_INLINE;
    f->n = 0;
    f->barrier = (uint8_t)(barrier != 0);
    f->nslot = 0;
    f->tab = NULL;
    f->watch = NULL;
    f->saved_view = g_fview;
    g_fview = Q_ENV_FRAME_VIEW_OFF;
    return f;
}

ray_err_t q_env_frame_push(int barrier) { return frame_push(barrier) ? RAY_OK : RAY_ERR_OOM; }

static void slot_put(ray_t** slot, ray_t* val) {
    ray_retain_inline(val);
    if (*slot) ray_release(*slot);
    *slot = val;
}

static ray_err_t frame_reserve(frame_t* f, int32_t cap) {
    int64_t* nk = (int64_t*)ray_sys_alloc(sizeof(int64_t) * (size_t)cap);
    ray_t**  nv = (ray_t**)ray_sys_alloc(sizeof(ray_t*) * (size_t)cap);
    if (!nk || !nv) {
        if (nk) ray_sys_free(nk);
        if (nv) ray_sys_free(nv);
        return RAY_ERR_OOM;
    }
    memcpy(nk, f->keys, sizeof(int64_t) * (size_t)f->n);
    memcpy(nv, f->vals, sizeof(ray_t*) * (size_t)f->n);
    if (f->keys != f->keys_in) ray_sys_free(f->keys);
    if (f->vals != f->vals_in) ray_sys_free(f->vals);
    f->keys = nk; f->vals = nv; f->cap = cap;
    return RAY_OK;
}

ray_err_t q_env_frame_push_slots(ray_t* tab, ray_t** args, int64_t nargs) {
    const int64_t* t = ray_data(tab);
    int64_t nparam = t[SLOT_NPARAM], nslot = t[SLOT_COUNT];
    frame_t* f = frame_push(1);
    if (!f) return RAY_ERR_LIMIT;
    if (nslot > ENV_FRAME_INLINE && frame_reserve(f, (int32_t)nslot) != RAY_OK) {
        q_env_frame_pop();
        return RAY_ERR_OOM;
    }
    ray_t** v = f->vals;
    if (RAY_UNLIKELY(t[SLOT_DUP])) {
        const int64_t* last = t + SLOT_HDR + 2 * (t[SLOT_MASK] + 1);
        memset(v, 0, sizeof(ray_t*) * (size_t)nslot);
        for (int64_t i = 0; i < nargs; i++) slot_put(&v[last[i]], args[i]);
        for (int64_t i = nparam; i < nslot; i++) slot_put(&v[last[i]], env_local_seed);
    } else {
        for (int64_t i = 0; i < nargs; i++) { ray_retain_inline(args[i]); v[i] = args[i]; }
        for (int64_t i = nargs; i < nparam; i++) v[i] = NULL;
        for (int64_t i = nparam; i < nslot; i++) { ray_retain_inline(env_local_seed); v[i] = env_local_seed; }
    }
    f->n = f->nslot = (int32_t)nslot;
    f->tab = t;
    return RAY_OK;
}

void q_env_frame_pop(void) {
    if (g_fdepth <= 0) return;
    frame_t* f = &g_frames[--g_fdepth];
    g_fview = f->saved_view;
    for (int32_t i = 0; i < f->n; i++)
        if (f->vals[i]) ray_release_inline(f->vals[i]);
    if (f->keys != f->keys_in) ray_sys_free(f->keys);
    if (f->vals != f->vals_in) ray_sys_free(f->vals);
}

/* the frame local writes and reads address: the top one, or the debugger cursor's (NULL: no frame) */
static frame_t* local_frame(void) {
    if (g_fdepth <= 0 || g_fview == Q_ENV_FRAME_VIEW_NONE) return NULL;
    return &g_frames[g_fview >= 0 && g_fview < g_fdepth - 1 ? g_fview : g_fdepth - 1];
}

static inline int32_t frame_find(const frame_t* f, int64_t sym) {
    if (f->tab) {
        int32_t s = slot_of(f->tab, sym);
        if (s >= 0) return s;
    }
    for (int32_t i = f->nslot; i < f->n; i++)
        if (f->keys[i] == sym) return i;
    return -1;
}

ray_err_t q_env_local_set(int64_t sym, ray_t* val) {
    frame_t* f = local_frame();
    if (!f) return q_env_set(sym, val);
    int32_t at = frame_find(f, sym);
    if (at >= 0) {
        slot_put(&f->vals[at], val);
        return RAY_OK;
    }
    if (f->n == f->cap && frame_reserve(f, f->cap * 2) != RAY_OK) return RAY_ERR_OOM;
    f->keys[f->n] = sym;
    ray_retain_inline(val);
    f->vals[f->n] = val;
    f->n++;
    return RAY_OK;
}

ray_t* q_env_local_get(int64_t sym) {
    frame_t* f = local_frame();
    if (!f) return NULL;
    int32_t at = frame_find(f, sym);
    return at >= 0 ? f->vals[at] : NULL;
}

int q_env_local_take(int64_t sym, ray_t* cur) {
    frame_t* f = local_frame();
    if (!f || !cur) return 0;
    int32_t at = frame_find(f, sym);
    if (at < 0 || f->vals[at] != cur) return 0;
    f->vals[at] = RAY_NULL_OBJ;                 /* the singleton is retain-free */
    ray_release(cur);
    return 1;
}

/* `skip_scopes` stops ABOVE the first lambda scope (a barrier frame): no local ever carries a dotted spelling
 * (q_eval.c write_is_local refuses one), so a dotted name is global by construction and a parameter must not
 * shadow it — `{[a;i;b] i.gl[a;1]}` means the global `i.gl`.  qSQL column scopes are barrier-FREE and stay
 * visible, so `sym.name` foreign-key notation still reads a column. */
static ray_t* frames_lookup_at(int64_t sym, int skip_scopes) {
    if (g_fview == Q_ENV_FRAME_VIEW_NONE) return NULL;
    int32_t top = g_fdepth - 1;
    if (g_fview >= 0 && g_fview < top) top = g_fview;
    for (int32_t d = top; d >= g_ffloor; d--) {
        frame_t* f = &g_frames[d];
        if (skip_scopes && f->barrier) break;
        int32_t at = frame_find(f, sym);
        if (at >= 0) return f->vals[at];
        for (int64_t i = 0, n = f->watch ? q_count(f->watch) : 0; i < n; i++)
            if (ray_vec_get_sym_id(f->watch, i) == sym) { g_watch_hits++; break; }
        if (f->barrier) break;
    }
    return NULL;
}

void q_env_frame_watch(ray_t* names) {
    if (g_fdepth > 0 && !g_frames[g_fdepth - 1].tab)
        g_frames[g_fdepth - 1].watch = names && names->type == RAY_SYM ? names : NULL;
}

int64_t q_env_frame_watch_hits(void) { return g_watch_hits; }

/* a running lambda's own frame answers by one probe, miss included: it is a barrier, and it holds nothing but its
 * slots until a name is written beside them */
static inline ray_t* frames_lookup(int64_t sym) {
    if (g_fview == Q_ENV_FRAME_VIEW_OFF && g_fdepth > g_ffloor) {
        const frame_t* f = &g_frames[g_fdepth - 1];
        if (f->tab && f->n == f->nslot) {
            int32_t s = slot_of(f->tab, sym);
            return s >= 0 ? f->vals[s] : NULL;
        }
    }
    return frames_lookup_at(sym, 0);
}

/* ---- resolution ---- */

/* successive per-segment indexing off a borrowed base: dict/table probe,
 * linked-column deref (errors surface).  A trailing dot walks the empty segment: `k.` is k[`].
 * Owned result. */
static ray_t* walk_segs(ray_t* v, const env_name_t* e, int pos) {
    int fresh = 0;
    while (v && pos < e->n) {
        if (q_view_is(v)) {                  /* "Views do not support dot notation" */
            if (fresh) ray_release(v);
            return q_err(QE_NYI);
        }
        int64_t seg = SEG(e, pos);
        ray_t* next = NULL;
        int next_fresh = 0;
        /* referential deref first — FK enums and link columns gather from
         * their q-env target (q_enum_deref); ray_link_deref stays as the
         * rayfall-env fallback for links whose target lives only there */
        next = q_enum_deref(v, seg);
        if (!next && ray_link_has(v)) next = ray_link_deref(v, seg);
        if (!next) next = q_splay_deferred_col(v, seg);   /* `t.a` on a deferred table: that column, mapped */
        if (next && RAY_IS_ERR(next)) {
            if (fresh) ray_release(v);
            return next;
        }
        next_fresh = (next != NULL);
        if (!next) next = ray_container_probe_sym(v, seg);
        if (fresh) ray_release(v);
        v = next;
        fresh = next_fresh;
        pos++;
    }
    if (!v) return NULL;
    if (!fresh) ray_retain(v);
    return v;
}

static ray_t* env_resolve_global(int64_t sym, int lib) {
    env_name_t e;
    if (!env_name(sym, &e)) return NULL;
    if (e.kind == EN_ROOT) {
        if (env_root) ray_retain(env_root);
        return env_root;
    }
    if (e.kind == EN_EMPTY || e.kind == EN_BAD) return NULL;
    ray_t* le = env_pq_hook(&e);
    if (le) return le;                       /* the reference answers the load's abort */
    int64_t head = SEG(&e, 0);
    if (head == env_marker()) return NULL;   /* ".."-style names */
    ray_t* base;
    if (e.kind != EN_PLAIN) {
        base = ray_dict_probe_sym_borrowed(e.kind == EN_ABS ? env_ns : env_root, head);
    } else {
        /* an undotted name is its own head, which the caller already looked up */
        base = e.n > 1 || head != sym ? frames_lookup_at(head, e.n > 1) : NULL;
        if (!base) {                                /* a global is BOUND to its context: no root search */
            ray_t* home = ENV_DEPTH ? ctx_home() : env_root;
            if (home) base = ray_dict_probe_sym_borrowed(home, head);
        }
        /* a keyword's bootstrap kernel is the registry's to hand out, never a global's */
        if (!base && !q_registry_is_reserved(head)) base = ray_dict_probe_sym_borrowed(env_boot, head);
    }
    ray_t* r = NULL;
    if (base) {
        if (e.n == 1) { ray_retain(base); r = base; }
        else r = walk_segs(base, &e, 1);
    }
    ray_t* miss = r || !lib ? NULL : env_lib_hook(sym, &e);
    if (miss && !RAY_IS_ERR(miss)) { ray_release(miss); return env_resolve_global(sym, 0); }
    return r ? r : miss;
}

ray_t* q_env_resolve(int64_t sym) {
    ray_t* v = frames_lookup(sym);
    if (!v) return env_resolve_global(sym, 1);
    ray_retain_inline(v);
    return v;
}

/* ---- introspection: rosters and member listings ---- */

int64_t q_env_qualify(int64_t ns_sym, int64_t member_sym) {
    if (!ns_sym) return member_sym;                     /* the root prefixes nothing */
    const char* np; size_t nn;
    ray_t* ns = name_str(ns_sym, &np, &nn);
    if (!ns) return -1;
    if (nn == 1 && np[0] == '.') { ray_release(ns); return member_sym; }
    const char* mp; size_t mn;
    ray_t* m = name_str(member_sym, &mp, &mn);
    char buf[ENV_NAME_MAX];
    int64_t r = -1;                     /* refusal: never a valid sym id */
    if (m && nn + 1 + mn < sizeof buf) {
        memcpy(buf, np, nn);
        buf[nn] = '.';
        memcpy(buf + nn + 1, mp, mn);
        r = ray_sym_intern_runtime(buf, nn + 1 + mn);
    }
    if (m) ray_release(m);
    ray_release(ns);
    return r;
}

/* Inlined into both doors, so the global-set path runs the same code it always did. */
static inline int64_t env_fullname(int64_t ctx, int64_t sym, int64_t* ns) {
    const char* p; size_t n;
    ray_t* s = name_str(sym, &p, &n);
    int64_t full = sym;
    if (s) {
        if (n > 0 && p[0] != '.') {
            int64_t q = q_env_qualify(ctx, sym);
            if (q >= 0) full = q;
        }
        ray_release(s);
    }
    if (ns) {
        size_t cut = 0;
        ray_t* f = name_str(full, &p, &n);
        if (f) {
            for (size_t i = 0; i < n; i++) if (p[i] == '.') cut = i;
            *ns = cut > 0 ? ray_sym_intern_runtime(p, cut)
                          : ray_sym_intern_runtime(".", 1);
            ray_release(f);
        } else {
            *ns = ray_sym_intern_runtime(".", 1);
        }
    }
    return full;
}

/* q_env_fullname — see q_env.h. */
int64_t q_env_fullname(int64_t sym, int64_t* ns) { return env_fullname(ENV_CTX, sym, ns); }
int64_t q_env_fullname_in(int64_t ctx, int64_t sym, int64_t* ns) { return env_fullname(ctx, sym, ns); }

static int env_kind_match(q_env_ns_kind_t kind, ray_t* v) {
    switch (kind) {
    case Q_ENV_NS_FNS:    return q_type_is_fn(v) && !q_view_is(v);   /* views: `\b` only */
    case Q_ENV_NS_TABLES: return q_type_is_table(v) || q_type_is_keyed(v) || q_provider_carrier_is(v);
    default:              return !q_type_is_fn(v);   /* `\v` keeps tables */
    }
}

int q_env_ident_ok(const char* p, size_t len) {
    if (len == 0) return 0;
    if (!((p[0] >= 'a' && p[0] <= 'z') || (p[0] >= 'A' && p[0] <= 'Z')))
        return 0;
    for (size_t i = 1; i < len; i++) {
        char c = p[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_'))
            return 0;
    }
    return 1;
}

/* A segment below the first may open with a digit: a module's namespace is `.m.a.0b` (ref/dotm.md). */
int q_env_ctx_ok(const char* p, size_t len) {
    int depth = 0;
    for (size_t i = 0; i <= len; ) {
        size_t e = i, lead = i && e < len && p[e] >= '0' && p[e] <= '9';
        while (e < len && p[e] != '.') e++;
        if (++depth > ENV_CTX_MAX || !q_env_ident_ok(p + i + lead, e - i - lead)) return 0;
        i = e + 1;
    }
    return 1;
}

/* A module's namespace is `.m.a` then its `0`-led segments; a `\d .z.m.x` below it is not a module of its own. */
static int64_t env_module_root(int64_t ctx) {
    const char* p; size_t n;
    ray_t* s = ctx ? name_str(ctx, &p, &n) : NULL;
    if (!s) return ctx;
    int mod = n > 3 && !memcmp(p, ".m.", 3);
    size_t e = 3;
    while (mod && e < n && p[e] != '.') e++;
    while (mod && e + 1 < n && p[e + 1] == '0')
        for (e++; e < n && p[e] != '.'; e++) {}
    int64_t root = mod && e < n ? ray_sym_intern_runtime(p, e) : ctx;
    ray_release(s);
    return root;
}

int64_t q_env_module_ctx(void) {
    ray_t* lam = q_eval_apply_frame_depth() > 0 ? q_dbg_self() : NULL, *ctx = NULL;
    if (!lam) return env_module_root(ENV_CTX);
    q_eval_apply_lambda_parts(lam, NULL, NULL, &ctx);
    ray_release(lam);
    return ctx ? env_module_root(ctx->i64) : 0;
}

int64_t q_env_module_name(int64_t sym) {
    const char* p; size_t n;
    ray_t* s = name_str(sym, &p, &n);
    if (!s) return sym;
    int64_t ctx = q_env_module_ctx();
    if (!ctx) ctx = ray_sym_intern_runtime(".", 1);
    int mod = n >= 4 && !memcmp(p, ".z.", 3) && (p[3] | 32) == 'm';
    if (mod && n == 4) sym = ctx;
    else if (mod && n > 5 && p[4] == '.') sym = q_env_qualify(ctx, ray_sym_intern_runtime(p + 5, n - 5));
    ray_release(s);
    return sym;
}

int q_env_name_cmp(const void* a, const void* b) {
    const char* pa; size_t la;
    const char* pb; size_t lb;
    ray_t* sa = name_str(*(const int64_t*)a, &pa, &la);
    ray_t* sb = name_str(*(const int64_t*)b, &pb, &lb);
    int c = 0;
    if (sa && sb) {
        c = memcmp(pa, pb, la < lb ? la : lb);
        if (!c) c = (la > lb) - (la < lb);
    }
    if (sa) ray_release(sa);
    if (sb) ray_release(sb);
    return c;
}

/* d's own names as a fresh sym vector, the marker never among them.  MEMBERS
 * are picked by value kind and sorted (`\v` `\f` `\a`); the NAMESPACE roster
 * keeps creation order and drops `z` (q_env_ns_roster decides it) plus `duckdb`
 * (C-bound bridge ns — kdb has no counterpart, so `key `` ` `` stays kdb-shaped). */
static ray_t* env_dict_names(ray_t* d, q_env_ns_kind_t kind, int members) {
    ray_t* dk = ray_dict_keys(d);
    ray_t* dv = ray_dict_vals(d);
    int64_t n = q_count(d);
    if (!dk || dk->type != RAY_SYM || !dv || dv->type != RAY_LIST) return NULL;
    int64_t* sel = (int64_t*)ray_sys_alloc(sizeof(int64_t) * (size_t)(n > 0 ? n : 1));
    if (!sel) return NULL;
    ray_t** vs = (ray_t**)ray_data(dv);
    int64_t m = 0;
    int64_t marker = env_marker(), zed = Q_SYM_Z;
    int64_t duck = ray_sym_intern_runtime("duckdb", 6);
    for (int64_t i = 0; i < n; i++) {
        int64_t id = ray_read_sym(ray_data(dk), i, RAY_SYM, dk->attrs);
        if (id == marker) continue;
        int keep = members ? env_kind_match(kind, vs[i])
                           : (vs[i] && vs[i]->type == RAY_DICT && id != zed && id != duck);
        if (keep) sel[m++] = id;
    }
    if (members) qsort(sel, (size_t)m, sizeof *sel, q_env_name_cmp);
    ray_t* out = ray_sym_vec_new(RAY_SYM_W64, m > 0 ? m : 1);
    for (int64_t i = 0; i < m && out && !RAY_IS_ERR(out); i++)
        out = ray_vec_append(out, &sel[i]);
    ray_sys_free(sel);
    return out;
}

ray_t* q_env_ns_names(int64_t ns_sym, q_env_ns_kind_t kind) {
    ray_t* d = ns_sym ? q_env_get(ns_sym) : env_root;
    if (!env_is_ns_named(ns_sym, d)) return NULL;
    return env_dict_names(d, kind, 1);
}

ray_t* q_env_ns_roster(void) {
    ray_t*  out = env_ns ? env_dict_names(env_ns, Q_ENV_NS_VARS, 0) : NULL;
    ray_t*  zk  = q_dotz_user_keys();
    int64_t zed = Q_SYM_Z;
    if (!zk || !out || RAY_IS_ERR(out)) {
        if (zk) ray_release(zk);
        return out;
    }
    if (RAY_IS_ERR(zk)) {
        ray_release(out);
        return zk;
    }
    ray_release(zk);
    return ray_vec_append(out, &zed);
}

/* ---- lifecycle + context ---- */

void q_env_ctx_set(int64_t ns_sym) {
    if (ns_sym == g_ctx) return;
    g_ctx = ns_sym;
    ctx_path_of(ns_sym, &g_ctx_path);
}

int64_t q_env_ctx(void) { return g_ctx; }

int64_t q_env_scope(int64_t scope) {
    int64_t prev = g_scoped ? g_scope : Q_ENV_SCOPE_SESSION;
    if (scope == prev) return prev;         /* a same-namespace call derives no path */
    g_scoped = scope != Q_ENV_SCOPE_SESSION;
    g_scope = g_scoped ? scope : 0;
    ctx_path_of(g_scope, &g_scope_path);
    return prev;
}

int64_t q_env_scope_ctx(void) { return ENV_CTX; }

ray_err_t q_env_init(void) {
    if (env_root) return RAY_OK;
    env_root = env_dict(0);
    env_ns   = env_marker_dict();
    env_boot = env_marker_dict();
    env_local_seed = ray_list_new(0);
    if (env_local_seed && RAY_IS_ERR(env_local_seed)) env_local_seed = NULL;
    if (!env_root || !env_ns || !env_boot || !env_local_seed) {
        q_env_destroy();
        return RAY_ERR_OOM;
    }
    return RAY_OK;
}

void q_env_destroy(void) {
    while (g_fdepth > 0) q_env_frame_pop();
    if (g_frames) { ray_sys_free(g_frames); g_frames = NULL; g_fcap = 0; }
    g_fview = Q_ENV_FRAME_VIEW_OFF;
    if (env_root) { ray_release(env_root); env_root = NULL; }
    if (env_ns)   { ray_release(env_ns);   env_ns   = NULL; }
    if (env_boot) { ray_release(env_boot); env_boot = NULL; }
    if (env_local_seed) { ray_release(env_local_seed); env_local_seed = NULL; }
    for (int i = 0; i < g_nnat; i++) ray_release(g_natives[i].fn);
    if (g_natives) ray_sys_free(g_natives);
    g_natives = NULL;
    g_nnat = g_natcap = 0;
    names_free();
    g_ctx = g_scope = g_scoped = 0;
    g_ctx_path.n = g_scope_path.n = 0;
}

/* q `nam set y` (ref/get.md) — assign a global through a symbol handle.  It is
 * `:`-identical by construction: the file handle is the ONE thing a
 * source-level assignment cannot spell.  This wrapper keeps ONLY the
 * name-vs-path classification (env knowledge); every path-shaped target —
 * `:f, the (file;lbs;alg;lvl) compression form, the (dir;sympath) domain
 * overload — goes to q_io_set, which owns the on-disk-format classification.
 * Returns the handle (kdb returns nam). */
ray_t* q_setg_wrap(ray_t* x, ray_t* y) {
    if (x && x->type == -RAY_SYM && !q_io_is_fsym(x)) {
        ray_t* s = ray_sym_str(x->i64);
        if (!s || ray_str_len(s) == 0) {   /* the empty sym is neither name nor path */
            if (s) ray_release(s);
            return q_err(QE_TYPE);
        }
        ray_release(s);
        ray_err_t err = q_env_handle_set(x->i64, y);
        if (err != RAY_OK) return q_env_err(err);
        ray_retain(x);
        return x;
    }
    return q_io_set(x, y);
}
