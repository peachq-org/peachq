// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* ops/q_rand.c — the `?` roll / deal / permute / generate domain, drawing from
 * the ONE rng owner (core/rand.h), so `\S` reproduces every arm alike.
 *
 * Split from ops/q_list.c (corridor pass, 2026-07-22) — pure function moves;
 * the shared internal surface lives in q_registry_internal.h. */
#define _POSIX_C_SOURCE 200809L
#include "qlang/q_count.h"
#include "qlang/q_registry_internal.h" /* the split's shared surface — brings qlang/q_registry.h + qlang/q_ops.h */
#include "qlang/base/q_err.h"
#include "qlang/ops/q_dollar.h" /* q_dollar_cast — THE conversion home */
#include "qlang/ops/q_index.h"  /* q_index_at — out-of-range index yields typed nulls */
#include "core/rand.h"     /* THE rng owner */
#include "core/pardbg.h"
#include "core/runner.h"
#include "ops/ops.h"       /* RAY_PARALLEL_THRESHOLD */
#include "table/sym.h"     /* ray_sym_intern, RAY_SYM_W64 — sym generate */
#include <math.h>          /* nextafter/nextafterf — float roll clamp */
#include <stdint.h>
#include <stdlib.h>        /* malloc, free */
#include <string.h>        /* memcpy, memset */

/* ===== `?` GENERATE arms (ref/deal.md "Generate") ===========================
 * Element k of every roll is a function of the counter taken and k alone
 * (core/rand.h), so the runner may cut the rows anywhere: any thread count
 * draws the same answer. */
enum { ROLL_BELOW, ROLL_BYTE, ROLL_FULL, ROLL_F64, ROLL_F32, ROLL_GUID };
typedef struct {
    int kind, w;   /* w: ROLL_FULL's integer width */
    uint8_t off;   /* ROLL_BYTE: added to each draw */
    uint64_t c, m;
    int64_t at;    /* the chunk's first row */
    double fy;
    void* out;
} roll_t;

static void roll_rows(void* ctx, uint32_t task, int64_t s, int64_t e) {
    (void)task;
    const roll_t* r = ctx;
    uint64_t c = r->c;
    s += r->at;
    e += r->at;
    switch (r->kind) {
    case ROLL_BELOW:
        for (int64_t k = s; k < e; k++) ((int64_t*)r->out)[k] = (int64_t)ray_rand_below_at(c, k, r->m);
        break;
    case ROLL_BYTE:
        for (int64_t k = s; k < e; k++) ((uint8_t*)r->out)[k] = (uint8_t)(r->off + ray_rand_below_at(c, k, r->m));
        break;
    case ROLL_FULL: {   /* never 0N, -0W or 0W: a roll must not fabricate nulls or infinities */
        int sh = 64 - r->w;
        int64_t hi = (int64_t)(UINT64_MAX >> (sh + 1)), lo = -hi - 1;
        for (int64_t k = s; k < e; k++) {
            uint64_t x = ray_rand_at(c, k);
            int64_t v = (int64_t)(x << sh) >> sh;
            for (uint64_t j = 0; v == lo || v == lo + 1 || v == hi; j++) v = (int64_t)(ray_rand_at(x, j) << sh) >> sh;
            ((int64_t*)r->out)[k] = v;
        }
        break;
    }
    case ROLL_F64:      /* 53 bits, each exact in a double; a rounding hit at the top is clamped back below y */
        for (int64_t k = s; k < e; k++) {
            double v = r->fy * ((double)(ray_rand_at(c, k) >> 11) * 0x1p-53);
            ((double*)r->out)[k] = v >= r->fy && r->fy > 0 ? nextafter(r->fy, 0.0) : v;
        }
        break;
    case ROLL_F32:
        for (int64_t k = s; k < e; k++) {
            float v = (float)(r->fy * ((double)(ray_rand_at(c, k) >> 11) * 0x1p-53));
            ((float*)r->out)[k] = v >= (float)r->fy && r->fy > 0 ? nextafterf((float)r->fy, 0.0f) : v;
        }
        break;
    case ROLL_GUID:     /* two draws, version 4 and variant 10 stamped over them */
        for (int64_t k = s; k < e; k++) {
            uint64_t d[2] = {ray_rand_at(c, 2 * (uint64_t)k), ray_rand_at(c, 2 * (uint64_t)k + 1)};
            uint8_t* g = (uint8_t*)r->out + k * 16;
            memcpy(g, d, 16);
            g[6] = (g[6] & 0x0F) | 0x40;
            g[8] = (g[8] & 0x3F) | 0x80;
        }
        break;
    }
}

/* n rows into r->out, a chunk per run so an interrupt is polled between them; 0 when interrupted. */
static int roll_run(roll_t* r, int64_t n) {
    const int64_t chunk = INT64_C(1) << 22;
    r->c = ray_rand_take(r->kind == ROLL_GUID ? 2 * n : n);
    for (r->at = 0; r->at < n; r->at += chunk) {
        if (ray_interrupted()) return 0;
        ray_run_plan_t plan = ray_run_plan(n - r->at < chunk ? n - r->at : chunk, ray_pardbg_min(RAY_PARALLEL_THRESHOLD));
        ray_run(&plan, roll_rows, r);
    }
    return 1;
}

static ray_t* roll_vec(int8_t type, roll_t r, int64_t n) {
    ray_t* out = ray_vec_new(type, n > 0 ? n : 1);
    if (!out || RAY_IS_ERR(out)) return out ? out : q_err(QE_OOM);
    out->len = n;
    r.out = ray_data(out);
    if (!roll_run(&r, n)) { ray_release(out); return q_err(QE_STOP); }
    return out;
}

/* n?`m — n symbols of m chars each from "abcdefghijklmnop", one draw a symbol;
 * m is the numeric symbol's NAME (`2 -> 2), 1<=m<=8 -> 'length otherwise
 * (unpinned error class; chosen to mirror the docs' n<=8 bound).  distinct
 * (deal) redraws a repeat from the draw's side stream, with a linear scan over
 * accepted ids — fine at the 16^m<=4.3e9 space for practical n; n>16^m is
 * 'length. */
static ray_t* gen_syms(int64_t n, ray_t* ysym, int distinct) {
    static const char letters[] = "abcdefghijklmnop";
    ray_t* nm = ray_sym_str(ysym->i64);
    if (!nm || RAY_IS_ERR(nm))
        return nm ? nm : q_err(QE_TYPE);
    const char* s = ray_str_ptr(nm);
    size_t sl = ray_str_len(nm);
    int64_t m = 0;
    int numeric = sl > 0 && sl <= 2;
    for (size_t i = 0; numeric && i < sl; i++) {
        if (s[i] < '0' || s[i] > '9') numeric = 0;
        else m = m * 10 + (s[i] - '0');
    }
    ray_release(nm);
    if (!numeric)
        return q_err(QE_TYPE);
    if (m < 1 || m > 8)
        return q_err(QE_LENGTH);
    if (distinct) {
        int64_t space = 1;
        for (int64_t j = 0; j < m; j++) space *= 16;
        if (n > space)
            return q_err(QE_LENGTH);
    }
    ray_t* out = ray_sym_vec_new(RAY_SYM_W64, n > 0 ? n : 1);
    if (!out || RAY_IS_ERR(out)) return out ? out : q_err(QE_OOM);
    uint64_t c = ray_rand_take(n);
    for (int64_t i = 0; i < n; i++) {
        if ((i & 0xFFFF) == 0 && ray_interrupted()) { ray_release(out); return q_err(QE_STOP); }
        char buf[8];
        int64_t id;
        uint64_t x = ray_rand_at(c, (uint64_t)i);
        for (uint64_t r = 0;; x = ray_rand_at(x, r++)) {
            for (int64_t j = 0; j < m; j++) buf[j] = letters[(x >> (4 * j)) & 15];
            id = ray_sym_intern(buf, (size_t)m);
            if (!distinct) break;
            const int64_t* got = (const int64_t*)ray_data(out);
            int dup = 0;
            for (int64_t k = 0; k < i; k++) if (got[k] == id) { dup = 1; break; }
            if (!dup) break;
        }
        out = ray_vec_append(out, &id);
        if (!out || RAY_IS_ERR(out)) return out ? out : q_err(QE_OOM);
    }
    return out;
}

/* n?f — uniform floats in [0,y); result is y's type (F64 float / F32 real). */
static ray_t* gen_floats(int64_t n, ray_t* y) {
    double fy;
    int f32 = (y->type == -RAY_F32);
    if (!q_type_strict_f64(y, &fy) || fy != fy || fy < 0)
        return q_err(QE_DOMAIN);
    return roll_vec(f32 ? RAY_F32 : RAY_F64, (roll_t){.kind = f32 ? ROLL_F32 : ROLL_F64, .fy = fy}, n);
}

/* n?t — temporal roll, uniform on [0,y) over the backing payload (ref/deal.md:
 * "float, temporal >=0 -> 0 to y"; `4?2012.09m` is its transcript).  Draw an
 * i64 within the backing payload range, then re-tag through q_dollar_cast — THE
 * one conversion home (q_registry.h) — so the payload->temporal law stays
 * there.  y=0 degenerates
 * to all-zero items (the float row's y*0 behaviour); y<0 or null -> the
 * pinned float-bound class 'domain. */
static ray_t* gen_temporal(int64_t n, ray_t* y) {
    int8_t tag = (int8_t)-y->type;
    ray_t* v;
    if (RAY_IS_TEMPORALF(tag)) {              /* datetime rides the float roll
                                               * (q_type_strict_f64 reads its payload) */
        v = gen_floats(n, y);
    } else {
        int64_t m = RAY_IS_TEMPORAL64(tag) ? y->i64 : (int64_t)y->i32;
        if (m < 0) return q_err(QE_DOMAIN);   /* nulls are negative sentinels */
        v = roll_vec(RAY_I64, (roll_t){.kind = ROLL_BELOW, .m = (uint64_t)m}, n);
    }
    if (!v || RAY_IS_ERR(v)) return v;
    ray_t* r = q_dollar_cast(tag, v);
    ray_release(v);
    return r;
}

/* n?" " — chars drawn from .Q.a (ref/deal.md y-table row `" " -> .Q.a`).
 * Result is a RAY_STR atom = the string model's char list (provisional,
 * ARCHITECTURE.md). */
static ray_t* gen_chars(int64_t n) {
    char stackb[1024] = "";
    char* b = (n < (int64_t)sizeof stackb) ? stackb : malloc((size_t)n + 1);
    if (!b) return q_err(QE_WSFULL);
    roll_t r = {.kind = ROLL_BYTE, .m = 26, .off = 'a', .out = b};
    ray_t* s = roll_run(&r, n) ? ray_str(b, (size_t)n) : q_err(QE_STOP);
    if (b != stackb) free(b);
    return s;
}

/* Floyd's sample keeps its picks in a set of int64s, open-addressed, -1 empty; 0 when v was already in. */
static int set_add(int64_t* set, uint64_t mask, int sh, int64_t v) {
    for (uint64_t h = ((uint64_t)v * 0x9e3779b97f4a7c15ULL) >> sh;; h = (h + 1) & mask) {
        if (set[h] == v) return 0;
        if (set[h] < 0) { set[h] = v; return 1; }
    }
}

/* Deal n distinct values from [0,total) in random order (kdb deal / permute).
 * Far below the range (n·8 < total) Floyd's algorithm then a shuffle of the n
 * picks keep memory O(n), so `-1000?1000000000000` never materialises its range; else a
 * partial Fisher-Yates over `til total`.  Every index comes from the bounded
 * draw: a raw `% range` biases every permutation.  Result is an owned I64
 * vector. */
static ray_t* deal_indices(int64_t n, int64_t total) {
    if (n < 0) return q_err(QE_DOMAIN);
    if (n > total) return q_err(QE_LENGTH);
    int floyd = n <= (total - 1) / 8;
    ray_t* arr = ray_vec_new(RAY_I64, floyd ? (n > 0 ? n : 1) : (total > 0 ? total : 1));
    if (!arr || RAY_IS_ERR(arr)) return arr ? arr : q_err(QE_OOM);
    int64_t* a = (int64_t*)ray_data(arr);
    if (!floyd) {
        uint64_t c = ray_rand_take(n);
        for (int64_t i = 0; i < total; i++) a[i] = i;
        for (int64_t i = 0; i < n; i++) {
            int64_t j = i + (int64_t)ray_rand_below_at(c, (uint64_t)i, (uint64_t)(total - i));
            int64_t t = a[i]; a[i] = a[j]; a[j] = t;
        }
        arr->len = n;
        return arr;
    }
    int bits = 4;
    while ((INT64_C(1) << bits) < 2 * n) bits++;
    int64_t* set = malloc(sizeof(int64_t) << bits);
    if (!set) { ray_release(arr); return q_err(QE_WSFULL); }
    memset(set, 0xff, sizeof(int64_t) << bits);
    uint64_t c = ray_rand_take(2 * n);
    for (int64_t i = 0; i < n; i++) {
        int64_t j = total - n + i;
        int64_t t = (int64_t)ray_rand_below_at(c, (uint64_t)i, (uint64_t)j + 1);
        if (!set_add(set, (UINT64_C(1) << bits) - 1, 64 - bits, t)) set_add(set, (UINT64_C(1) << bits) - 1, 64 - bits, t = j);
        a[i] = t;
    }
    free(set);
    for (int64_t i = n - 1; i > 0; i--) {
        int64_t j = (int64_t)ray_rand_below_at(c, (uint64_t)(n + i), (uint64_t)i + 1);
        int64_t t = a[i]; a[i] = a[j]; a[j] = t;
    }
    arr->len = n;
    return arr;
}

/* Deal/permute n indices then gather them from the list y (collapsed). */
static ray_t* deal_pick(int64_t n, ray_t* y) {
    ray_t* idx = deal_indices(n, q_count(y));
    if (!idx || RAY_IS_ERR(idx)) return idx;
    ray_t* out = ray_at_fn(y, idx);
    ray_release(idx);
    if (out && out->type == RAY_LIST) { ray_t* c = q_list_collapse(out); ray_release(out); return c; }
    return out;
}

/* q `x?y` — roll / deal / pick / generate + the find dispatch (type-dispatch
 * on the operands).
 *   list ? y   -> find (q_search_find, ops/q_search.c — dict reverse lookup rides it)
 *   n ? int    -> roll: n randoms in til int, typed as int (short/int/long/byte)
 *   n ? list   -> pick: n random indices gathered from the list
 *   -n ? m / 0N ? m -> deal / permute (deal_indices)
 *   generate arms (`m sym, float, temporal, " ", 0b, 0x0, 0h, 0, 0i, 0Ng) ->
 *   gen_* and roll_vec above.  Deferred cells (error, never a wrong answer):
 *   non-" " char pick (string model), deal of 0h/0/0i/0x0. */
ray_t* q_roll_wrap(ray_t* x, ray_t* y) {
    ray_t* ee = q_enum_extend_try(x, y);   /* `x?y` Enum Extend: sym handle ? syms */
    if (ee) return ee;
    if (x && (x->type == RAY_DICT || q_type_is_table(x) ||
              ray_is_vec(x) || x->type == RAY_LIST))
        return q_search_find(x, y);         /* find / dict + keyed reverse lookup */
    int64_t nx;
    if (!q_type_strict_i64(x, &nx)) return q_err(QE_TYPE);
    if (RAY_ATOM_IS_NULL(x)) {                  /* 0N ? y — permute all items */
        if (y && (y->type == -RAY_I64 || y->type == -RAY_I32)) {
            int64_t m = q_type_iatom_val(y);
            if (m < 0) return q_err(QE_TYPE);
            return deal_indices(m, m);
        }
        if (y && (ray_is_vec(y) || y->type == RAY_LIST)) return deal_pick(q_count(y),
                                                                          y);
        return q_err(QE_NYI);
    }
    int deal = nx < 0;
    int64_t n = deal ? -nx : nx;
    if (y && (ray_is_vec(y) || y->type == RAY_LIST)) {
        if (deal) return deal_pick(n, y);     /* -n?list — deal, no replacement */
        if (q_count(y) == 0) {
            /* n?empty indexes past the end: n nulls of y's type, so rand stays {first 1?x} */
            ray_t* zero = ray_i64(0);
            ray_t* cnt = ray_i64(n);
            ray_t* idx = ray_take_fn(zero, cnt);
            ray_release(zero);
            ray_release(cnt);
            if (!idx || RAY_IS_ERR(idx)) return idx;
            ray_t* out = q_index_at(y, &idx, 1);
            ray_release(idx);
            return out;
        }
        ray_t* idx = roll_vec(RAY_I64, (roll_t){.kind = ROLL_BELOW, .m = (uint64_t)q_count(y)}, n);
        if (!idx || RAY_IS_ERR(idx)) return idx;
        ray_t* out = ray_at_fn(y, idx);
        ray_release(idx);
        if (out && out->type == RAY_LIST) {
            ray_t* c = q_list_collapse(out);
            ray_release(out);
            return c;
        }
        return out;
    }
    if (y && y->type < 0) {
        /* ---- generate arms: ONE switch over the value band, total by
         * -Wswitch + -Werror (no `default:` — a missing tag refuses to
         * build; structural leftovers return AFTER the switch). ---- */
        switch ((ray_type_e)-y->type) {
        case RAY_LIST:                          /* dead arm: an atom tag is strictly negative */
            break;
        case RAY_GUID:                          /* n?0Ng / -n?0Ng.
             * Deal reuses the same generator: distinctness rests on the
             * 122-bit space (collisions negligible); kdb's process/time deal
             * seed nuance is NOT reproduced (recorded divergence). */
            if (!RAY_ATOM_IS_NULL(y))
                return q_err(QE_TYPE);   /* guid generate needs 0Ng */
            return roll_vec(RAY_GUID, (roll_t){.kind = ROLL_GUID}, n);
        case RAY_BOOL: case RAY_BYTE_ONLY: case RAY_I16: case RAY_I32: case RAY_I64: {
            int8_t tag = (int8_t)-y->type;     /* til y, typed as y (n?1b is all 0b) */
            if (deal && tag == RAY_BOOL) return q_err(QE_TYPE);
            int64_t m = tag == RAY_BOOL ? y->b8 : tag == RAY_BYTE_ONLY ? y->u8 : q_type_iatom_val(y);
            if (m == 0 && deal) return q_err(QE_NYI);
            if (m == 0 && tag == RAY_BOOL) return roll_vec(RAY_BOOL, (roll_t){.kind = ROLL_BYTE, .m = 2}, n);
            if (m == 0 && tag == RAY_BYTE_ONLY) return roll_vec(RAY_BYTE_ONLY, (roll_t){.kind = ROLL_BYTE, .m = 256}, n);
            if (m < 0) return q_err(QE_DOMAIN);  /* nulls are negative sentinels */
            ray_t* v;
            if (m == 0)                         /* n?0 / n?0i / n?0h — the full range, as longs narrowed below */
                v = roll_vec(RAY_I64, (roll_t){.kind = ROLL_FULL, .w = tag == RAY_I64 ? 64 : tag == RAY_I32 ? 32 : 16}, n);
            else if (deal)
                v = deal_indices(n, m);         /* -n?m — deal, no replacement */
            else
                v = roll_vec(RAY_I64, (roll_t){.kind = ROLL_BELOW, .m = (uint64_t)m}, n);
            if (!v || RAY_IS_ERR(v) || tag == RAY_I64) return v;
            ray_t* r = q_dollar_cast(tag, v);
            ray_release(v);
            return r;
        }
        case RAY_F32: case RAY_F64:
            if (deal) return q_err(QE_TYPE);
            return gen_floats(n, y);          /* n?f uniform [0,y) */
        case RAY_STR:                           /* legacy 1-char string blank */
            if (deal) return q_err(QE_TYPE);
            if (ray_str_len(y) == 1 && ray_str_ptr(y)[0] == ' ')
                return gen_chars(n);
            return q_err(QE_NYI);
        case RAY_ENUM:                          /* n?enum-atom: no generate law */
            return q_err(QE_TYPE);
        case RAY_CHARV:                         /* char atom: only `" "` has a
             * roll law (-> .Q.a); pick-from-string is a stage-2+ cell. */
            if (deal) return q_err(QE_TYPE);
            if (y->u8 == ' ') return q_str_charv_out(gen_chars(n));
            return q_err(QE_NYI);
        case RAY_SYM:
            return gen_syms(n, y, deal);      /* n?`m sym roll / deal */
        case RAY_TIMESTAMP: case RAY_MONTH: case RAY_DATE: case RAY_DATETIME:
        case RAY_TIMESPAN: case RAY_MINUTE: case RAY_SECOND: case RAY_TIME:
            /* the doc's "float, temporal" row is Roll-only -> deal is 'type
             * exactly as the float arm above */
            if (deal) return q_err(QE_TYPE);
            return gen_temporal(n, y);
        }
    }
    return q_err(QE_NYI);   /* structural atom y (lambda, ...): no roll law */
}
