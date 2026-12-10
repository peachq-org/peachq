// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* q_pattern — see q_pattern.h. */
#include "qlang/q_count.h"
#include <string.h>
#include "qlang/eval/q_pattern.h"
#include "qlang/eval/q_eval.h"      /* q_eval — a constant's value, a filter's function; q_eval_apply_value */
#include "qlang/parse/q_parse.h"    /* q_parse_assign_head — the `p:f` and `:f` heads */
#include "qlang/base/q_err.h"
#include "qlang/base/q_type.h"      /* q_type_of_char, q_type_is_iter, the hole */
#include "qlang/q_builtins.h"       /* q_builtins_type_num */
#include "qlang/q_prim.h"           /* q_match_rec, q_list_collapse */
#include "qlang/q_registry.h"       /* the list constructor, `!`, flip and compose values */
#include "qlang/ops/q_index.h"      /* q_index_elem_at */

typedef enum { PAT_NONE, PAT_NULL, PAT_NAME, PAT_CONST, PAT_LIST, PAT_DICT, PAT_FLIP, PAT_FILTER } pat_kind_t;

static ray_t* verb(const char* name, q_valence_t valence) {
    return q_registry_lookup_name(name, strlen(name), valence);
}

/* The parser's target trees: an elided item is the hole, a name a sym atom, a list pattern wears the list
 * constructor, a dictionary is (!;keys;values), a table the flip of one, `p:f` is (:;p;f) and `:f` is (::;f); every
 * other leaf the evaluator reads as itself is a constant, a function too (q 5: `{[(count;b)] b}[(1;2)]` is 'match)
 * — so not a bare symbol list, which is an application.  ab takes the sub-patterns of a dictionary (keys, values),
 * a flip and a filter (pattern, function). */
static pat_kind_t pat_kind(ray_t* p, ray_t** ab) {
    if (!p) return PAT_NONE;
    if (Q_IS_HOLE(p)) return PAT_NULL;
    if (p->type == -RAY_SYM) return PAT_NAME;
    if (p->type == RAY_SYM) return q_count(p) == 1 ? PAT_CONST : PAT_NONE;
    if (p->type != RAY_LIST) return PAT_CONST;
    int64_t n = q_count(p);
    ray_t** e = (ray_t**)ray_data(p);
    if (n == 0) return PAT_CONST;
    if (!e[0]) return PAT_NONE;
    if (n == 1) return PAT_CONST;
    ray_t* h = e[0];
    if (h == q_registry_list_value()) return PAT_LIST;
    ab[0] = e[1];
    ab[1] = n > 2 ? e[2] : NULL;
    /* a function written after a head is composed onto it, not applied: `:1+` is (';::;1+) and `([k:;j:p])`
     * (';(!;keys);values), so a composition reads as the application it stands for */
    if (n == 3 && h == q_registry_compose_value()) {
        int partial = e[1] && e[1]->type == RAY_LIST && q_count(e[1]) == 2;
        h = partial ? ((ray_t**)ray_data(e[1]))[0] : e[1];
        ab[0] = partial ? ((ray_t**)ray_data(e[1]))[1] : e[2];
        ab[1] = partial ? e[2] : NULL;
    }
    if (!ab[1]) {
        if (h == verb("flip", Q_MONADIC)) return PAT_FLIP;
        /* a leading `:` is the `::` head, and inside a lambda the node an early return has; `p:` is p with an empty
         * filter (q 5 parses `{[a:] a}`, q-lint names.cases:1480), a function before it refused (names.cases:434) */
        q_assign_head_t ah = q_parse_assign_head(h, NULL, NULL);
        int lead = ah == Q_HEAD_GLOBAL || (h->type == -RAY_CHARV && h->u8 == ':');
        if (!lead && (ah != Q_HEAD_ASSIGN || q_eval_apply_is_fn(ab[0]))) return PAT_NONE;
        ab[1] = lead ? ab[0] : Q_HOLE_OBJ;
        if (lead) ab[0] = Q_HOLE_OBJ;
        return PAT_FILTER;
    }
    if (n != 3) return PAT_NONE;
    if (h == verb("!", Q_DYADIC)) return PAT_DICT;
    return q_parse_assign_head(h, NULL, NULL) == Q_HEAD_ASSIGN ? PAT_FILTER : PAT_NONE;
}

/* a pattern's own sub-patterns: a list's items, a dictionary's two sides, what a flip or a filter wraps */
static int64_t pat_subs(ray_t* p, pat_kind_t k, ray_t** ab, ray_t*** subs) {
    *subs = k == PAT_LIST ? (ray_t**)ray_data(p) + 1 : ab;
    return k == PAT_LIST ? q_count(p) - 1 : k == PAT_DICT ? 2 : k == PAT_FLIP || k == PAT_FILTER;
}

int q_pattern_supported(ray_t* pat) {
    ray_t *ab[2] = { NULL, NULL }, **subs;
    pat_kind_t k = pat_kind(pat, ab);
    for (int64_t i = 0, n = pat_subs(pat, k, ab, &subs); i < n; i++)
        if (!q_pattern_supported(subs[i])) return 0;
    return k != PAT_NONE;
}

void q_pattern_names(ray_t* pat, q_pattern_name_fn visit, void* ctx) {
    ray_t *ab[2] = { NULL, NULL }, **subs;
    pat_kind_t k = pat_kind(pat, ab);
    if (k == PAT_NAME) visit(pat->i64, ctx);
    for (int64_t i = 0, n = pat_subs(pat, k, ab, &subs); i < n; i++)
        q_pattern_names(subs[i], visit, ctx);
}

void q_pattern_filters(ray_t* pat, q_pattern_expr_fn visit, void* ctx) {
    ray_t *ab[2] = { NULL, NULL }, **subs;
    pat_kind_t k = pat_kind(pat, ab);
    if (k == PAT_FILTER) visit(ab[1], ctx);
    for (int64_t i = 0, n = pat_subs(pat, k, ab, &subs); i < n; i++)
        q_pattern_filters(subs[i], visit, ctx);
}

ray_t* q_pattern_slot_name(ray_t* pat) {
    ray_t* ab[2] = { NULL, NULL };
    pat_kind_t k = pat_kind(pat, ab);
    return k == PAT_FILTER ? q_pattern_slot_name(ab[0]) : k == PAT_NAME ? pat : NULL;
}

static ray_t* call(const char* name, ray_t* x, ray_t* y) {
    ray_t* args[2] = { x, y };
    return q_eval_apply_concrete(q_eval_apply_value(verb(name, y ? Q_DYADIC : Q_MONADIC), args, y ? 2 : 1));
}

/* call, where own — x or y — is the caller's to give up, and an error in it passes through */
static ray_t* call_own(const char* name, ray_t* x, ray_t* y, ray_t* own) {
    if (RAY_IS_ERR(own)) return own;
    ray_t* r = call(name, x, y);
    ray_release(own);
    return r;
}

/* p matched to the owned part x of a value, an error in x passing through; *same stays set while the match answers
 * x itself, which is while no filter below has changed it */
static ray_t* pat_part(ray_t* p, ray_t* x, ray_t** binds, int* same) {
    if (RAY_IS_ERR(x)) return x;
    ray_t* out = q_pattern_collect(p, x, binds);
    *same = *same && out == x;
    ray_release(x);
    return out;
}

/* what a match of v by its owned parts answers: v itself when no part changed, else the verb `rebuild` of them */
static ray_t* pat_whole(ray_t* v, int same, const char* rebuild, ray_t* x, ray_t* y) {
    ray_t* err = RAY_IS_ERR(x) ? x : y && RAY_IS_ERR(y) ? y : NULL;
    ray_t* r = err ? err : same ? v : call(rebuild, x, y);
    if (r == v) ray_retain(v);
    if (x != err) ray_release(x);
    if (y && y != err) ray_release(y);
    return r;
}

/* the type a type-check symbol or char names — `j is -7, `J is 7, the null symbol 0 (a general list, whose type char
 * is " ": KxSystems/csv csv/util.q:4) — or PAT_NOTYPE when it names none */
enum { PAT_NOTYPE = -128 };
static int pat_type_num(ray_t* f) {
    ray_t* s = f->type == -RAY_SYM ? ray_sym_str(f->i64) : NULL;
    size_t n = s ? ray_str_len(s) : 0;
    char c = f->type == -RAY_CHARV ? (char)f->u8 : s && n <= 1 ? (n ? ray_str_ptr(s)[0] : ' ') : 0;
    if (s) ray_release(s);
    if (c == ' ') return 0;
    int list = c >= 'A' && c <= 'Z';
    int8_t tag = q_type_of_char(list ? (char)(c - 'A' + 'a') : c);
    return !tag ? PAT_NOTYPE : list ? tag : -tag;
}

/* `p:f`: f applied to the value, then p matched to the result; a type check is the filter whose f names a type,
 * exact against q `type` (owner ruling 2026-08-12), and an empty filter checks nothing */
static ray_t* pat_filter(ray_t* p, ray_t* fexpr, ray_t* v, ray_t** binds) {
    if (Q_IS_HOLE(fexpr)) return q_pattern_collect(p, v, binds);
    ray_t* f = q_eval(fexpr);
    if (!f || RAY_IS_ERR(f)) return f ? f : q_err(QE_OOM);
    int tnum = pat_type_num(f);
    ray_t* fv;
    if (tnum != PAT_NOTYPE) fv = q_builtins_type_num(v) == tnum ? (ray_retain(v), v) : q_err(QE_TYPE);
    else fv = q_eval_apply_is_fn(f) ? q_eval_apply_concrete(q_eval_apply_value(f, &v, 1)) : q_err(QE_TYPE);
    ray_release(f);
    if (RAY_IS_ERR(fv)) return fv;
    ray_t* out = q_pattern_collect(p, fv, binds);
    ray_release(fv);
    return out;
}

static ray_t* pat_flip(ray_t* p, ray_t* v, ray_t** binds) {
    if (q_builtins_type_num(v) != 98) return q_err(QE_TYPE);
    int same = 1;
    ray_t* d = pat_part(p, call("flip", v, NULL), binds, &same);
    return pat_whole(v, same, "flip", d, NULL);
}

/* the dictionary pattern (basics/pattern.md:160): the constant keys must all be there and their values match vp,
 * other keys ignored */
static ray_t* pat_select(ray_t* kp, ray_t* vp, ray_t* v, ray_t** binds) {
    ray_t* k = q_eval(kp);
    if (RAY_IS_ERR(k)) return k;
    ray_t* keys = call("key", v, NULL);
    ray_t* in = call_own("in", k, keys, keys);
    ray_t* r = call_own("all", in, NULL, in);
    if (!RAY_IS_ERR(r)) {
        int same = 1;
        ray_t* x = r->b8 ? pat_part(vp, call("@", v, k), binds, &same) : q_err(QE_MATCH);
        ray_release(r);
        ray_retain(k);
        r = pat_whole(v, same, "!", k, x);
        if (!same && !RAY_IS_ERR(r)) r = call_own(",", v, r, r);
    }
    ray_release(k);
    return r;
}

/* A constant key side selects.  A pattern key side is the `!` operator pattern (basics/pattern.md:203): it matches
 * the keys and vp the values, which are a keyed table's two tables. */
static ray_t* pat_dict(ray_t* kp, ray_t* vp, ray_t* v, ray_t** binds) {
    if (q_builtins_type_num(v) != 99) return q_err(QE_TYPE);
    ray_t* ab[2];
    if (pat_kind(kp, ab) == PAT_CONST) return pat_select(kp, vp, v, binds);
    int same = 1;
    ray_t* k = pat_part(kp, call("key", v, NULL), binds, &same);
    if (RAY_IS_ERR(k)) return k;
    ray_t* x = pat_part(vp, call("value", v, NULL), binds, &same);
    return pat_whole(v, same, "!", k, x);
}

/* a table is a list of its rows (basics/pattern.md "List"); an atom or a dictionary has no items to pair */
static ray_t* pat_list(ray_t* pat, ray_t* v, ray_t** binds) {
    if (!q_type_is_iter(v)) return q_err(QE_TYPE);
    int64_t n = q_count(pat) - 1;
    if (q_count(v) != n) return q_err(QE_LENGTH);
    ray_t** e = (ray_t**)ray_data(pat);
    ray_t* outs = ray_list_new(n);
    int same = 1;
    for (int64_t i = 0; i < n; i++) {
        ray_t* out = pat_part(e[i + 1], q_index_elem_at(v, i), binds, &same);
        if (RAY_IS_ERR(out)) { ray_release(outs); return out; }
        outs = ray_list_append(outs, out);
        ray_release(out);
    }
    ray_t* r = same ? v : q_list_collapse(outs);
    if (same) ray_retain(v);
    ray_release(outs);
    return r;
}

ray_t* q_pattern_collect(ray_t* pat, ray_t* v, ray_t** binds) {
    ray_t* ab[2] = { NULL, NULL };
    switch (pat_kind(pat, ab)) {
    case PAT_NONE: return q_err(QE_NYI);
    case PAT_NULL: break;
    case PAT_NAME: {
        ray_t* b = ray_list_append(*binds, pat);
        if (b && !RAY_IS_ERR(b)) b = ray_list_append(*binds = b, v);
        if (!b || RAY_IS_ERR(b)) return b ? b : q_err(QE_OOM);
        *binds = b;
        break;
    }
    case PAT_CONST: {
        ray_t* c = q_eval(pat);
        if (!c || RAY_IS_ERR(c)) return c ? c : q_err(QE_OOM);
        int same = q_match_rec(c, v);
        ray_release(c);
        if (!same) return q_err(QE_MATCH);
        break;
    }
    case PAT_LIST: return pat_list(pat, v, binds);
    case PAT_DICT: return pat_dict(ab[0], ab[1], v, binds);
    case PAT_FLIP: return pat_flip(ab[0], v, binds);
    case PAT_FILTER: return pat_filter(ab[0], ab[1], v, binds);
    }
    ray_retain(v);
    return v;
}
