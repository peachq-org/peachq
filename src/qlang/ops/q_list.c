// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* ops/q_list.c — the general list verbs: collapse (the homogeneous-atom-run ->
 * typed-vector home), enlist, til/where, xprev/fills/fill.
 *
 * Split from q_registry.c (2026-07-14), then narrowed (2026-07-27) when the
 * `#`/`_` glyph homes went to ops/q_takedrop.c, column attributes to
 * ops/q_attr.c and the grade family to ops/q_sort.c — pure function moves in
 * both cases.  The shared internal surface lives in q_registry_internal.h.
 * See q_registry.h for the registry contract. */
#define _POSIX_C_SOURCE 200809L
#include "qlang/q_count.h"
#include "qlang/q_registry_internal.h" /* the split's shared surface — brings qlang/q_registry.h + qlang/q_ops.h */
#include "qlang/base/q_err.h"
#include "qlang/base/q_type.h"  /* q_type_empty (the one typed-empty ctor), q_type_common — `^`'s result-type law */
#include "qlang/ops/q_dollar.h" /* q_dollar_cast — THE conversion home fill conforms through */
#include "lang/eval.h"     /* ray_take_fn, ray_xbar_fn */
#include "lang/internal.h" /* ray_iasc_fn/ray_idesc_fn, RAY_IS_TEMPORAL64, ray_error */
#include "qlang/ops/q_index.h" /* q_index_elem_at — the element read; q_index_at — the gather */
#include "qlang/ops/q_key.h"   /* q_key_name — til of a symbol */
#include "table/sym.h"     /* ray_sym_intern_runtime, RAY_SYM_W64, the adaptive sym width */
#include <stdint.h>        /* uintptr_t */
#include <string.h>

/* ---- collapse: homogeneous atom list -> typed vector (q_prim.h) ---- */

/* Atom e into slot i of the vector its run collapses to, null mark included.  The switch is on the POSITIVE tag,
 * exhaustive over ray_type_e (no default) so a future member demands a lane (#209 guard): only the non-i64 reads have
 * an arm, and the i64/temporal/sym tags, enum positions and any out-of-enum tag are read as the i64. */
static void run_put(ray_t* vec, int64_t i, ray_t* e) {
    float f;
    const void* src = &e->i64;
    switch ((ray_type_e)vec->type) {
    case RAY_BOOL: src = &e->b8;  break;
    case RAY_I16:  src = &e->i16; break;
    case RAY_I32:  src = &e->i32; break;
    case RAY_F32:  f = (float)e->f64; src = &f; break;        /* F32 atom stores f64 */
    case RAY_F64:
    case RAY_DATETIME: src = &e->f64; break;
    case RAY_GUID: src = ray_guid_bytes(e); break;
    RAY_BYTE_CASES: src = &e->u8; break;                      /* byte + char atoms store the payload in u8 */
    case RAY_I64:  case RAY_TIMESTAMP: case RAY_MONTH:
    case RAY_DATE: case RAY_TIMESPAN: case RAY_MINUTE:    case RAY_SECOND:
    case RAY_TIME: case RAY_LIST: case RAY_STR: case RAY_SYM:
    case RAY_ENUM:
                   break;
    }
    uint8_t esz = ray_sym_elem_size(vec->type, vec->attrs);
    if (esz == 8) memcpy((char*)ray_data(vec) + i * 8, src, 8);
    else memcpy((char*)ray_data(vec) + i * esz, src, esz);
    if (RAY_ATOM_IS_NULL(e)) ray_vec_set_null(vec, i, true);
}

/* the atom type a boxed list is one run of, 0 for any other value: the scan stops at the first unlike item */
static int8_t atom_run(ray_t* l) {
    if (!l || RAY_IS_ERR(l) || l->type != RAY_LIST || q_count(l) == 0) return 0;
    int64_t n = q_count(l);
    ray_t** e = (ray_t**)ray_data(l);
    int8_t t = e[0] ? e[0]->type : 0;
    if (t >= 0 || t == -RAY_STR) return 0;                      /* not a scalar-atom run */
    for (int64_t i = 1; i < n; i++)
        if (!e[i] || e[i]->type != t) return 0;
    /* enum atoms collapse only within ONE domain (a mixed-domain run has no
     * single 20h vector to become — it stays boxed) */
    if (t == -RAY_ENUM)
        for (int64_t i = 1; i < n; i++)
            if (q_enum_domain(e[i]) != q_enum_domain(e[0])) return 0;
    return t;
}

int q_list_collapses(ray_t* l) { return atom_run(l) || q_type_is_row_list(l); }

ray_t* q_list_collapse_atoms(ray_t* l) {
    int8_t t = atom_run(l);
    if (!t) {
        if (l) ray_retain(l);
        return l;
    }
    int64_t n = q_count(l);
    ray_t** e = (ray_t**)ray_data(l);
    ray_t* vec = ray_vec_new((int8_t)-t, n);
    if (RAY_IS_ERR(vec)) return vec;
    vec->len = n;
    for (int64_t i = 0; i < n; i++) run_put(vec, i, e[i]);
    if (t == -RAY_ENUM) return q_enum_stamp(vec, q_enum_domain(e[0]));
    return vec;
}

int q_list_has_hole(ray_t* l) {
    ray_t** e = (ray_t**)ray_data(l);
    for (int64_t i = 0, n = q_count(l); i < n; i++) if (!e[i]) return 1;
    return 0;
}

/* The run is a vector while every item is a plain atom of its type, and the boxed list from the first item that is
 * not: an unlike one, or an atom the element read would not hand back as it is (marked, a real's f64, a guid, an
 * enum). */
ray_t* q_list_run_push(ray_t* run, ray_t* e, int64_t cap) {
    int8_t t = e->type;
    int plain = t < 0 && !e->attrs && t != -RAY_STR && t != -RAY_ENUM && t != -RAY_F32 && t != -RAY_GUID;
    if (!run) run = plain ? ray_vec_new((int8_t)-t, cap) : ray_list_new(cap);
    if (RAY_IS_ERR(run)) return run;
    if (run->type != RAY_LIST && plain && t == -run->type && run->len < cap) {
        run_put(run, run->len++, e);
        return run;
    }
    if (run->type != RAY_LIST) {
        ray_t* l = q_list_uncollapse(run);
        ray_release(run);
        if (RAY_IS_ERR(l)) return l;
        run = l;
    }
    ray_t* out = ray_list_append(run, e);
    if (RAY_IS_ERR(out)) ray_release(run);   /* a failed append leaves a sole-owned list in place, unreleased */
    return out;
}

/* THE dict-rows builder: n plain sym-keyed dicts with MATCHING keys are the
 * table they spell (basics/glossary.md — a table "is also a list of
 * dictionaries with the same keys").  Each column goes back through
 * q_list_collapse: the wire cannot encode an uncollapsed inner run, so a value
 * must equal its own round trip at every depth.  NULL = not that shape, so the
 * caller keeps its list. */
static ray_t* dict_rows_table(ray_t* const* rows, int64_t n) {
    if (n < 1) return NULL;
    ray_t* k0 = NULL;
    for (int64_t r = 0; r < n; r++) {
        ray_t* d = rows[r];
        if (!d || d->type != RAY_DICT || q_type_is_keyed(d)) return NULL;
        ray_t* k = ray_dict_keys(d);
        if (!k || k->type != RAY_SYM || !ray_dict_vals(d)) return NULL;
        if (!r) k0 = k;
        else if (!q_match_rec(k0, k)) return NULL;   /* same names, same order */
    }
    int64_t nc = q_count(k0);
    /* a run of dicts with NO keys is no table: with no column to take a length from it would answer for zero
     * rows however many there are, and silently take every column beside it down with it */
    if (nc < 1) return NULL;
    ray_t* cols = ray_list_new(nc);
    if (RAY_IS_ERR(cols)) return cols;
    for (int64_t c = 0; c < nc; c++) {
        ray_t* col = ray_list_new(n);
        for (int64_t r = 0; r < n && !RAY_IS_ERR(col); r++) {
            ray_t* cell = q_index_elem_at(ray_dict_vals(rows[r]), c);
            if (!cell || RAY_IS_ERR(cell)) {
                ray_release(col); ray_release(cols);
                return cell ? cell : q_err(QE_TYPE);
            }
            col = ray_list_append(col, cell);
            ray_release(cell);
        }
        if (RAY_IS_ERR(col)) { ray_release(cols); return col; }
        ray_t* cc = q_list_collapse(col);
        ray_release(col);
        if (!cc || RAY_IS_ERR(cc)) { ray_release(cols); return cc ? cc : q_err(QE_TYPE); }
        cols = ray_list_append(cols, cc);
        ray_release(cc);
        if (RAY_IS_ERR(cols)) return cols;
    }
    ray_retain(k0);                              /* dict_new consumes both */
    ray_t* d = ray_dict_new(k0, cols);
    if (!d || RAY_IS_ERR(d)) return d ? d : q_err(QE_TYPE);
    ray_t* t = q_flip_wrap(d);
    ray_release(d);
    return t;
}

ray_t* q_list_collapse_rows(ray_t* l) {
    ray_t* tb = l && !RAY_IS_ERR(l) && q_type_is_row_list(l) ? dict_rows_table((ray_t**)ray_data(l), q_count(l)) : NULL;
    if (tb) return tb;
    if (l) ray_retain(l);
    return l;
}

ray_t* q_list_collapse(ray_t* l) {
    ray_t* tb = q_list_collapse_rows(l);
    if (tb != l) return tb;
    if (l) ray_release(l);
    return q_list_collapse_atoms(l);
}

ray_t* q_list_uncollapse(ray_t* v) {
    int64_t n = q_count(v);
    ray_t* l = ray_list_new(n);
    for (int64_t i = 0; i < n && !RAY_IS_ERR(l); i++) {
        ray_t* a = q_index_elem_at(v, i);
        if (!a || RAY_IS_ERR(a)) { ray_release(l); return a ? a : q_err(QE_TYPE); }
        l = ray_list_append(l, a);
        ray_release(a);
    }
    return l;
}

/* ---- wrappers (bespoke q semantics over a rayfall primitive) ---- */

/* q_list_collapse leaves a ZERO-length boxed list untyped (no element to infer
 * from); an empty selection must instead inherit the PROTO's element type so it
 * keeps its domain (codex r3: `` type key `a _ `a!1 `` must be 11h / `` `symbol$()
 * ``, not 0h / `()`).  The proto is either a typed vector or — for a dict value
 * side, stored boxed — a list collapsed here to recover its type (heterogeneous
 * lists stay RAY_LIST and fall through untouched).  Consumes `collapsed`, borrows
 * `proto`; passes errors and non-empty results through untouched. */
ray_t* q_typed_empty_like(ray_t* collapsed, ray_t* proto) {
    if (!collapsed || RAY_IS_ERR(collapsed)) return collapsed;
    if (collapsed->type != RAY_LIST || q_count(collapsed) != 0) return collapsed;
    ray_t* cp = (proto && proto->type == RAY_LIST) ? q_list_collapse(proto) : NULL;
    ray_t* p  = cp ? cp : proto;
    ray_t* tv = p && p->type == RAY_ENUM ? q_enum_null_col(q_enum_domain(p), 0)   /* its domain kept */
              : (p && ray_is_vec(p) && p->type != RAY_LIST) ? q_type_empty(p->type) : NULL;
    if (cp) ray_release(cp);
    if (!tv || RAY_IS_ERR(tv)) { if (tv) ray_release(tv); return collapsed; }
    ray_release(collapsed);
    return tv;
}

/* A non-empty symbol-keyed dict enlists to a 1-row table (enlist.md:55), any other dict to a 1-item list; several
 * arguments are the list a paren literal of them is (enlist.md:16), never the base kernel's int/float promotion.
 * Env-bound before registry init, so the monadic `,` snapshot picks this wrapper up too. */
ray_t* q_enlist_wrap(ray_t** args, int64_t n) {
    ray_t* t = n == 1 && args[0] && args[0]->type == RAY_DICT ? dict_rows_table(args, 1) : NULL;
    if (t) return t;
    ray_t* r = n < 2 ? ray_enlist_fn(args, n) : ray_list_new(n);
    for (int64_t i = 0; n > 1 && i < n && !RAY_IS_ERR(r); i++) r = ray_list_append(r, args[i]);
    if (!r || RAY_IS_ERR(r) || r->type != RAY_LIST) return r;
    t = n < 2 ? q_list_collapse_atoms(r) : q_list_collapse(r);   /* a run of one domain's enum atoms is one 20h vector, as any run */
    ray_release(r);
    return t;
}

/* q `til` — any non-negative integer atom (ref/til.md: bool/byte/short/int
 * too); base ray_til_fn is i64-only, so narrower widths widen through the
 * q_type_count_i64 count lane MINUS its temporal admits — `til 09:30` is
 * 'type in q (and a timestamp payload would ask for exabytes).  Error paths
 * delegate unchanged, but for the two rules below. */
ray_t* q_til_wrap(ray_t* x) {
    int64_t n;
    /* til is k's !x on an atom, so a symbol is key; a 0W count is 'limit (IsItQ 90_enumerated:1564,1571) */
    if (q_type_is_sym_atom(x)) return q_key_name(x->i64);
    if (x && x->type == -RAY_I64 && x->i64 == INT64_MAX) return q_err(QE_LIMIT);
    if (!x || x->type == -RAY_I64 ||
        RAY_IS_TEMPORAL32(-x->type) || RAY_IS_TEMPORAL64(-x->type) ||
        !q_type_count_i64(x, &n))
        return ray_til_fn(x);
    ray_t* a = ray_i64(n);
    ray_t* r = ray_til_fn(a);
    ray_release(a);
    return r;
}

/* q `where` / monadic `&` — a long or int vector repeats each index i, x[i] times
 * (`where 2 3 1` -> 0 0 1 1 1 2; `where 0 1 0 1 0 1` -> 1 3 5).  Base
 * ray_where_fn handles the boolean-mask form, so delegate for it and anything
 * else.  Result is a long vector (kdb). */
ray_t* q_where_wrap(ray_t* x) {
    /* a dict indexes its RANGE, not `til count d`: the keys gathered by
     * `where value d` (ref/where.md, q_ops.c FAMILY AUDIT).  Recursing reaches
     * the GENERAL integer law below, which is why no boolean arm is written —
     * the mask is that law's 0/1 case. */
    if (x && x->type == RAY_DICT && !q_type_is_keyed(x)) {
        ray_t* idx = q_where_wrap(ray_dict_vals(x));
        if (RAY_IS_ERR(idx)) return idx;
        ray_t* keys = q_index_at(ray_dict_keys(x), &idx, 1);
        ray_release(idx);
        return keys;
    }
    /* an index is long whatever the input, and an empty has no 1s (owner ruling 2026-09-09; ref/where.md is silent) */
    if (x && (x->type == RAY_LIST || ray_is_vec(x)) && !q_count(x)) return q_type_empty(RAY_I64);
    /* counts are long or int, a short 'type (IsItQ 90_enumerated:1544); a negative one, null included, is 'limit
     * (90_enumerated:1536; q-lint intrinsic_runtime.json:56-61) */
    if (x && x->type == RAY_I16) return q_err(QE_TYPE);
    if (x && (x->type == RAY_I64 || x->type == RAY_I32)) {
        int64_t n = q_count(x);
        int64_t total = 0;
        for (int64_t i = 0; i < n; i++) {
            int64_t c = q_type_ivec_get(x, i);
            if (c < 0) return q_err(QE_LIMIT);
            total += c;
        }
        ray_t* out = ray_vec_new(RAY_I64, total);
        if (RAY_IS_ERR(out)) return out;
        out->len = total;
        int64_t* d = (int64_t*)ray_data(out);
        int64_t w = 0;
        for (int64_t i = 0; i < n; i++) {
            for (int64_t k = 0, c = q_type_ivec_get(x, i); k < c; k++) d[w++] = i;
        }
        return out;
    }
    return ray_where_fn(x);
}


/* ===== q list verbs: xprev / fill (`^`) ====================================
 * ref next.md, fill.md; deferred forms error, never wrong-answer
 * (*-deferred.qcmd companions).  `rotate` and `sublist` are self-hosted in
 * q.q over `#`/`_`. */

/* q `n xprev x` — n-item shift, null-filling the vacated end (ref/next.md:
 * +n is prev-by-n, -n is next); `next`/`prev` are its q.q unit shifts, so
 * every arm here is theirs too.  Any typed vector shifts as cells and fills
 * with ITS null (`1 xprev "abcde"` -> " abcd"); a generic LIST fills each
 * vacated slot with `0#first` of the ORIGINAL (`prev (1 2;"abc";`ibm)` ->
 * (`long$();1 2;"abc")).  An atom is not a list: 'type. */
ray_t* q_xprev_wrap(ray_t* nx, ray_t* x) {
    int64_t k;   /* strict cast owns the type axis; 0N rejected here */
    if (!q_type_strict_i64(nx, &k) || RAY_ATOM_IS_NULL(nx))
        return q_err(QE_TYPE);
    if (x && x->type == RAY_LIST) {
        /* fill = 0#first (a take that cannot empty degrades to ()) */
        int64_t len = q_count(x);
        if (len == 0) { ray_retain(x); return x; }
        int64_t sh = k >= 0 ? k : -k;
        if (sh > len) sh = len;
        ray_t** e = (ray_t**)ray_data(x);
        ray_t* zero = ray_i64(0);
        ray_t* fill = e[0] ? ray_take_fn(e[0], zero) : NULL;   /* owned 0#first */
        ray_release(zero);
        if (!fill || RAY_IS_ERR(fill)) {
            if (fill) ray_release(fill);
            fill = ray_list_new(1);                  /* empty () fallback */
            if (RAY_IS_ERR(fill)) return fill;
        }
        ray_t* out = ray_list_new(len);
        if (RAY_IS_ERR(out)) { ray_release(fill); return out; }
        int64_t keep = len - sh;
        for (int64_t i = 0; i < len; i++) {
            /* prev (k>=0): fills lead; next: fills trail */
            ray_t* item = (k >= 0) ? (i < sh ? fill : e[i - sh])
                                   : (i < keep ? e[i + sh] : fill);
            out = ray_list_append(out, item);        /* retains */
            if (RAY_IS_ERR(out)) { ray_release(fill); return out; }
        }
        ray_release(fill);
        return out;
    }
    if (!x || !ray_is_vec(x) || x->type == RAY_STR)
        return q_err(QE_TYPE);
    int8_t t = x->type;
    int64_t len = q_count(x);
    size_t esz = ray_sym_elem_size(t, x->attrs);        /* a sym vector's width is adaptive */
    ray_t* out = t == RAY_SYM ? ray_sym_vec_new(x->attrs & RAY_SYM_W_MASK, len > 0 ? len : 1)
                              : ray_vec_new(t, len > 0 ? len : 1);
    if (RAY_IS_ERR(out)) return out;
    if (t == RAY_SYM) ray_sym_vec_adopt_domain(out, x);
    out->len = len;
    char* o = (char*)ray_data(out);
    const char* in = len > 0 ? ray_vec_get(x, 0) : NULL;   /* strides a narrow-sym SLICE by its width; ray_data does not */
    int64_t sh = k >= 0 ? k : -k;
    if (sh > len) sh = len;
    int64_t keep = len - sh;
    int64_t vac = k >= 0 ? 0 : keep;                 /* prev-by-n vacates the head, next-by-n the tail */
    if (keep > 0) memcpy(o + (size_t)(k >= 0 ? sh : 0) * esz, in + (size_t)(k >= 0 ? 0 : sh) * esz, (size_t)keep * esz);
    /* zero IS the null for sym id 0, guid, bool and byte; the char null is the blank */
    memset(o + (size_t)vac * esz, t == RAY_CHARV ? ' ' : 0, (size_t)sh * esz);
    for (int64_t i = vac; i < vac + sh; i++) ray_vec_set_null(out, i, true);   /* the sentinel types */
    return out;
}

/* q `fills x` — forward-fill: each null takes the last preceding non-null (ref/fill.md; `fills` is the `^\`
 * fill-scan, so the result keeps x's type).  Leading nulls stay null.  Atoms and the empty general list pass
 * through; other shapes are deferred cells. */
ray_t* q_fills_wrap(ray_t* x) {
    if (x && (ray_is_atom(x) || (x->type == RAY_LIST && q_count(x) == 0))) { ray_retain(x); return x; }
    if (x && x->type == RAY_ENUM) {          /* Fill picks an item, so one domain's positions fill and keep it */
        ray_t* p = q_enum_positions_view(x);
        ray_t* r = !p || RAY_IS_ERR(p) ? p : q_fills_wrap(p);
        if (p && !RAY_IS_ERR(p)) ray_release(p);
        return r ? q_enum_stamp(r, q_enum_domain(x)) : q_err(QE_OOM);
    }
    if (!x || !ray_is_vec(x) || x->type == RAY_LIST || x->type == RAY_STR)
        return q_err(QE_NYI);
    int8_t t = x->type;
    int64_t len = q_count(x);
    size_t esz = ray_sym_elem_size(t, x->attrs);
    ray_t* out = t == RAY_SYM ? ray_sym_vec_new(x->attrs & RAY_SYM_W_MASK, len > 0 ? len : 1)
                              : ray_vec_new(t, len > 0 ? len : 1);
    if (RAY_IS_ERR(out)) return out;
    if (t == RAY_SYM) ray_sym_vec_adopt_domain(out, x);
    out->len = len;
    char* o = (char*)ray_data(out);
    const char* in = len > 0 ? ray_vec_get(x, 0) : NULL;
    const char* carry = NULL;
    for (int64_t i = 0; i < len; i++) {
        const char* cell = in + (size_t)i * esz;
        if (!q_type_vec_is_null(x, i)) carry = cell;
        memcpy(o + (size_t)i * esz, carry ? carry : cell, esz);
        if (!carry) ray_vec_set_null(out, i, true);
    }
    return out;
}

static int is_sym_t(int8_t t) { return t == RAY_SYM || t == -RAY_SYM; }

/* Bring an operand to the fill's result tag as a VECTOR, so the select loop
 * reads one uniform element array: the cast home owns every conversion
 * (q_dollar.h's reuse mandate) and an already-right tag is retained untouched,
 * which is what keeps an int-backed temporal off the double path. */
static ray_t* fill_conform(int8_t rt, ray_t* v) {
    ray_t* c;
    if (q_type_elem_tag(v) == (int8_t)-rt) { ray_retain(v); c = v; }
    else c = q_dollar_cast(rt, v);
    if (!c || RAY_IS_ERR(c)) return c;
    if (ray_is_atom(c)) { ray_t* e = ray_enlist_fn(&c, 1); ray_release(c); c = e; }
    if (!c || RAY_IS_ERR(c)) return c;
    if (c->type != rt) { ray_release(c); return q_err(QE_TYPE); }   /* never memcpy a boxed cell */
    return c;
}

/* q `x^y` — fill: coalesce nulls in y with x (kdb `^`).  x may be an atom
 * (broadcast) or a same-length vector (element-wise).  The result type is THE
 * mixed-pair law, q_type_common — ref/fill.md's "Domain and range" matrix is
 * ref/lesser.md's but for the g and s diagonals, which are the sym lane below
 * and the one added cell; a 0 answer means the pair has no fill.
 * `fills` forward-fill and the fill-scan forms are elsewhere. */
ray_t* q_fill_wrap(ray_t* x, ray_t* y) {
    if (!x || !y) return q_err(QE_TYPE);
    int xatom = ray_is_atom(x), yatom = ray_is_atom(y);

    /* ---- symbol fill ---- */
    if (is_sym_t(x->type) || is_sym_t(y->type)) {
        if (!is_sym_t(x->type) || !is_sym_t(y->type))
            return q_err(QE_TYPE);
        /* length follows y when it is a vector; a scalar y broadcasts to the
         * length of a vector x (`` `a`b`c^` `` -> 3 items), matching the
         * typed branch below. */
        int64_t len = yatom ? (xatom ? 1 : q_count(x)) : q_count(y);
        if (!xatom && !yatom && q_count(x) != len)
            return q_err(QE_LENGTH);
        ray_t* outl = ray_list_new(len > 0 ? len : 1);
        if (RAY_IS_ERR(outl)) return outl;
        for (int64_t i = 0; i < len; i++) {
            int64_t yid;
            if (yatom) yid = y->i64;
            else { ray_t* ia = ray_i64(i); ray_t* ye = ray_at_fn(y, ia); ray_release(ia);
                   if (!ye || RAY_IS_ERR(ye)) { ray_release(outl); return ye; }
                   yid = ye->i64; ray_release(ye); }
            int64_t use = yid;
            if (yid == 0) {                      /* empty/null sym -> fill */
                if (xatom) use = x->i64;
                else { ray_t* ia = ray_i64(i); ray_t* xe = ray_at_fn(x, ia); ray_release(ia);
                       if (!xe || RAY_IS_ERR(xe)) { ray_release(outl); return xe; }
                       use = xe->i64; ray_release(xe); }
            }
            ray_t* se = ray_sym(use);
            outl = ray_list_append(outl, se); ray_release(se);
            if (RAY_IS_ERR(outl)) return outl;
        }
        ray_t* c = q_list_collapse(outl); ray_release(outl);
        if (yatom && xatom) {                    /* scalar^scalar -> atom */
            ray_t* ia = ray_i64(0); ray_t* a = ray_at_fn(c, ia); ray_release(ia); ray_release(c);
            return a;
        }
        return c;
    }

    /* ---- typed fill ---- */
    int8_t xt = (int8_t)-q_type_elem_tag(x), yt = (int8_t)-q_type_elem_tag(y);
    int8_t rt = q_type_common(xt, yt);
    if (!rt && xt == RAY_GUID && yt == RAY_GUID) rt = RAY_GUID;   /* the one cell ref/fill.md adds */
    if (!rt) return q_err(QE_TYPE);
    int64_t len = yatom ? (xatom ? 1 : q_count(x)) : q_count(y);
    if (!xatom && !yatom && q_count(x) != q_count(y))
        return q_err(QE_LENGTH);
    ray_t* xc = fill_conform(rt, x);
    if (!xc || RAY_IS_ERR(xc)) return xc;
    ray_t* yc = fill_conform(rt, y);
    if (!yc || RAY_IS_ERR(yc)) { ray_release(xc); return yc; }
    if (q_count(xc) < (xatom ? 1 : len) || q_count(yc) < (yatom ? 1 : len)) {
        ray_release(xc); ray_release(yc);        /* a cast may not keep the count */
        return q_err(QE_LENGTH);
    }
    ray_t* out = ray_vec_new(rt, len > 0 ? len : 1);
    if (RAY_IS_ERR(out)) { ray_release(xc); ray_release(yc); return out; }
    out->len = len;
    int64_t esz = ray_elem_size(rt);
    const char *xd = (const char*)ray_data(xc), *yd = (const char*)ray_data(yc);
    char* o = (char*)ray_data(out);
    for (int64_t i = 0; i < len; i++) {
        int64_t xi = xatom ? 0 : i, yi = yatom ? 0 : i;
        int yn = q_type_vec_is_null(yc, yi);
        memcpy(o + i * esz, (yn ? xd + xi * esz : yd + yi * esz), (size_t)esz);
        if (yn && q_type_vec_is_null(xc, xi)) ray_vec_set_null(out, i, true);
    }
    ray_release(xc);
    ray_release(yc);
    if (!(xatom && yatom)) return out;
    ray_t* ia = ray_i64(0);                      /* scalar^scalar -> atom */
    ray_t* a = ray_at_fn(out, ia);
    ray_release(ia);
    ray_release(out);
    return a;
}

