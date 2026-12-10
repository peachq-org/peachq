/*
 *   Copyright (c) 2025-2026 Anton Kundenko <singaraiona@gmail.com>
 *   All rights reserved.

 *   Permission is hereby granted, free of charge, to any person obtaining a copy
 *   of this software and associated documentation files (the "Software"), to deal
 *   in the Software without restriction, including without limitation the rights
 *   to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 *   copies of the Software, and to permit persons to whom the Software is
 *   furnished to do so, subject to the following conditions:

 *   The above copyright notice and this permission notice shall be included in all
 *   copies or substantial portions of the Software.

 *   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *   IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *   FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *   AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *   LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *   OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *   SOFTWARE.
 */

/**   Shared helpers for eval.c split — included by arith.c, cmp.c, agg.c, etc.
 *   Small hot-path helpers are static inline; larger functions that remain in
 *   eval.c are declared extern.
 */

#ifndef RAY_LANG_INTERNAL_H
#define RAY_LANG_INTERNAL_H

#include "lang/eval.h"
#include "lang/format.h"
#include "core/types.h"
#include "mem/heap.h"
#include "table/sym.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* ══════════════════════════════════════════
 * Atom constructors
 * ══════════════════════════════════════════ */

static inline ray_t* make_i64(int64_t v) {
    ray_t* obj = ray_alloc(0);
    if (!obj) return ray_error("oom", NULL);
    obj->type = -RAY_I64;
    obj->i64 = v;
    return obj;
}

static inline ray_t* make_f64(double v) {
    ray_t* obj = ray_alloc(0);
    if (!obj) return ray_error("oom", NULL);
    obj->type = -RAY_F64;
    /* Live-infinity float model (2026-07-28, reverses single-null 2026-07-09):
     * ±Inf are ordinary values; ONLY NaN is null, canonicalized to the exact
     * NULL_F64 bit pattern so null tests / hashing see one representation. */
    obj->f64 = __builtin_isnan(v) ? NULL_F64 : v;
    return obj;
}

static inline ray_t* make_i16(int16_t v) {
    return ray_i16(v);
}

static inline ray_t* make_i32(int32_t v) {
    return ray_i32(v);
}

static inline ray_t* make_u8(uint8_t v) {
    return ray_u8(v);
}

static inline ray_t* make_bool(uint8_t v) {
    ray_t* obj = ray_alloc(0);
    if (!obj) return ray_error("oom", NULL);
    obj->type = -RAY_BOOL;
    obj->b8 = v;
    return obj;
}

/* ══════════════════════════════════════════
 * Type checks and numeric extraction
 * ══════════════════════════════════════════ */

/* The numeric vector tags, char and byte included */
static inline int numeric_tag(int8_t t) {
    return t == RAY_I64 || t == RAY_F64 || t == RAY_F32 || t == RAY_I16 || t == RAY_I32 ||
           ray_is_bytelike(t) || t == RAY_BOOL;
}
static inline int temporal_tag(int8_t t) { return RAY_IS_TEMPORAL(t) || RAY_IS_TEMPORALF(t); }

static inline int is_numeric(ray_t* x) { return numeric_tag((int8_t)-x->type); }

/* Null the atom's own lane keeps OUT OF BAND — one a vector's null test can see.
 * The byte lanes have none: `" "` answers `null` (kdb-true) but to equality it is
 * the ordinary byte 0x20.  A search that skips slots for a null needle must ask
 * THIS, not RAY_ATOM_IS_NULL, or the char null becomes unmatchable. */
static inline int atom_is_oob_null(const ray_t* x) {
    return RAY_ATOM_IS_NULL(x) && !ray_is_bytelike(-x->type);
}

/* Check if an atom is a temporal type */
static inline int is_temporal(ray_t* x) { return RAY_IS_TEMPORAL(-x->type); }

/* Every atom as_f64 has a lane for: the numerics and all temporals, the f64-backed datetime included. */
static inline int is_numeric_or_temporal(ray_t* x) {
    return is_numeric(x) || temporal_tag((int8_t)-x->type);
}

/* First-of-month day count since 2000.01.01 for a MONTH payload
 * (= (year-2000)*12 + month-1).  Hinnant days_from_civil (public domain),
 * rebased to the 2000 epoch, specialised to day==1.  Exact calendar
 * semantics: monotonic in the payload (same-type compares are exact) and
 * kdb-correct for cross-type month-vs-date/timestamp comparison (a month
 * coerces to its first day). */
static inline int64_t month_payload_as_days(int64_t p) {
    int64_t y = 2000 + (p >= 0 ? p / 12 : -((-p + 11) / 12));
    int64_t m = 1 + (p % 12 + 12) % 12;             /* 1..12 */
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;                    /* [0, 399] */
    int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5; /* day 1 → +0 */
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;  /* [0, 146096] */
    return era * 146097 + doe - 719468 - 10957;     /* rebase 1970 → 2000 */
}

/* ns per unit for the DURATION temporals (u/v/t/n), an ATOM tag; 0 = not a duration.
 * The duration/absolute split mirrors ref/add.md / ref/subtract.md:
 * durations combine to the FINER unit, absolute (p/d/m) ± duration -> p. */
static inline int64_t duration_unit_ns(int8_t t) {
    switch (-t) {
        case RAY_MINUTE:   return 60000000000LL;
        case RAY_SECOND:   return 1000000000LL;
        case RAY_TIME:     return 1000000LL;
        case RAY_TIMESPAN: return 1LL;
        default:           return 0;
    }
}

/* Convert temporal atom to nanoseconds for cross-temporal comparison.
 * DATE = days since epoch -> ns, TIME = ms since midnight -> ns,
 * TIMESTAMP = ns, MONTH = first-of-month days -> ns. */
static inline int64_t temporal_as_ns(ray_t* x) {
    /* Unit multiplies go through unsigned space: kdb infinity arithmetic is
     * raw two's-complement (basics/datatypes.md:236-240), and C signed
     * overflow (e.g. 0Wu = INT32_MAX minutes x 60e9) is UB. */
    if (x->type == -RAY_TIMESTAMP) return x->i64;
    if (x->type == -RAY_TIMESPAN)  return x->i64;
    if (x->type == -RAY_DATE)
        return (int64_t)((uint64_t)x->i32 * 86400000000000ULL);
    if (x->type == -RAY_TIME)
        return (int64_t)((uint64_t)x->i32 * 1000000ULL);
    if (x->type == -RAY_MINUTE)
        return (int64_t)((uint64_t)x->i32 * 60000000000ULL);
    if (x->type == -RAY_SECOND)
        return (int64_t)((uint64_t)x->i32 * 1000000000ULL);
    if (x->type == -RAY_MONTH)
        return (int64_t)((uint64_t)month_payload_as_days((int64_t)x->i32) *
                         86400000000000ULL);
    if (x->type == -RAY_DATETIME)
        /* f64 days -> ns; NaN nulls are guarded by callers' null checks
         * (a NaN payload converts to INT64_MIN here — harmless for the
         * ordering paths that reach this). */
        return (int64_t)(x->f64 * 86400000000000.0);
    return 0;
}

/* Extract integer value from any integer atom as int64_t */
static inline int64_t as_i64(ray_t* x) {
    if (x->type == -RAY_I64)  return x->i64;
    /* Real reads RANGE-GUARDED: ref/add.md row `e` puts real on the temporal-offset
     * path, which reads this lane, and float->int outside int64 is UB now that ±0we
     * are live values (guard shape borrowed from ray_idiv_fn). */
    if (x->type == -RAY_F32)
        return (x->f64 >= -9223372036854775808.0 && x->f64 < 9223372036854775808.0)
                   ? (int64_t)x->f64 : NULL_I64;
    if (x->type == -RAY_I32 || RAY_IS_TEMPORAL32(-x->type)) return (int64_t)x->i32;
    if (x->type == -RAY_I16)  return (int64_t)x->i16;
    if (ray_is_bytelike(-x->type))   return (int64_t)x->u8;
    return x->i64; /* fallback */
}

static inline double as_f64(ray_t* x) {
    if (x->type == -RAY_F64) return x->f64;
    if (x->type == -RAY_F32) return x->f64;   /* real atoms carry the payload in f64 */
    if (x->type == -RAY_I64) return (double)x->i64;
    if (x->type == -RAY_I32) return (double)x->i32;
    if (x->type == -RAY_I16) return (double)x->i16;
    if (ray_is_bytelike(-x->type))  return (double)x->u8;
    if (x->type == -RAY_STR && ray_str_len(x) == 1) return (double)(unsigned char)x->sdata[0];
    if (x->type == -RAY_BOOL) return (double)x->b8;
    if (RAY_IS_TEMPORAL32(-x->type)) return (double)x->i32;
    if (RAY_IS_TEMPORAL64(-x->type)) return (double)x->i64;
    if (RAY_IS_TEMPORALF(-x->type))  return x->f64;
    return (double)x->i64;
}

static inline int is_float_op(ray_t* a, ray_t* b) {
    return a->type == -RAY_F64 || b->type == -RAY_F64 ||
           a->type == -RAY_F32 || b->type == -RAY_F32;
}
/* the datetime is float-backed too */
static inline int float_lane(ray_t* a, ray_t* b) {
    return is_float_op(a, b) || a->type == -RAY_DATETIME || b->type == -RAY_DATETIME;
}

/* ══════════════════════════════════════════
 * Null/type helpers
 * ══════════════════════════════════════════ */

/* RAY_ATOM_IS_NULL and ray_typed_null are in rayforce.h */

/* ══════════════════════════════════════════
 * Type promotion — ref/add.md:65 "Range and domains" (subtract.md:69 and
 * multiply.md:86 are the same table); the one law every arith path calls
 * ══════════════════════════════════════════ */

/* Integer cells, vector tags in and out: b x h i combine to i, any j to j — a byte pair included (`0x01+0x02` is
 * 3i, the x row x column). */
static inline int8_t arith_int_type(int8_t a, int8_t b) {
    return a == RAY_I64 || b == RAY_I64 ? RAY_I64 : RAY_I32;
}

/* Char is not a number in arithmetic: a char operand reads as its code point only beside a float (row and column
 * `c` of ref/add.md, subtract.md, multiply.md, mod.md).  Atom tags, passed as the verb READS its operands — subtract
 * reads a char y as neg does (an int), mod a real x as a float — and asked after the temporal arms, which take a
 * char as an int offset. */
static inline int arith_char_refused(int8_t at, int8_t bt) {
    return (at == -RAY_CHARV || bt == -RAY_CHARV) && at != -RAY_F64 && bt != -RAY_F64;
}

/* x mod y over vector tags, 0 for 'type (ref/mod.md:60-85).  A temporal x answers its difference type (what x-x
 * gives: date/month int, timestamp timespan, datetime float, a duration itself), or float under a float divisor (a
 * date refuses one); a number modulo a temporal answers the temporal, except that a real or float x answers datetime
 * beside a date or datetime and float otherwise.  Between numbers a real or float x, or a float y, answers float, a
 * real y real, and the integers int unless a long is present. */
static inline int8_t mod_type(int8_t x, int8_t y) {
    int tx = temporal_tag(x), ty = temporal_tag(y), fx = x == RAY_F32 || x == RAY_F64;
    if ((!tx && !numeric_tag(x)) || (!ty && !numeric_tag(y)) || (tx && ty)) return 0;
    if (tx && y == RAY_F64) return x == RAY_DATE ? 0 : RAY_F64;
    if (tx) return x == RAY_DATE || x == RAY_MONTH ? RAY_I32 : x == RAY_TIMESTAMP ? RAY_TIMESPAN
                 : x == RAY_DATETIME ? RAY_F64 : x;
    if (ty) return !fx ? y : y == RAY_DATE || y == RAY_DATETIME ? RAY_DATETIME : RAY_F64;
    if (arith_char_refused((int8_t)(fx ? -RAY_F64 : -x), (int8_t)-y)) return 0;
    if (fx || y == RAY_F64) return RAY_F64;
    if (y == RAY_F32) return RAY_F32;
    return x == RAY_I64 || y == RAY_I64 ? RAY_I64 : RAY_I32;
}

/* x div y over vector tags, 0 for 'type (ref/div.md "Domain and range"): x alone decides — a temporal keeps its
 * type, a real or float answers float, a long long, and every narrower number (char included) int. */
static inline int8_t div_type(int8_t x, int8_t y) {
    if ((!temporal_tag(x) && !numeric_tag(x)) || (!temporal_tag(y) && !numeric_tag(y))) return 0;
    if (temporal_tag(x)) return x;
    if (x == RAY_F32 || x == RAY_F64) return RAY_F64;
    return x == RAY_I64 ? RAY_I64 : RAY_I32;
}

/* Floor division and its remainder on int64 counts, the products in unsigned space (kdb wraps).  A zero divisor is
 * the long null; INT64_MIN is every int64 lane's null, so callers filter it and INT64_MIN / -1 cannot arise. */
static inline int64_t floor_div64(int64_t a, int64_t b) {
    if (b == 0) return NULL_I64;
    int64_t q = a / b;
    return (a ^ b) < 0 && (int64_t)((uint64_t)q * (uint64_t)b) != a ? q - 1 : q;
}
static inline int64_t floor_mod64(int64_t a, int64_t b) {
    return b == 0 ? NULL_I64 : (int64_t)((uint64_t)a - (uint64_t)floor_div64(a, b) * (uint64_t)b);
}
/* The float lane's remainder for a nonzero b, one within 1e-12 of 0 or |b| snapped to a zero of b's sign.  The snap
 * is a bitwise select: as a branch it made the vector loop three times slower. */
static inline double floor_mod_f64(double a, double b) {
    double r = a - b * floor(a / b), z = b > 0 ? 0.0 : -0.0;
    uint64_t rb, zb, m = -(uint64_t)((fabs(r) < 1e-12) | (fabs(r - fabs(b)) < 1e-12));
    memcpy(&rb, &r, sizeof r);
    memcpy(&zb, &z, sizeof z);
    rb = (rb & ~m) | (zb & m);
    memcpy(&r, &rb, sizeof r);
    return r;
}

static inline int8_t promote_int_type(ray_t* a, ray_t* b) {
    return (int8_t)-arith_int_type((int8_t)-a->type, (int8_t)-b->type);
}

/* Row/col `e`: real with any int-family operand stays real, real with float widens. */
static inline int8_t promote_float_type(int8_t at, int8_t bt) {
    if (at == -RAY_F64 || bt == -RAY_F64) return -RAY_F64;
    return (at == -RAY_F32 || bt == -RAY_F32) ? -RAY_F32 : -RAY_F64;
}

static inline ray_t* null_for_promoted(ray_t* a, ray_t* b) {
    return ray_typed_null(is_float_op(a, b) ? promote_float_type(a->type, b->type)
                                            : promote_int_type(a, b));
}

/* ref/sum.md:212 and prd.md:115: an aggregate's range is its dyad's — b x h i sum to i,
 * j to j, e f and the durations keep their type; a char vector sums its code points to i (owner ruling
 * Dazlln). */
static inline int8_t agg_sum_type(int8_t t) {
    return t == RAY_BOOL || ray_is_bytelike(t) || t == RAY_I16 || t == RAY_I32 ? RAY_I32 : t;
}

/* releases/ChangesIn3.3.md:22 "`+/I` will give 0Ni on overflow": an int-family SUM that leaves
 * int32 range is the int null, never a wrapped value (the dyads and prd/sums/prds still wrap). */
static inline int agg_sum_overflows(int8_t out_type, int64_t sum) {
    return out_type == RAY_I32 && (sum < INT32_MIN || sum > INT32_MAX);
}

/* Result atom for a float lane.  The real arm narrows through `float`, so a real
 * result carries real precision and an IEEE single overflow reaches +/-infinity
 * (+/-0we); NaN canonicalizes, mirroring make_f64's one-representation invariant. */
static inline ray_t* make_typed_float(int8_t atom_type, double val) {
    if (atom_type != -RAY_F32) return make_f64(val);
    return ray_f32(__builtin_isnan(val) ? NULL_F32 : (float)val);
}

/* Create a result atom of the given type from an int64_t value (the int-backed temporals included) */
static inline ray_t* make_typed_int(int8_t atom_type, int64_t val) {
    switch (atom_type) {
    case -RAY_I16: return make_i16((int16_t)val);
    case -RAY_I32: return make_i32((int32_t)val);
    case -RAY_BYTE_ONLY: return make_u8((uint8_t)val);
    case -RAY_CHARV:     return ray_char((uint8_t)val);
    case -RAY_BOOL:      return make_bool(val != 0);
    case -RAY_DATE:      return ray_date(val);
    case -RAY_MONTH:     return ray_month(val);
    case -RAY_TIME:      return ray_time(val);
    case -RAY_MINUTE:    return ray_minute(val);
    case -RAY_SECOND:    return ray_second(val);
    case -RAY_TIMESTAMP: return ray_timestamp(val);
    case -RAY_TIMESPAN:  return ray_timespan(val);
    default:       return make_i64(val);
    }
}

/* A float-lane answer in its result type; an integral result outside int64 is the null (as_i64's range guard). */
static inline ray_t* float_lane_atom(int8_t rt, double v) {
    if (rt == -RAY_F64 || rt == -RAY_F32) return make_typed_float(rt, v);
    if (rt == -RAY_DATETIME) return ray_datetime(v);
    return v >= -9223372036854775808.0 && v < 9223372036854775808.0 ? make_typed_int(rt, (int64_t)v)
                                                                     : ray_typed_null(rt);
}

/* sum/prd/sums/prds over an atom: the atom itself (sum.md:21, prd.md:23; `sum 1h` is 1h).  The grids' b h c -> i
 * cells describe VECTOR input (KX tools.q ddt1), not atoms. */
static inline ray_t* agg_atom_result(ray_t* x) {
    ray_retain(x);
    return x;
}

/* ══════════════════════════════════════════
 * Type name helper
 * ══════════════════════════════════════════ */

/* Removed: type_sym_name() — use ray_type_name() directly.
 * Lowercase for atoms (negative type), uppercase for vectors (positive). */

/* ══════════════════════════════════════════
 * Truthiness
 * ══════════════════════════════════════════ */

/* Logical -- coerce to truthiness (0/nil/false = falsy, else truthy).
 * Null forms (RAY_NULL singleton and typed null atoms) are falsy. */
static inline int is_truthy(ray_t* x) {
    if (RAY_IS_NULL(x) || RAY_ATOM_IS_NULL(x)) return 0;
    if (x->type == -RAY_BOOL) return x->b8;
    if (x->type == -RAY_I64)  return x->i64 != 0;
    if (x->type == -RAY_F64)  return x->f64 != 0.0;
    return 1; /* non-null objects are truthy */
}

/* ══════════════════════════════════════════
 * Collection helpers
 * ══════════════════════════════════════════ */

static inline int is_list(ray_t* x) {
    return x && !RAY_IS_ERR(x) && x->type == RAY_LIST;
}

/* Check if x is a collection: boxed list OR typed vector */
static inline int is_collection(ray_t* x) {
    return x && !RAY_IS_ERR(x) && (x->type == RAY_LIST || ray_is_vec(x));
}

/* A SYM id taken from `col`'s cells, re-expressed in the RUNTIME domain
 * (sym-domain Phase 2).  SYM atoms are runtime-domain by design, so any
 * cell id flowing into an atom must be translated.  Fast path: a
 * runtime-domain column's ids ARE runtime ids — raw copy (exact no-op
 * while every domain is the runtime singleton).
 *
 * FILE-domain path: a lock-free read of the per-domain runtime-id LUT.
 * The FIRST LUT request interns the vocabulary into the global table —
 * sequential by contract: callers that translate inside parallel
 * workers must warm the LUT in their sequential setup first (join and
 * window setup do; see ray_sym_domain_runtime_lut in table/domain.h). */
static inline int64_t sym_id_runtime(ray_t* col, int64_t id) {
    struct ray_sym_domain_s* dom = ray_sym_vec_domain(col);
    if (dom == ray_sym_runtime_domain()) return id;
    const int64_t* lut = ray_sym_domain_runtime_lut(dom);
    if (!lut || id < 0 || id >= ray_sym_domain_count(dom)) return -1;
    return lut[id];
}

static inline int64_t sym_cell_runtime_id(ray_t* v, int64_t i) {
    return sym_id_runtime(v, ray_read_sym(ray_data(v), i, v->type, v->attrs));
}

/* The vec whose domain represents `col`'s SYM cell-id space: the col
 * itself, its first SYM segment (PARTED — all partitions resolve over
 * the root symfile's domain), or the MAPCOMMON keys vec.  NULL when
 * `col` carries no SYM cells.  (Moved here from query.c for the Task-4
 * group sweep — group key outputs adopt via this same representative.) */
static inline ray_t* sym_domain_rep(ray_t* col) {
    if (!col) return NULL;
    if (col->type == RAY_SYM) return col;
    if (RAY_IS_PARTED(col->type) &&
        RAY_PARTED_BASETYPE(col->type) == RAY_SYM) {
        ray_t** segs = (ray_t**)ray_data(col);
        for (int64_t i = 0; i < col->len; i++)
            if (segs[i] && segs[i]->type == RAY_SYM) return segs[i];
        return NULL;
    }
    if (col->type == RAY_MAPCOMMON) {
        ray_t** ptrs = (ray_t**)ray_data(col);
        return (ptrs[0] && ptrs[0]->type == RAY_SYM) ? ptrs[0] : NULL;
    }
    return NULL;
}

/* Extract the i-th element of a collection as a ray_t* atom.
 * For boxed lists, returns the stored pointer (no alloc).
 * For typed vectors, allocates a new atom.  Caller must release
 * atoms obtained from typed vectors (allocated == 1). */
static inline ray_t* collection_elem(ray_t* coll, int64_t i, int *allocated) {
    if (coll->type == RAY_LIST) {
        *allocated = 0;
        return ((ray_t**)ray_data(coll))[i];
    }
    *allocated = 1;
    if (ray_vec_is_null(coll, i))
        return ray_typed_null(-coll->type);
    void* d = ray_data(coll);
    switch (coll->type) {
        case RAY_I64:       return ray_i64(((int64_t*)d)[i]);
        case RAY_F64:       return ray_f64(((double*)d)[i]);
        case RAY_F32:       return ray_f32(((float*)d)[i]);
        case RAY_I32:       return ray_i32(((int32_t*)d)[i]);
        case RAY_I16:       return ray_i16(((int16_t*)d)[i]);
        case RAY_BOOL:      return ray_bool(((bool*)d)[i]);
        /* Atom rule (Task-3 review): the cell id is a position in the
         * COLUMN's domain; the atom must carry the runtime id. */
        case RAY_SYM:       return ray_sym(sym_cell_runtime_id(coll, i));
        case RAY_BYTE_ONLY: return ray_u8(((uint8_t*)d)[i]);
        case RAY_CHARV:     return ray_char(((uint8_t*)d)[i]);   /* char atom, not byte */
        case RAY_MONTH:     return ray_month((int64_t)((int32_t*)d)[i]);
        case RAY_DATETIME:  return ray_datetime(((double*)d)[i]);
        case RAY_DATE:      return ray_date((int64_t)((int32_t*)d)[i]);
        case RAY_TIME:      return ray_time((int64_t)((int32_t*)d)[i]);
        case RAY_MINUTE:    return ray_minute((int64_t)((int32_t*)d)[i]);
        case RAY_SECOND:    return ray_second((int64_t)((int32_t*)d)[i]);
        case RAY_TIMESTAMP: return ray_timestamp(((int64_t*)d)[i]);
        case RAY_TIMESPAN:  return ray_timespan(((int64_t*)d)[i]);
        case RAY_GUID: {
            const uint8_t* gd = ((uint8_t*)d) + i * 16;
            return ray_guid(gd);
        }
        /* RAY_CHAR removed -- char vectors no longer exist */
        case RAY_STR: {
            size_t slen = 0;
            const char* sp = ray_str_vec_get(coll, i, &slen);
            return ray_str(sp ? sp : "", sp ? slen : 0);
        }
        default:            *allocated = 0; return ray_error("type", NULL);
    }
}

/* Extract a value from an atom for storage, handling cross-type casting.
 * Returns the value as int64_t (for integer/temporal types). */
static inline int64_t elem_as_i64(ray_t* elem) {
    if (elem->type == -RAY_I64 || RAY_IS_TEMPORAL64(-elem->type) ||
        RAY_IS_TEMPORAL32(-elem->type) ||
        elem->type == -RAY_SYM) return elem->i64;
    if (elem->type == -RAY_I32)  return (int64_t)elem->i32;
    if (elem->type == -RAY_I16)  return (int64_t)elem->i16;
    if (ray_is_bytelike(-elem->type))   return (int64_t)elem->u8;
    if (elem->type == -RAY_F64 ||
        RAY_IS_TEMPORALF(-elem->type)) return (int64_t)elem->f64;
    if (elem->type == -RAY_F32)  return as_i64(elem);   /* one guarded real read */
    return elem->i64;
}

/* Store a scalar result into a typed vector at position i.
 * Returns 0 on success, -1 if the element type doesn't match. */
static inline int store_typed_elem(ray_t* vec, int64_t i, ray_t* elem) {
    if (vec->type == RAY_CHARV) {
        /* char null " " is an ORDINARY 0x20 byte, not the memset-0 sentinel;
         * otherwise charv stores exactly like u8 (chars ARE bytes). */
        ((uint8_t*)ray_data(vec))[i] =
            RAY_ATOM_IS_NULL(elem) ? 0x20 : (uint8_t)elem_as_i64(elem);
        return 0;
    }
    if (RAY_ATOM_IS_NULL(elem)) {
        /* Payload carries the width-correct sentinel. */
        switch (vec->type) {
            case RAY_F64: RAY_TEMPORALF_CASES:
                ((double*)ray_data(vec))[i] = NULL_F64; break;
            case RAY_I64: RAY_TEMPORAL64_CASES:
                ((int64_t*)ray_data(vec))[i] = NULL_I64; break;
            case RAY_I32: RAY_TEMPORAL32_CASES:
                ((int32_t*)ray_data(vec))[i] = NULL_I32; break;
            case RAY_I16:
                ((int16_t*)ray_data(vec))[i] = NULL_I16; break;
            case RAY_F32:
                ((float*)ray_data(vec))[i] = NULL_F32; break;
            default: {
                int esz = ray_elem_size(vec->type);
                memset((char*)ray_data(vec) + i * esz, 0, esz);
                break;
            }
        }
        ray_vec_set_null(vec, i, true);
        return 0;
    }
    switch (vec->type) {
        case RAY_I64:       ((int64_t*)ray_data(vec))[i]  = elem_as_i64(elem); return 0;
        case RAY_F64:       ((double*)ray_data(vec))[i]    = (elem->type == -RAY_F64) ? elem->f64 : (double)elem_as_i64(elem); return 0;
        case RAY_F32:       ((float*)ray_data(vec))[i]     = (float)as_f64(elem); return 0;
        case RAY_I32:       ((int32_t*)ray_data(vec))[i]   = (int32_t)elem_as_i64(elem); return 0;
        case RAY_I16:       ((int16_t*)ray_data(vec))[i]   = (int16_t)elem_as_i64(elem); return 0;
        case RAY_BOOL:      ((bool*)ray_data(vec))[i]      = elem->b8;  return 0;
        case RAY_BYTE_ONLY: ((uint8_t*)ray_data(vec))[i]   = (uint8_t)elem_as_i64(elem); return 0;
        case RAY_MONTH:     ((int32_t*)ray_data(vec))[i]   = (int32_t)elem_as_i64(elem); return 0;
        case RAY_DATETIME:  ((double*)ray_data(vec))[i]    = (elem->type == -RAY_F64 || elem->type == -RAY_DATETIME) ? elem->f64 : (double)elem_as_i64(elem); return 0;
        case RAY_DATE:      ((int32_t*)ray_data(vec))[i]   = (int32_t)elem_as_i64(elem); return 0;
        case RAY_TIME:      ((int32_t*)ray_data(vec))[i]   = (int32_t)elem_as_i64(elem); return 0;
        case RAY_MINUTE:    ((int32_t*)ray_data(vec))[i]   = (int32_t)elem_as_i64(elem); return 0;
        case RAY_SECOND:    ((int32_t*)ray_data(vec))[i]   = (int32_t)elem_as_i64(elem); return 0;
        case RAY_TIMESTAMP: ((int64_t*)ray_data(vec))[i]   = elem_as_i64(elem); return 0;
        case RAY_TIMESPAN:  ((int64_t*)ray_data(vec))[i]   = elem_as_i64(elem); return 0;
        /* SYM atoms are runtime-domain by design.  Runtime-domain target:
         * the id is written raw (today's behavior).  FILE-domain target
         * (a loaded column mutated in place, e.g. alter's set path):
         * reverse-lookup the atom's string in the vec's domain.  Absent
         * symbol → -1: this in-memory write cannot be represented in the
         * file vocabulary at the vec's width — per the spec's mutation
         * boundary the producer should have re-expressed the vec to the
         * runtime domain first (dict upsert does); callers treat -1 like
         * any other type mismatch (fall back to a list or skip).  We
         * deliberately do NOT intern into the shared domain here: growing
         * a persistent vocabulary as a side effect of a transient cell
         * write — and silently truncating positions wider than the vec —
         * are both worse failure modes than declining. */
        case RAY_SYM: {
            uint64_t v = (uint64_t)elem->i64;
            struct ray_sym_domain_s* dom = ray_sym_vec_domain(vec);
            if (dom != ray_sym_runtime_domain()) {
                ray_t* s = ray_sym_str(elem->i64);
                if (!s) return -1;
                int64_t pos = ray_sym_domain_find(dom, ray_str_ptr(s),
                                                  ray_str_len(s));
                if (pos < 0) return -1;
                uint8_t w = vec->attrs & RAY_SYM_W_MASK;
                if (w != RAY_SYM_W64 &&
                    (uint64_t)pos > ((1ull << (8u << w)) - 1ull))
                    return -1; /* position doesn't fit the column width */
                v = (uint64_t)pos;
            }
            ray_write_sym(ray_data(vec), i, v, vec->type, vec->attrs);
            return 0;
        }
        case RAY_GUID:      memcpy(((uint8_t*)ray_data(vec)) + i * 16, ray_guid_bytes(elem), 16); return 0;
        default: return -1;
    }
}

/* ══════════════════════════════════════════
 * Extern forward declarations — larger functions that stay in eval.c
 * ══════════════════════════════════════════ */

ray_t* atomic_map_binary_op(ray_binary_fn fn, uint16_t dag_opcode, ray_t* left, ray_t* right);
ray_t* atomic_map_unary(ray_unary_fn fn, ray_t* arg);
ray_t* to_boxed_list(ray_t* x);
ray_t* unbox_vec_arg(ray_t* x, ray_t** _bx);
ray_t* call_lambda(ray_t* lambda, ray_t** call_args, int64_t argc);
ray_t* call_fn1(ray_t* fn, ray_t* arg);
ray_t* ray_try_handle(ray_t* handler, ray_t* err_val);
ray_t* call_fn2(ray_t* fn, ray_t* a, ray_t* b);
ray_t* ray_sort(ray_t** cols, uint8_t* descs, uint8_t* nulls_first,
                uint8_t n_cols, int64_t nrows);
int    char_str_cmp(ray_t* a, ray_t* b, int *out);

/* Arithmetic builtins (formerly static in eval.c, now in arith.c) */
ray_t* ray_round_fn(ray_t* x);
ray_t* ray_floor_fn(ray_t* x);
ray_t* ray_ceil_fn(ray_t* x);
ray_t* ray_abs_fn(ray_t* x);
ray_t* ray_sqrt_fn(ray_t* x);
ray_t* ray_log_fn(ray_t* x);
ray_t* ray_exp_fn(ray_t* x);
ray_t* ray_pow_fn(ray_t* x, ray_t* y);
ray_t* ray_top_fn(ray_t* v, ray_t* n_obj);
ray_t* ray_bot_fn(ray_t* v, ray_t* n_obj);
/* Partial-sort first K largest (desc=1) / smallest (desc=0) elements of a
 * numeric vector; returns a NEW typed vec of v's type with min(K, len) elems,
 * ordered. Defined in src/ops/sort.c; reused by top_n/bot_n accumulators. */
ray_t* topk_take_vec(ray_t* v, int64_t k, uint8_t desc);
ray_t* ray_pearson_corr_fn(ray_t* x, ray_t* y);

/* In-place median (quickselect).  Caller owns the buffer; we permute
 * elements.  Returns NaN if n <= 0.  Used by aggr_med_per_group_buf in
 * query.c for the fast per-group median path. */
double ray_median_dbl_inplace(double* a, int64_t n);

/* Collection helpers (formerly static in eval.c, now in collection.c) */
int    atom_eq(ray_t* a, ray_t* b);
uint64_t ray_item_hash(ray_t* e);
/* A boxed cell as the rows hash keys it (ray_find_rows_fn), and whether it — or an item of general list c from row
 * `from` on — holds an enumeration, whose symbols that hash cannot see. */
uint64_t ray_row_item_hash(ray_t* e);
int      ray_item_has_enum(ray_t* e);
int      ray_items_have_enum(ray_t* c, int64_t from);
ray_t* list_to_typed_vec(ray_t* list, int8_t orig_vec_type);

/* Collection builtins (formerly static in eval.c, now in collection.c) */
ray_t* ray_map_fn(ray_t** args, int64_t n);
ray_t* ray_pmap_fn(ray_t** args, int64_t n);
ray_t* ray_fold_fn(ray_t** args, int64_t n);
ray_t* ray_scan_fn(ray_t** args, int64_t n);
ray_t* ray_filter_fn(ray_t* vec, ray_t* mask);
ray_t* ray_apply_fn(ray_t** args, int64_t n);
ray_t* ray_distinct_fn(ray_t* x);
ray_t* ray_in_fn(ray_t* val, ray_t* vec);
ray_t* ray_except_fn(ray_t* vec1, ray_t* vec2);
ray_t* ray_union_fn(ray_t* vec1, ray_t* vec2);
ray_t* ray_sect_fn(ray_t* vec1, ray_t* vec2);
ray_t* ray_take_fn(ray_t* vec, ray_t* n_obj);
ray_t* ray_at_fn(ray_t* vec, ray_t* idx);
ray_t* ray_find_fn(ray_t* vec, ray_t* val);
/* [*lo, *hi) of a null-free RAY_ATTR_SORTED vector holding values in [a, b] (same-type atoms; b NULL = a); false
 * when the lane does not apply — the scan owns promotion, nulls and every other type. */
bool   ray_sorted_span(ray_t* vec, ray_t* a, ray_t* b, int64_t* lo, int64_t* hi);
/* First i in [lo, hi) of a sorted vector with vec[i] >= key (upper=0) or > key (upper=1), hi when none; -1 on a lane
 * it does not serve.  key is an atom of the item type or a vector of vec's own type read at j; one storage width is
 * compared, so float NaNs and every promotion are the caller's. */
int64_t ray_sorted_bound(ray_t* vec, int64_t lo, int64_t hi, ray_t* key, int64_t j, int upper);
/* A sorted vector's bounds in probe order, over the thread pool when the probes are many: out[j] is bin's answer for
 * keys[j] (upper=1) or binr's (upper=0), the same at any thread count.  The caller skips a floating null prefix
 * with first.  Returns 1 on success, 0 for small inputs and the lanes with no batch (sym, guid), -1 on stop. */
int ray_sorted_bounds_vec(ray_t* vec, ray_t* keys, int64_t first, int upper, int64_t* out);
ray_t* ray_til_fn(ray_t* x);
ray_t* ray_reverse_fn(ray_t* x);
ray_t* ray_rand_fn(ray_t* a, ray_t* b);
ray_t* ray_bin_fn(ray_t* sorted, ray_t* val);
ray_t* ray_binr_fn(ray_t* sorted, ray_t* val);
ray_t* ray_map_left_fn(ray_t** args, int64_t n);
ray_t* ray_map_right_fn(ray_t** args, int64_t n);
ray_t* ray_fold_left_fn(ray_t** args, int64_t n);
ray_t* ray_fold_right_fn(ray_t** args, int64_t n);
ray_t* ray_scan_left_fn(ray_t** args, int64_t n);
ray_t* ray_scan_right_fn(ray_t** args, int64_t n);
ray_t* ray_enlist_fn(ray_t** args, int64_t n);

/* String builtins (formerly static in eval.c, now in str_builtin.c) */
ray_t* ray_split_fn(ray_t* str, ray_t* delim);
ray_t* ray_strlen_fn(ray_t* x);
ray_t* ray_like_fn(ray_t* x, ray_t* pattern);
ray_t* ray_sym_name_fn(ray_t* x);

/* Table builtins (formerly static in eval.c, now in table_builtin.c) */
uint16_t pivot_fn_to_agg_op(ray_t* fn);
ray_t* ray_pivot_fn(ray_t** args, int64_t n);
ray_t* ray_modify_fn(ray_t** args, int64_t n);
ray_t* ray_alter_fn(ray_t** args, int64_t n);
ray_t* ray_del_fn(ray_t** args, int64_t n);
ray_t* ray_row_fn(ray_t* tbl, ray_t* idx);
ray_t* ray_union_all_fn(ray_t* t1, ray_t* t2);
ray_t* ray_table_distinct_fn(ray_t* tbl);
ray_t* ray_unify_fn(ray_t* a, ray_t* b);

/* Concat (formerly static in eval.c, now extern for table_builtin.c) */
ray_t* ray_concat_fn(ray_t* a, ray_t* b);

/* Temporal builtins (formerly static in eval.c, now in temporal.c) */
ray_t* ray_date_clock_fn(ray_t* arg);
ray_t* ray_time_clock_fn(ray_t* arg);
ray_t* ray_timestamp_clock_fn(ray_t* arg);

/* Sort builtins (formerly static in eval.c, now in sort.c) */
ray_t* ray_asc_fn(ray_t* x);
ray_t* ray_desc_fn(ray_t* x);
ray_t* ray_iasc_fn(ray_t* x);
ray_t* ray_idesc_fn(ray_t* x);
ray_t* ray_rank_fn(ray_t* x);
ray_t* sort_table_by_keys(ray_t* tbl, ray_t* keys, uint8_t descending);
ray_t* ray_xasc_fn(ray_t* tbl, ray_t* keys);
ray_t* ray_xdesc_fn(ray_t* tbl, ray_t* keys);
ray_t* ray_xrank_fn(ray_t* n_obj, ray_t* vec);

/* System builtins (formerly static in eval.c, now in system.c) */
ray_t* ray_eval_builtin_fn(ray_t* x);
ray_t* ray_parse_builtin_fn(ray_t* x);
ray_t* ray_print_fn(ray_t** args, int64_t n);
ray_t* ray_meta_fn(ray_t* x);
ray_t* ray_gc_fn(ray_t** args, int64_t n);
ray_t* ray_system_fn(ray_t* x);
ray_t* ray_getenv_fn(ray_t* x);
/* Filesystem metadata under .fs.* (issue #36).  Lean two: size +
 * directory-list.  Existence/is-file/is-dir reachable via try on
 * either of these. */
ray_t* ray_fs_size_fn(ray_t* x);
ray_t* ray_fs_list_fn(ray_t* x);
ray_t* ray_setenv_fn(ray_t* name, ray_t* val);
ray_t* ray_quote_fn(ray_t** args, int64_t n);
ray_t* ray_return_fn(ray_t** args, int64_t n);
ray_t* ray_rc_fn(ray_t* x);
ray_t* ray_diverse_fn(ray_t* x);
ray_t* ray_get_fn(ray_t* dict, ray_t* key);
ray_t* ray_remove_fn(ray_t* dict, ray_t* key);
ray_t* ray_time_now_fn       (ray_t** args, int64_t n);
ray_t* ray_time_timer_set_fn (ray_t** args, int64_t n);
ray_t* ray_time_timer_del_fn (ray_t*  id);
ray_t* ray_env_fn(ray_t* x);
ray_t* ray_internals_fn(ray_t** args, int64_t n);
ray_t* ray_memstat_fn(ray_t** args, int64_t n);
ray_t* ray_sysinfo_fn(ray_t** args, int64_t n);
ray_t* ray_sys_args_fn(ray_t** args, int64_t n);
ray_t* ray_ser_fn(ray_t* val);
ray_t* ray_de_fn(ray_t* val);
ray_t* ray_hopen_fn(ray_t** args, int64_t n);
ray_t* ray_hclose_fn(ray_t* x);
ray_t* ray_hsend_fn(ray_t* handle, ray_t* msg);
ray_t* ray_hpost_fn(ray_t* handle, ray_t* msg);
ray_t* ray_ipc_handle_fn(ray_t** args, int64_t n);
ray_t* ray_guid_fn(ray_t* n_arg);

/* Group (formerly static in eval.c, now extern for query.c) */
ray_t* ray_group_fn(ray_t* x);

/* I/O and formatting builtins (formerly in eval.c, now in ops/builtins.c) */
ray_t* ray_println_fn(ray_t** args, int64_t n);
ray_t* ray_show_fn(ray_t** args, int64_t n);
ray_t* ray_format_fn(ray_t** args, int64_t n);
ray_t* ray_resolve_fn(ray_t** args, int64_t n);
ray_t* ray_timeit_fn(ray_t** args, int64_t n);
ray_t* ray_exit_fn(ray_t* arg);
ray_t* ray_cast_fn(ray_t* type_sym, ray_t* val);
ray_t* ray_type_fn(ray_t* val);
ray_t* ray_read_file_fn(ray_t* path_obj);
ray_t* ray_load_file_fn(ray_t* path_obj);
ray_t* ray_write_file_fn(ray_t* path_obj, ray_t* content);

/* Misc builtins (formerly in eval.c, now in ops/builtins.c) */
ray_t* ray_dict_fn(ray_t* keys, ray_t* vals);
ray_t* ray_nil_fn(ray_t* x);
ray_t* ray_where_fn(ray_t* x);
ray_t* ray_raze_fn(ray_t* x);
ray_t* ray_raze_presized(ray_t* x);
ray_t* ray_ungroup_fn(ray_t* x);
ray_t* ray_within_fn(ray_t* vals, ray_t* range);

/* Query bridge builtins (formerly in eval.c, now in ops/query.c) */
ray_t* ray_select_fn(ray_t** args, int64_t n);
ray_t* ray_window_fn(ray_t** args, int64_t n);
ray_t* ray_try_count_select_expr(ray_t* expr, int* handled);
ray_t* ray_update_fn(ray_t** args, int64_t n);
ray_t* ray_insert_fn(ray_t** args, int64_t n);
ray_t* ray_upsert_fn(ray_t** args, int64_t n);
ray_t* ray_xbar_fn(ray_t* col, ray_t* bucket);
ray_t* ray_left_join_fn(ray_t** args, int64_t n);
ray_t* ray_inner_join_fn(ray_t** args, int64_t n);
ray_t* ray_anti_join_fn(ray_t** args, int64_t n);
ray_t* ray_window_join_fn(ray_t** args, int64_t n);
ray_t* ray_window_join1_fn(ray_t** args, int64_t n);
ray_t* ray_asof_join_fn(ray_t** args, int64_t n);
/* The match alone: per left row the right row asof-join gives it on (eq_syms..., time_sym), -1 for none, as an owned
 * I64 vector; or the error.  The row is bin's, the last at or below the left time; fwd asks for binr's, the first at
 * or above it. */
ray_t* ray_asof_rows(ray_t* left_table, ray_t* right_table, const int64_t* eq_syms, uint8_t n_eq, int64_t time_sym,
                     bool fwd);

/* Convenience wrapper: atomic_map_binary with no DAG opcode */
static inline ray_t* atomic_map_binary(ray_binary_fn fn, ray_t* left, ray_t* right) {
    return atomic_map_binary_op(fn, 0, left, right);
}

#endif /* RAY_LANG_INTERNAL_H */
