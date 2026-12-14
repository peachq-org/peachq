// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* ops/q_enum.c — THE enumeration home (kdb 20h; 2026-08-22 enum plan; decls: q_prim.h).
 * i64 positions are the stored truth (domain-NAME sym id at aux 8-15, the link_target
 * pattern); resolution is LAZY through the env as a GLOBAL read (ref/enumerate.md:
 * after `` d[0]:`o `` the enum shows the new symbols while "i"$e is unchanged). */
#include "qlang/q_count.h"
#include "qlang/q_registry_internal.h"
#include "qlang/base/q_err.h"
#include "qlang/base/q_type.h"
#include "qlang/q_env.h"
#include "qlang/io/q_splay.h"     /* q_splay_deferred_col — a deferred foreign-key target */
#include "mem/heap.h"   /* RAY_ATTR_SORTED / HAS_INDEX / HAS_NULLS */
#include "ops/idxop.h"  /* ray_index_drop — a re-stamp sheds the positions' index; _find_row — asked by position */
#include "lang/internal.h" /* ray_concat_fn — the col-append seam's one concat */
#include "lang/eval.h"     /* ray_take_fn */
#include "qlang/ops/q_index.h" /* q_index_at — the one TOTAL gather (resolve, deref) */
#include "qlang/ops/q_dollar.h" /* q_dollar_cast — the one int-family widen (R2 construction) */
#include "table/dict.h"        /* ray_dict_slots — keyed-target halves at deref */
#include "table/sym.h"
#include "core/pardbg.h"
#include "core/runner.h"
#include "qlang/io/q_io.h"     /* q_io_file_path */
#include "qlang/net/q_wirefile.h" /* q_wirefile_domain_extend — the one domain-file writer */
#include <assert.h>
#include <string.h>

int q_enum_is(ray_t* x) {
    return x && !RAY_IS_ERR(x) &&
           (x->type == RAY_ENUM || x->type == -RAY_ENUM);
}

/* The TOP BYTE of the domain slot carries a vouched `s` (0 = none) — the one
 * letter with no index; u/g/p are the positions' index block at aux 0-7.  Sym
 * ids are intern-table indices, far below 2^56; every reader masks, every plain
 * set clears — so a re-stamp DROPS the letter, matching "removed by any operation". */
#define ENUM_ATTR_MASK 0xff00000000000000ULL

/* Slice-aware: slice headers keep parent/offset in aux, so the domain rides the parent. */
int64_t q_enum_domain(ray_t* x) {
    if (x->attrs & RAY_ATTR_SLICE) x = x->slice_parent;
    uint64_t raw;
    memcpy(&raw, x->aux + 8, 8);
    return (int64_t)(raw & ~ENUM_ATTR_MASK);
}

static void enum_set_domain(ray_t* x, int64_t dom) {
    assert(!((uint64_t)dom & ENUM_ATTR_MASK));   /* an id reaching the letter byte is a broken intern */
    memcpy(x->aux + 8, &dom, 8);
}

/* The domain slot's letter of a 20h vector (0 = none; an index's u/g/p is
 * q_attr_letter's).  A slice is an operation result, so it reads unattributed
 * rather than borrowing the parent's letter. */
char q_enum_attr(ray_t* x) {
    if (!x || RAY_IS_ERR(x) || x->type != RAY_ENUM || (x->attrs & RAY_ATTR_SLICE)) return 0;
    uint64_t raw;
    memcpy(&raw, x->aux + 8, 8);
    return (char)(raw >> 56);
}

/* Stamp/clear the letter on an EXCLUSIVELY-OWNED 20h vector (a plain domain
 * set clears it, so any re-stamp is attribute-dropping by policy). */
int q_enum_attr_set(ray_t* x, char letter) {
    if (!x || RAY_IS_ERR(x) || x->type != RAY_ENUM || (x->attrs & RAY_ATTR_SLICE)) return 0;
    uint64_t raw;
    memcpy(&raw, x->aux + 8, 8);
    raw = (raw & ~ENUM_ATTR_MASK) | ((uint64_t)(uint8_t)letter << 56);
    memcpy(x->aux + 8, &raw, 8);
    return 1;
}

/* Re-tag an OWNED i64 value (atom / I64 vector / list of those) as the enum of
 * `dom`.  Consumes v; a shared or sliced vector copies first. */
ray_t* q_enum_stamp(ray_t* v, int64_t dom) {
    if (!v || RAY_IS_ERR(v)) return v;
    if (v->type == -RAY_I64) {
        if (v->rc > 1) { ray_t* c = ray_i64(v->i64); ray_release(v); v = c; }
        if (RAY_IS_ERR(v)) return v;
        v->type = -RAY_ENUM;
        enum_set_domain(v, dom);
        return v;
    }
    if (v->type == RAY_I64 || v->type == RAY_ENUM) {   /* re-stamp allowed: the
                                                        * collapse home builds the
                                                        * 20h vector directly */
        if (v->rc > 1 || (v->attrs & RAY_ATTR_SLICE)) {
            ray_t* c = ray_vec_from_raw(RAY_I64, ray_data(v), q_count(v));
            ray_release(v);
            v = c;
            if (!v || RAY_IS_ERR(v)) return v ? v : q_err(QE_OOM);
        }
        if (ray_index_has(v)) ray_index_drop(&v);
        v->type = RAY_ENUM;
        v->attrs &= (uint8_t)~RAY_ATTR_SORTED;
        enum_set_domain(v, dom);
        return v;
    }
    if (v->type == RAY_LIST) {                     /* nested index result */
        ray_t** e = (ray_t**)ray_data(v);
        for (int64_t i = 0; i < q_count(v); i++) {
            ray_t* r = q_enum_stamp(e[i], dom);    /* consumes the slot's ref */
            if (!r || RAY_IS_ERR(r)) { e[i] = NULL; ray_release(v); return r; }
            e[i] = r;
        }
        return v;
    }
    return v;                                      /* errors, nulls: untouched */
}

/* The positions as a plain-i64 VIEW over e's own cells: nothing is copied, so a gather through it reads only the
 * rows it is asked for and a mapped column stays unread.  Owned; e a 20h vector. */
ray_t* q_enum_positions_view(ray_t* e) {
    ray_t* v = ray_vec_slice(e, 0, q_count(e));
    if (v && !RAY_IS_ERR(v)) { v->type = RAY_I64; v->attrs |= e->attrs & RAY_ATTR_HAS_NULLS; }
    return v;
}

/* Owned plain-i64 copy of the positions (the strip half of strip->op->stamp). */
ray_t* q_enum_positions(ray_t* e) {
    if (e->type == -RAY_ENUM) return ray_i64(e->i64);
    ray_t* v = ray_vec_from_raw(RAY_I64, ray_data(e), q_count(e));
    if (v && !RAY_IS_ERR(v) && (e->attrs & RAY_ATTR_HAS_NULLS))
        v->attrs |= RAY_ATTR_HAS_NULLS;
    return v;
}

/* THE domain-shape classifier (2026-08-23 rework): every consumer — display,
 * value/decay, wire, write-coerce, meta/fkeys, file image — derives its law
 * from the DOMAIN'S CURRENT SHAPE through this one seam, never from
 * construction or a private env probe.  *vals (borrowed, env-owned) is the
 * VALUE LIST when one exists: a symlist global, or the single key column of a
 * keyed-table global, of ANY vector type (ref/fkeys.md's example is int-keyed). */
q_edom_t q_enum_domain_kind(int64_t dom, ray_t** vals) {
    if (vals) *vals = NULL;
    ray_t* d = q_env_handle_get(dom);
    if (!d || RAY_IS_ERR(d)) return Q_EDOM_UNBOUND;
    if (d->type == RAY_SYM) { if (vals) *vals = d; return Q_EDOM_SYMLIST; }
    if (q_type_is_keyed(d)) {
        ray_t* kt = ray_dict_keys(d);
        if (kt && ray_table_ncols(kt) == 1) {
            ray_t* kc = ray_table_get_col_idx(kt, 0);
            if (kc && ray_is_vec(kc)) { if (vals) *vals = kc; return Q_EDOM_KEYED1; }
        }
        return Q_EDOM_KEYEDN;
    }
    if (d->type == RAY_TABLE) return Q_EDOM_TABLE;
    return Q_EDOM_OTHER;
}

static ray_t* enum_domain_vals(int64_t dom) {
    ray_t* v = NULL;
    (void)q_enum_domain_kind(dom, &v);
    return v;
}

/* sym-typed narrowing of the domain values, for the paths that translate SYM
 * constants into position space (extend, cmp) */
static ray_t* enum_domain_syms(int64_t dom) {
    ray_t* d = enum_domain_vals(dom);
    return (d && d->type == RAY_SYM) ? d : NULL;
}

/* The key TABLE of a compound (>=2 key columns) keyed-table domain, borrowed;
 * NULL otherwise. */
static ray_t* enum_domain_keytbl(int64_t dom) {
    if (q_enum_domain_kind(dom, NULL) != Q_EDOM_KEYEDN) return NULL;
    return ray_dict_keys(q_env_handle_get(dom));
}

/* TOTAL resolution (R4): the index home's total gather, exactly `d idx` — a
 * null OR out-of-range position resolves to the value type's null (d[0N] is `).
 * NULL only when the domain has no value list (unkeyed table, compound keyed,
 * unbound, other); real errors (OOM) propagate owned. */
ray_t* q_enum_resolve(ray_t* e) {
    ray_t* d = enum_domain_vals(q_enum_domain(e));
    if (!d) return NULL;
    ray_t* pos = q_enum_positions(e);
    if (!pos || RAY_IS_ERR(pos)) return pos ? pos : q_err(QE_OOM);
    ray_t* r = q_index_at(d, &pos, 1);
    ray_release(pos);
    return r ? r : q_err(QE_OOM);
}

/* The value image: resolved values when the domain has a value list, else the
 * bare positions (a reference into an opaque target strips to its ints —
 * wp/foreign-keys.md:188-213).  Never a shape error; OOM propagates owned. */
ray_t* q_enum_val_image(ray_t* e) {
    ray_t* r = q_enum_resolve(e);
    return r ? r : q_enum_positions(e);
}

/* THE MEETING LAW: two values compared, hashed, searched or joined against each other.  Enums of ONE domain meet as
 * their positions, nothing resolved; any other enum meets as its values, so it answers a plain symbol or another
 * domain by symbol and never by position.  `ordered` resolves a same-domain pair too: positions do not sort as the
 * symbols do.  out[] owned (a non-enum side is retained); NULL, or the owned error. */
ray_t* q_enum_meet(ray_t* a, ray_t* b, int ordered, ray_t* out[2]) {
    ray_t* in[2] = { a, b };
    int same = !ordered && q_enum_is(a) && q_enum_is(b) && q_enum_domain(a) == q_enum_domain(b);
    for (int i = 0; i < 2; i++) {
        ray_t* v = in[i];
        if (!q_enum_is(v)) { if (v) ray_retain(v); out[i] = v; continue; }
        out[i] = !same ? q_enum_val_image(v) : v->type == RAY_ENUM ? q_enum_positions_view(v) : q_enum_positions(v);
        if (out[i] && !RAY_IS_ERR(out[i])) continue;
        if (i && out[0]) ray_release(out[0]);
        return out[i] ? out[i] : q_err(QE_OOM);
    }
    return NULL;
}

/* Decay (the de-enumerating boundaries, not `value`): the value image, except an UNBOUND domain
 * signals its own name (resolution IS a read of that global and an undefined
 * word signals itself, ref/signal.md). */
ray_t* q_enum_decay(ray_t* e) {
    if (q_enum_domain_kind(q_enum_domain(e), NULL) == Q_EDOM_UNBOUND) {
        ray_t* s = ray_sym_str(q_enum_domain(e));
        if (!s) return q_err(QE_TYPE);
        ray_t* err = q_err_name(ray_str_ptr(s), ray_str_len(s));
        ray_release(s);
        return err;
    }
    return q_enum_val_image(e);
}

static int64_t enum_find(ray_t* d, int64_t sym_id) {
    int64_t dn = q_count(d);
    for (int64_t k = 0; k < dn; k++)
        if (ray_vec_get_sym_id(d, k) == sym_id) return k;
    return -1;
}

/* Domain value/s (or an enum: one domain's positions as they are, another's by
 * its values) -> owned i64 position/s; out-of-domain
 * is 'cast (ref/enumerate.md; the training doc pins the same on the write
 * paths).  A non-sym single-key domain (ref/fkeys.md) looks values up through
 * the Find home — misses come back as count, kdb's own miss law.  A domain
 * with NO value list (unkeyed table, compound keyed, unbound) has nothing to
 * look values up in: int-family payloads pass as POSITIONS unvalidated —
 * kdb's link / compound-FK non-enforcement, derived from shape. */
ray_t* q_enum_coerce(int64_t dom, ray_t* y) {
    if (q_enum_is(y)) {
        if (q_enum_domain(y) == dom) return q_enum_positions(y);
        ray_t* v = q_enum_resolve(y);                  /* another domain's enum enters by its values */
        if (!v || RAY_IS_ERR(v)) return v ? v : q_err(QE_TYPE);
        ray_t* r = q_enum_coerce(dom, v);
        ray_release(v);
        return r;
    }
    ray_t* d = enum_domain_vals(dom);
    if (!d) {
        if (!q_type_is_int_atom(y) && !q_type_is_int_vec(y)) return q_err(QE_TYPE);
        return q_dollar_cast(RAY_I64, y);        /* the one conversion owner:
                                                  * widen, nulls mapped */
    }
    if (d->type == RAY_SYM && y->type != -RAY_SYM && y->type != RAY_SYM)
        return q_err(QE_TYPE);                     /* wrong LANE into a symlist */
    ray_t* f = q_search_find(d, y);                /* hashed, whatever the type */
    if (!f || RAY_IS_ERR(f)) return f ? f : q_err(QE_TYPE);
    int64_t dn = q_count(d);
    int miss = 0;
    if (f->type == -RAY_I64) miss = f->i64 < 0 || f->i64 >= dn;
    else if (f->type == RAY_I64) {
        const int64_t* p = (const int64_t*)ray_data(f);
        for (int64_t i = 0; i < q_count(f) && !miss; i++)
            miss = p[i] < 0 || p[i] >= dn;
    } else miss = 1;
    if (miss) { ray_release(f); return q_err(QE_CAST); }
    return f;
}

/* One y row (nkey sym cells: a sym vector, or a list of sym atoms) against
 * the key-table rows -> position, or -1 ('cast) / -2 (not sym-row shaped). */
static int64_t enum_row_find(ray_t* kt, ray_t* row) {
    int64_t nk = ray_table_ncols(kt);
    int64_t ids[8];
    if (nk > 8) return -2;
    if (!row || q_count(row) != nk) return -2;
    for (int64_t j = 0; j < nk; j++) {
        if (row->type == RAY_SYM) ids[j] = ray_vec_get_sym_id(row, j);
        else if (row->type == RAY_LIST) {
            ray_t* c = ((ray_t**)ray_data(row))[j];
            if (!c || c->type != -RAY_SYM) return -2;
            ids[j] = c->i64;
        } else return -2;
    }
    for (int64_t j = 0; j < nk; j++)
        if (ray_table_get_col_idx(kt, j)->type != RAY_SYM) return -2;
    int64_t n = q_count(kt);
    for (int64_t e = 0; e < n; e++) {
        int hit = 1;
        for (int64_t j = 0; j < nk && hit; j++)
            hit = ray_vec_get_sym_id(ray_table_get_col_idx(kt, j), e) == ids[j];
        if (hit) return e;
    }
    return -1;
}

/* Compound-FK Enumerate (wp/foreign-keys.md:128-170): rows of y looked up in
 * the multi-column key table.  The result is the SAME reference structure —
 * positions stamped with the domain name (R1); the compound domain has no
 * single value list, so display/value/write-law derive the int face from the
 * shape classifier (wp:172's "converted to an integer" describes the contents;
 * the training doc's non-enforcement gotcha is the no-value-list coerce law).
 * A single row answers the -20h atom: the wp:154 `t1$`C`NDQ insert-cell
 * spelling. */
static ray_t* enum_dollar_compound(int64_t dom, ray_t* kt, ray_t* y) {
    ray_t* out = NULL;
    if (y->type == RAY_LIST && q_count(y) == 0) {        /* schema `t$() */
        out = ray_vec_new(RAY_I64, 1);
    } else {
        int64_t one = enum_row_find(kt, y);
        if (one >= 0) return q_enum_stamp(ray_i64(one), dom);
        if (one == -1) return q_err(QE_CAST);
        if (y->type != RAY_LIST) return q_err(QE_TYPE);
        int64_t n = q_count(y);
        out = ray_vec_new(RAY_I64, n);
        if (!out || RAY_IS_ERR(out)) return out ? out : q_err(QE_OOM);
        out->len = n;
        int64_t* o = (int64_t*)ray_data(out);
        for (int64_t i = 0; i < n; i++) {
            int64_t p = enum_row_find(kt, ((ray_t**)ray_data(y))[i]);
            if (p < 0) { ray_release(out); return q_err(p == -1 ? QE_CAST : QE_TYPE); }
            o[i] = p;
        }
    }
    if (!out || RAY_IS_ERR(out)) return out ? out : q_err(QE_OOM);
    return q_enum_stamp(out, dom);
}

/* `x$y` Enumerate (ref/enumerate.md): x names a global symlist (or keyed
 * table — foreign keys); every item of y must already be in it, else 'cast.
 * An undefined domain signals its name.  An empty y types an empty enum —
 * the table-literal schema column `` sym:`financials$() `` (wp:52-57). */
ray_t* q_enum_dollar(ray_t* x, ray_t* y) {
    if (!x || x->type != -RAY_SYM || !y) return q_err(QE_TYPE);
    ray_t* kt = enum_domain_keytbl(x->i64);
    if (kt) return enum_dollar_compound(x->i64, kt, y);
    if (!enum_domain_vals(x->i64)) {
        ray_t* s = ray_sym_str(x->i64);
        if (!s) return q_err(QE_TYPE);
        ray_t* err = q_err_name(ray_str_ptr(s), ray_str_len(s));
        ray_release(s);
        return err;
    }
    if (y->type == RAY_LIST && q_count(y) == 0)
        return q_enum_stamp(ray_vec_new(RAY_I64, 1), x->i64);
    ray_t* p = q_enum_coerce(x->i64, y);
    if (!p || RAY_IS_ERR(p)) return p ? p : q_err(QE_TYPE);
    return q_enum_stamp(p, x->i64);
}

/* `x?y` Enum Extend, variable form (ref/enum-extend.md): fill missing items of y
 * into the GLOBAL x (q_env_set — the one global-set home), then enumerate.  An
 * unbound x starts empty, per the doc's Filepath steps (absent file = created).
 * _try is the `?` wrap's probe: NULL = not the extend shape (sym handle ? syms). */
static ray_t* enum_extend(ray_t* x, ray_t* y);
static ray_t* enum_extend_file(ray_t* x, ray_t* y);

/* `?` keeps y's attribute (ref/enum-extend.md); `s#` is left off, since positions need not sort as the names do. */
static ray_t* enum_extend_attr(ray_t* r, ray_t* y) {
    char a = q_attr_letter(y);
    return r && !RAY_IS_ERR(r) && r->type == RAY_ENUM && (a == 'g' || a == 'u' || a == 'p') ? q_attr_rebuild(r, a) : r;
}

ray_t* q_enum_extend_try(ray_t* x, ray_t* y) {
    if (!x || x->type != -RAY_SYM || !y) return NULL;
    if (y->type != -RAY_SYM && y->type != RAY_SYM) return NULL;
    ray_t* s = ray_sym_str(x->i64);
    int isfile = s && ray_str_len(s) > 0 && ray_str_ptr(s)[0] == ':';
    if (s) ray_release(s);
    if (isfile) return enum_extend_attr(enum_extend_file(x, y), y);
    /* a bound non-symlist global (a table domain included) is not extendable —
     * writing the union would CLOBBER it (ref/enum-extend.md's d is a list); `()` is the empty symlist */
    ray_t* g = q_env_handle_get(x->i64);
    if (g && !RAY_IS_ERR(g) && g->type != RAY_SYM && !q_type_is_empty_list(g)) return q_err(QE_TYPE);
    return enum_extend_attr(enum_extend(x, y), y);
}

static ray_t* enum_extend(ray_t* x, ray_t* y) {
    ray_t* d = enum_domain_syms(x->i64);
    ray_t* nd = ray_sym_vec_new(RAY_SYM_W64, d ? q_count(d) : q_count(y));
    if (!nd || RAY_IS_ERR(nd)) return nd ? nd : q_err(QE_OOM);
    for (int64_t i = 0; d && i < q_count(d); i++) {
        int64_t id = ray_vec_get_sym_id(d, i);
        nd = ray_vec_append(nd, &id);
        if (!nd || RAY_IS_ERR(nd)) return nd ? nd : q_err(QE_OOM);
    }
    int64_t grew = 0, yn = q_count(y);
    for (int64_t i = 0; i < yn; i++) {
        int64_t id = y->type == -RAY_SYM ? y->i64 : ray_vec_get_sym_id(y, i);
        if (enum_find(nd, id) >= 0) continue;
        nd = ray_vec_append(nd, &id);
        if (!nd || RAY_IS_ERR(nd)) return nd ? nd : q_err(QE_OOM);
        grew++;
    }
    if (grew && d && q_attr_letter(d) == 'u') nd = q_attr_rebuild(nd, 'u');   /* appends keep it unique (wp/symfiles.md:99) */
    if (grew || !d) {
        ray_err_t e = q_env_handle_set(x->i64, nd);   /* retains */
        if (e != RAY_OK) { ray_release(nd); return q_env_err(e); }
    }
    ray_release(nd);
    ray_t* p = q_enum_coerce(x->i64, y);
    if (!p || RAY_IS_ERR(p)) return p ? p : q_err(QE_TYPE);
    return q_enum_stamp(p, x->i64);
}

/* Filepath form (ref/enum-extend.md): the domain FILE grows append-only, then
 * loads as the global named by the file's basename. */
static ray_t* enum_extend_file(ray_t* x, ray_t* y) {
    ray_t* path = q_io_file_path(x);
    if (!path) return q_err(QE_TYPE);
    const char* p = ray_str_ptr(path);
    size_t n = ray_str_len(path), base = n;
    while (base && p[base - 1] != '/') base--;
    if (base == n) { ray_release(path); return q_err(QE_TYPE); }
    int64_t dom = ray_sym_intern_runtime(p + base, n - base);
    ray_t* ys = y->type == -RAY_SYM ? q_enlist_wrap(&y, 1) : y;
    if (!ys || RAY_IS_ERR(ys)) { ray_release(path); return ys ? ys : q_err(QE_OOM); }
    ray_t* pos = NULL;
    ray_t* bad = q_wirefile_domain_extend(path, ys, &pos);
    if (ys != y) ray_release(ys);
    ray_t* full = bad ? NULL : q_wirefile_read_column(path);
    ray_release(path);
    if (!bad && (!full || RAY_IS_ERR(full))) bad = full ? full : q_err(QE_IO);
    if (!bad) {
        ray_err_t e = q_env_handle_set(dom, full);   /* retains */
        if (e != RAY_OK) bad = q_env_err(e);
    }
    if (full && !RAY_IS_ERR(full)) ray_release(full);
    if (bad) { if (pos) ray_release(pos); return bad; }
    if (y->type == -RAY_SYM) {
        int64_t k = ((int64_t*)ray_data(pos))[0];
        ray_release(pos);
        pos = ray_i64(k);
    }
    return q_enum_stamp(pos, dom);
}

/* `x!y` Enumeration — ENV-BLIND construction (R2, 2026-08-23): a sym atom
 * paired with int-family positions ALWAYS makes the reference, name and range
 * unvalidated (`a!1 works unbound; `d!0 9 100 stores what it is handed —
 * resolution judges lazily, R4).  Short/int/long widen to i64 (32-bit-kdb
 * carryover); any other payload is 'type. */
ray_t* q_enum_ref(int64_t dom, ray_t* y) {
    if (!q_type_is_int_atom(y) && !q_type_is_int_vec(y)) return q_err(QE_TYPE);
    ray_t* v = q_dollar_cast(RAY_I64, y);        /* atoms + vectors, nulls mapped */
    if (!v || RAY_IS_ERR(v)) return v ? v : q_err(QE_TYPE);
    return q_enum_stamp(v, dom);
}

/* A sym id moved into position space: its slot in the live domain, else the
 * null position for ` (d[0N] is `), else -1 — a value no stored position
 * takes, so an absent constant matches nothing. */
static int64_t enum_pos_of_id(ray_t* d, int64_t id) {
    int64_t k = enum_find(d, id);
    if (k >= 0) return k;
    return id == 0 ? NULL_I64 : -1;
}

typedef struct {
    const int64_t* p;
    uint8_t* o;
    ray_t* d;
    ray_t* y;                              /* NULL: every row meets the one position c */
    int64_t c;
    uint8_t ne;
} enum_cmp_t;

static void enum_cmp_rows(void* ctx, uint32_t task, int64_t start, int64_t end) {
    (void)task;
    const enum_cmp_t* r = ctx;
    if (!r->y) {
        for (int64_t i = start; i < end; i++) r->o[i] = (uint8_t)((r->p[i] == r->c) ^ r->ne);
        return;
    }
    for (int64_t i = start; i < end; i++)
        r->o[i] = (uint8_t)((r->p[i] == enum_pos_of_id(r->d, ray_vec_get_sym_id(r->y, i))) ^ r->ne);
}

/* y's symbols (an atom or a vector) as positions in the domain d, by Find's own batch lookup: -1 for a symbol the
 * domain lacks, which no row holds.  The null symbol the domain lacks is the null position (d[0N] is `) where
 * null_pos, else NULL: its rows are the verb's to answer.  NULL also for an error.  Owned. */
static ray_t* enum_keys(ray_t* d, ray_t* y, int null_pos) {
    ray_t* out = ray_cow(q_search_find(d, y));          /* a miss is the count */
    if (!out || RAY_IS_ERR(out)) { if (out) ray_error_free(out); return NULL; }
    int64_t dn = q_count(d), n = ray_is_atom(out) ? 1 : q_count(out);
    int64_t* p = ray_is_atom(out) ? &out->i64 : (int64_t*)ray_data(out);
    for (int64_t j = 0; j < n; j++) {
        if (p[j] < dn) continue;
        int null_sym = (ray_is_atom(y) ? y->i64 : ray_vec_get_sym_id(y, j)) == 0;
        if (null_sym && !null_pos) { ray_release(out); return NULL; }
        p[j] = null_sym ? NULL_I64 : -1;
    }
    return out;
}

/* Position-space comparison (owner amendment 2026-08-22): the sym CONSTANT
 * translates into the enum's position space — one domain lookup — and the
 * raw stored positions are scanned IN PLACE: no gather, no column-length
 * materialization, the mmapped-HDB point of enums.  op: 0 `=`, 1 `<>`,
 * 2 `e in y` (y is the constant set), 3 `y in e` (result shaped like y).
 * NULL = not this shape (caller falls back to the decay law): y not
 * sym-shaped, domain unbound, or a pairwise length mismatch. */
ray_t* q_enum_cmp(ray_t* e, ray_t* y, int op) {
    if (!y || (y->type != -RAY_SYM && y->type != RAY_SYM)) return NULL;
    ray_t* d = enum_domain_syms(q_enum_domain(e));
    if (!d) return NULL;
    int eatom = e->type == -RAY_ENUM;
    int64_t n = q_count(e);
    int64_t one = eatom ? e->i64 : 0;
    const int64_t* p = eatom ? &one : (const int64_t*)ray_data(e);
    /* a stored position outside the live domain simply matches nothing (R4:
     * total-indexing semantics — it resolves null, and null-vs-constant is
     * a miss; enum_pos_of_id answers -1 for an absent constant, a value no
     * stored position takes) */
    int yatom = y->type == -RAY_SYM;
    int64_t yn = q_count(y);
    if (op <= 1) {                                    /* atomic =/<>: pairwise or broadcast */
        if (!yatom && yn != n) return NULL;
        ray_t* out = ray_vec_new(RAY_BOOL, n > 0 ? n : 1);
        if (!out || RAY_IS_ERR(out)) return out ? out : q_err(QE_OOM);
        out->len = n;
        uint8_t* o = (uint8_t*)ray_data(out);
        enum_cmp_t r = {.p = p, .o = o, .d = d, .y = yatom ? NULL : y, .c = yatom ? enum_pos_of_id(d, y->i64) : 0,
                        .ne = (uint8_t)op};
        ray_run_plan_t plan = ray_run_plan(n, ray_pardbg_min(RAY_PARALLEL_THRESHOLD));
        ray_run(&plan, enum_cmp_rows, &r);
        if (eatom && yatom) { int64_t b = o[0]; ray_release(out); return ray_bool((int32_t)b); }
        return out;
    }
    if (op == 2) {                                    /* e in set */
        int64_t set[64];
        if (yn > 64) return NULL;                     /* huge sets: decay path */
        for (int64_t j = 0; j < yn; j++)
            set[j] = enum_pos_of_id(d, yatom ? y->i64 : ray_vec_get_sym_id(y, j));
        ray_t* out = ray_vec_new(RAY_BOOL, n > 0 ? n : 1);
        if (!out || RAY_IS_ERR(out)) return out ? out : q_err(QE_OOM);
        out->len = n;
        uint8_t* o = (uint8_t*)ray_data(out);
        for (int64_t i = 0; i < n; i++) {
            uint8_t hit = 0;
            for (int64_t j = 0; j < yn && !hit; j++) hit = p[i] == set[j];
            o[i] = hit;
        }
        if (eatom) { int64_t b = o[0]; ray_release(out); return ray_bool((int32_t)b); }
        return out;
    }
    /* y in e: y's positions meet e's stored ones by one Find, and nothing of e is gathered.  A null key is asked
     * of the raw positions: Find's null test through a positions view reads the 20h parent, which flags none */
    ray_t* c = enum_keys(d, y, 1);
    if (!c) return NULL;
    ray_t* pv = eatom ? q_enum_positions(e) : q_enum_positions_view(e);
    if (!pv || RAY_IS_ERR(pv)) { ray_release(c); return pv ? pv : q_err(QE_OOM); }
    ray_t* r = q_in_wrap(c, pv);
    ray_release(pv);
    const int64_t* k = yatom ? &c->i64 : (const int64_t*)ray_data(c);
    int held = -1;                                    /* e holds the null position: asked once, on need */
    for (int64_t j = 0; j < yn && r && !RAY_IS_ERR(r); j++) {
        if (k[j] != NULL_I64) continue;
        if (held < 0) {
            held = 0;
            for (int64_t i = 0; i < n && !held; i++) held = p[i] == NULL_I64;
            r = ray_cow(r);
            if (!r || RAY_IS_ERR(r)) break;
        }
        (yatom ? (uint8_t*)&r->b8 : (uint8_t*)ray_data(r))[j] = (uint8_t)held;
    }
    ray_release(c);
    return r;
}

/* The keys an index over e's positions is asked with.  NULL = not that shape: y not sym-shaped, the domain
 * unbound, or a symbol at the null position. */
ray_t* q_enum_keys(ray_t* e, ray_t* y) {
    if (!y || (y->type != -RAY_SYM && y->type != RAY_SYM)) return NULL;
    ray_t* d = enum_domain_syms(q_enum_domain(e));
    return d ? enum_keys(d, y, 0) : NULL;
}

/* `e?y` off e's index: each symbol's first row, a miss the count — the positions are never decayed.  NULL when
 * there is no index to ask, y is not that shape, or the index declines; the decay law answers then. */
ray_t* q_enum_find(ray_t* e, ray_t* y) {
    if (e->type != RAY_ENUM || !ray_index_has(e)) return NULL;
    ray_t* k = q_enum_keys(e, y);
    if (!k) return NULL;
    int64_t cnt = q_count(e), n = ray_is_atom(k) ? 1 : q_count(k);
    int64_t* p = ray_is_atom(k) ? &k->i64 : (int64_t*)ray_data(k);
    for (int64_t j = 0; j < n; j++) {
        int64_t row = ray_index_find_row(e, p[j]);
        if (row < -1) { ray_release(k); return NULL; }
        p[j] = row < 0 ? cnt : row;
    }
    return k;
}

/* insert/upsert write law (training doc §2): a payload column entering an
 * enum column coerces into its domain ('cast outside it).  Owned PLAIN i64:
 * target positions ++ coerced payload — callers gather/stamp as their op
 * needs (the one seam both the append and the keyed-merge homes ride). */
ray_t* q_enum_col_concat(ray_t* oc, ray_t* pc) {
    ray_t* cp = q_enum_coerce(q_enum_domain(oc), pc);
    if (!cp || RAY_IS_ERR(cp)) return cp ? cp : q_err(QE_TYPE);
    ray_t* po = q_enum_positions(oc);
    if (!po || RAY_IS_ERR(po)) { ray_release(cp); return po ? po : q_err(QE_OOM); }
    ray_t* j = ray_concat_fn(po, cp);
    ray_release(po);
    ray_release(cp);
    return (j && !RAY_IS_ERR(j)) ? j : (j ? j : q_err(QE_TYPE));
}

/* A payload column entering an enum column coerces whole and keeps 20h — the
 * first insert into an EMPTY enum schema column (wp:52-57's `` sym:`financials$() ``
 * flow) and the typed payload of every later insert alike. */
ray_t* q_enum_col_ingest(ray_t* oc, ray_t* pc) {
    ray_t* cp = q_enum_coerce(q_enum_domain(oc), pc);
    if (!cp || RAY_IS_ERR(cp)) return cp ? cp : q_err(QE_TYPE);
    return q_enum_stamp(cp, q_enum_domain(oc));
}

/* Dot-notation dereference (wp/foreign-keys.md:100-125, kb/linking-columns.md):
 * v is an enum whose domain names a target table (keyed: positions ARE
 * key-row indices; unkeyed / mapped splay: the link shape) — `v.fld` gathers
 * target[fld] at the stored positions through the one TOTAL gather, so
 * out-of-range/null positions land as nulls, never errors (wp:340-352).
 * NULL = not referential / target unbound / no such field (callers fall
 * through); real errors propagate. */
ray_t* q_enum_deref(ray_t* v, int64_t fld) {
    if (!v || RAY_IS_ERR(v) || !q_enum_is(v)) return NULL;
    int64_t tgt = q_enum_domain(v);
    ray_t* t = q_env_handle_get(tgt);
    if (!t || RAY_IS_ERR(t)) return NULL;
    ray_t* col = NULL;                                   /* owned */
    if (q_type_is_keyed(t)) {
        ray_t* c = ray_table_get_col(ray_dict_slots(t)[0], fld);
        if (!c) c = ray_table_get_col(ray_dict_slots(t)[1], fld);
        if (c) { ray_retain(c); col = c; }
    } else if (t->type == RAY_TABLE) {
        col = q_splay_deferred_col(t, fld);              /* a deferred target maps the field's column */
        if (col && RAY_IS_ERR(col)) return col;
        ray_t* c = col ? NULL : ray_table_get_col(t, fld);
        if (c) { ray_retain(c); col = c; }
    }
    if (!col) return NULL;
    ray_t* pos = q_enum_positions(v);
    if (!pos || RAY_IS_ERR(pos)) { ray_release(col); return pos ? pos : q_err(QE_OOM); }
    ray_t* r = q_index_at(col, &pos, 1);   /* an enum target column re-stamps in
                                            * the index home, so chains recurse */
    ray_release(pos);
    ray_release(col);
    return r ? r : q_err(QE_OOM);
}

/* empty-source column fill: the engine take kernel's law (i64 fills zeros),
 * stripped/restamped for reference columns */
static ray_t* enum_take_fill(void* nptr, ray_t* col) {
    ray_t* n = (ray_t*)nptr;
    if (col && col->type == RAY_ENUM) {
        ray_t* p = q_enum_positions(col);
        if (!p || RAY_IS_ERR(p)) return p ? p : q_err(QE_OOM);
        ray_t* t = ray_take_fn(p, n);
        ray_release(p);
        if (!t) return q_err(QE_TYPE);
        return q_enum_stamp(t, q_enum_domain(col));
    }
    ray_t* t = ray_take_fn(col, n);
    return t ? t : q_err(QE_TYPE);
}

/* n#x for reference-carrying shapes — an enum vector, a linked int vector, or
 * a table holding either — composed as index generation over the total gather,
 * so the run rides q_index_at's preserve/carry arms (a table column sits BELOW
 * the apply-level preserve arm; ref/take.md's circular law is the index walk).
 * NULL = not that shape / not a plain int n / empty source (the caller keeps
 * the plain kernel). */
ray_t* q_enum_take(ray_t* y, ray_t* n) {
    if (!y || !n || n->type != -RAY_I64 || RAY_ATOM_IS_NULL(n)) return NULL;
    int ref = y->type == RAY_ENUM;
    if (!ref && y->type == RAY_TABLE)
        for (int64_t c = 0; c < ray_table_ncols(y) && !ref; c++)
            ref = q_enum_is(ray_table_get_col_idx(y, c));
    if (!ref) return NULL;
    int64_t cnt = q_count(y);
    if (cnt <= 0)   /* an empty source cannot cycle: the kernel's FILL law,
                     * per column so reference columns strip/restamp (codex r3) */
        return y->type == RAY_TABLE ? q_table_map_cols(enum_take_fill, n, y)
                                    : NULL;
    int64_t m = n->i64, k = m < 0 ? -m : m;
    ray_t* idx = ray_vec_new(RAY_I64, k > 0 ? k : 1);
    if (!idx || RAY_IS_ERR(idx)) return idx ? idx : q_err(QE_OOM);
    idx->len = k;
    int64_t* p = (int64_t*)ray_data(idx);
    int64_t start = m < 0 ? (cnt - (k % cnt ? k % cnt : cnt)) % cnt : 0;
    for (int64_t i = 0; i < k; i++) p[i] = (start + i) % cnt;
    ray_t* r = q_index_at(y, &idx, 1);
    ray_release(idx);
    return r ? r : q_err(QE_OOM);
}

/* meta's per-column reference facts (ref/meta.md: f is "foreign key (enums)";
 * kb/linking-columns.md shows the same f for links): *f_out gets the target
 * name for an FK enum over a table domain or a linked column.  Returns a
 * t-char override — an FK enum reads as its KEY column's type (ref/fkeys.md
 * pins `a| j f` for an int-keyed domain), a table-shaped (link-file) domain
 * as the stored longs — or 0 (keep the caller's char, f untouched). */
char q_enum_meta_f(ray_t* col, int64_t* f_out) {
    if (!col || RAY_IS_ERR(col) || !q_enum_is(col)) return 0;
    int64_t dom = q_enum_domain(col);
    ray_t* vals = NULL;
    switch (q_enum_domain_kind(dom, &vals)) {
    case Q_EDOM_KEYED1:
        *f_out = dom;
        return vals ? q_type_char((int8_t)vals->type) : 0;
    case Q_EDOM_KEYEDN:
    case Q_EDOM_TABLE:
        *f_out = dom;
        return 'j';
    default:
        return 0;         /* symlist: no f, char stays 's'; unbound/other: keep */
    }
}

ray_t* q_enum_null_atom(int64_t dom) {
    return q_enum_stamp(ray_i64(NULL_I64), dom);
}

ray_t* q_enum_null_col(int64_t dom, int64_t n) {
    ray_t* v = ray_vec_new(RAY_I64, n > 0 ? n : 1);
    if (!v || RAY_IS_ERR(v)) return v ? v : q_err(QE_OOM);
    v->len = n;
    for (int64_t i = 0; i < n; i++) ((int64_t*)ray_data(v))[i] = NULL_I64;
    if (n > 0) v->attrs |= RAY_ATTR_HAS_NULLS;
    return q_enum_stamp(v, dom);
}

/* Wirefile constructor: owned enum vector over raw positions (w=4 widens shape
 * C's i32 indices, nulls included; w=8 takes shape D's i64s).  A negative
 * non-null position is invalid whatever the domain holds -> 'corrupt; positive
 * out-of-range is only judgeable against the live domain, i.e. at resolution. */
ray_t* q_enum_from_indices(int64_t dom, const uint8_t* p, int64_t n, int w) {
    ray_t* out = ray_vec_new(RAY_I64, n);
    if (!out || RAY_IS_ERR(out)) return out ? out : q_err(QE_OOM);
    out->len = n;
    return q_enum_finish_indices(out, dom, p, w);
}

ray_t* q_enum_finish_indices(ray_t* out, int64_t dom, const uint8_t* p, int w) {
    int64_t* o = (int64_t*)ray_data(out);
    for (int64_t i = 0; i < out->len; i++) {
        if (w == 4) {
            int32_t v; memcpy(&v, p + i * 4, 4);
            o[i] = v == NULL_I32 ? NULL_I64 : (int64_t)v;
        } else
            memcpy(&o[i], p + i * 8, 8);
        if (o[i] < 0 && o[i] != NULL_I64) { ray_release(out); return q_err(QE_CORRUPT); }
        if (o[i] == NULL_I64) out->attrs |= RAY_ATTR_HAS_NULLS;
    }
    return q_enum_stamp(out, dom);
}
