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

/*  Collection / higher-order builtins — extracted from eval.c  */

#include "lang/internal.h"
#include "core/types.h"
#include "core/pool.h"
#include "core/pardbg.h"
#include "core/runner.h"
#include "core/rand.h"     /* ray_rand_below — the roll draw */
#include "mem/sys.h"
#include "ops/hash.h"
#include "ops/internal.h"   /* col_propagate_str_pool */
#include "ops/idxop.h"
#include "ops/ops.h"
#include <stdlib.h>
#include <string.h>

/* ══════════════════════════════════════════
 * The open-addressing hash set behind distinct, Find, in, union, except and sect: O(n+m) for O(n×m).
 *
 * A fixed-width lane keeps its keys INLINE in the slots, so a probe compares without loading the data, and is built
 * and probed a batch at a time: the keys are read by one lane switch per batch, hashed, their slots prefetched,
 * then walked.  A key is the row's value under the lane's equality: a float's bits with -0 as 0, a non-null NaN no
 * key at all (it equals nothing).  Every other shape — strings, a boxed list, a probe of another type or sym domain
 * — is the ROW lane: slots hold row indexes, compared through hs_eq_rows.
 * Nulls share one bucket outside the table, mirroring atom_eq (all OUT-OF-BAND nulls compare equal; a byte lane
 * has none — see atom_is_oob_null).
 *
 * The table is sized once (hashset_build), so it never grows.  The slot is the hash's LOW bits, which leaves the
 * high bits to partition a threaded build by.
 * ══════════════════════════════════════════ */

#define HS_EMPTY ((int64_t)-1)
#define HS_BATCH 64

/* lane = slot kind << 4 | how a row is read: 32-bit keys, 64-bit keys (a sym id at any cell width), guids, rows */
enum { HS_U8, HS_U16, HS_U32, HS_F32, HS_SYM8 = 0x10, HS_SYM16, HS_SYM32, HS_U64, HS_F64, HS_GUID = 0x20, HS_ROW = 0x30 };
enum { HS_KEY, HS_NULL, HS_NAN };   /* what a batch row is */

typedef struct hashset_t {
    void*    slots;        /* cap slots of the lane's kind, all-ones = empty */
    ray_t*   block;        /* backing alloc for slots */
    uint64_t mask;         /* cap - 1, cap a power of 2 */
    int64_t  null_idx;     /* row index of the first null, HS_EMPTY for none */
    ray_t*   src;          /* the build side */
    int8_t   src_type;
    uint8_t  lane;
    void*    src_data;
} hashset_t;

#define ITEM_HASH_DEPTH 64

/* -0.0 is 0.0 and every NaN the one null to each equality here, so a float lane never hashes its bytes */
static uint64_t item_hash_float(double v) { return v != v ? 0 : ray_hash_f64(v); }

static uint64_t item_hash_at(ray_t* e, int depth, int blank) {
    if (!e || atom_is_oob_null(e) || (depth < blank && RAY_ATOM_IS_NULL(e))) return 0;
    if (is_numeric(e)) return ray_hash_f64(as_f64(e));
    if (e->type < 0)
        switch (e->type) {
            case -RAY_SYM:       return ray_hash_i64(e->i64);
            case -RAY_DATE:
            case -RAY_TIME:
            case -RAY_MONTH:
            case -RAY_MINUTE:
            case -RAY_SECOND:    return ray_hash_i64((int64_t)e->i32);
            case -RAY_TIMESTAMP:
            case -RAY_TIMESPAN:  return ray_hash_i64(e->i64);
            case -RAY_DATETIME:  return ray_hash_f64(e->f64);
            case -RAY_GUID:      return ray_hash_bytes(ray_guid_bytes((ray_t*)e), 16);
            case -RAY_STR:       return ray_hash_bytes(ray_str_ptr(e), ray_str_len(e));
            default:             return ray_hash_i64((int64_t)e->type);
        }
    int64_t n = e->len;
    uint64_t h = ray_hash_i64(((int64_t)e->type << 40) ^ n);
    const void* d = ray_data(e);
    switch (e->type) {
        case RAY_CHARV:     return ray_hash_bytes(d, (size_t)n);   /* a STR cell's hash: both spell one string */
        case RAY_BOOL: case RAY_BYTE_ONLY: case RAY_I16: case RAY_I32: case RAY_I64: case RAY_GUID: case RAY_ENUM:
        RAY_TEMPORAL32_CASES: RAY_TEMPORAL64_CASES:
            return ray_hash_combine(h, ray_hash_bytes(d, (size_t)n * ray_elem_size(e->type)));
        case RAY_F64: RAY_TEMPORALF_CASES:
            for (int64_t i = 0; i < n; i++) h = ray_hash_combine(h, item_hash_float(((const double*)d)[i]));
            return h;
        case RAY_F32:
            for (int64_t i = 0; i < n; i++) h = ray_hash_combine(h, item_hash_float(((const float*)d)[i]));
            return h;
        case RAY_SYM:
            for (int64_t i = 0; i < n; i++) h = ray_hash_combine(h, ray_hash_i64(sym_cell_runtime_id(e, i)));
            return h;
        case RAY_STR:
            for (int64_t i = 0; i < n; i++) {
                size_t l = 0;
                const char* p = ray_str_vec_get(e, i, &l);
                h = ray_hash_combine(h, ray_hash_bytes(p ? p : "", p ? l : 0));
            }
            return h;
        case RAY_LIST:
            if (depth >= ITEM_HASH_DEPTH) return h;
            for (int64_t i = 0; i < n; i++) h = ray_hash_combine(h, item_hash_at(((ray_t**)d)[i], depth + 1, blank));
            return h;
        default:            return ray_hash_i64((int64_t)e->type);   /* a dict, table or function: by its tag alone */
    }
}

/* A boxed list's item by its content, so whatever atom_eq or q's Find calls equal shares a hash: an atom of any
 * numeric type through f64, a vector (type-strict to both) by tag, count and payload.  One exception, kept for the
 * answers it gives: above depth `blank` the blank char buckets as a null, apart from the 32 atom_eq meets it with —
 * every depth for group (its old hash), the top item for the hashset (which tagged a nested one), none for the row
 * hash, new to boxed cells. */
uint64_t ray_item_hash(ray_t* e) { return item_hash_at(e, 0, ITEM_HASH_DEPTH + 1); }
uint64_t ray_row_item_hash(ray_t* e) { return item_hash_at(e, 0, 0); }

/* q's Find meets an enumeration with its symbols, which no hash here can see */
static int item_has_enum(ray_t* e, int depth) {
    if (!e) return 0;
    if (e->type == RAY_ENUM || e->type == -RAY_ENUM) return 1;
    if (e->type != RAY_LIST || depth >= ITEM_HASH_DEPTH) return 0;
    for (int64_t i = 0; i < e->len; i++) if (item_has_enum(((ray_t**)ray_data(e))[i], depth + 1)) return 1;
    return 0;
}

/* Hash a single row at index i in src.  Mirrors atom_eq's coercion
 * rules: numeric types normalize through f64 so an I64 atom and an
 * F64 atom holding the same value collide (boxed-list path only — a
 * typed vec is homogeneous, so the dispatch picks one branch). */
static uint64_t hs_hash_row(ray_t* src, int64_t i, int8_t t, void* data) {
    switch (t) {
        case RAY_I64:       return ray_hash_i64(((const int64_t*)data)[i]);
        case RAY_I32:       return ray_hash_i64((int64_t)((const int32_t*)data)[i]);
        case RAY_I16:       return ray_hash_i64((int64_t)((const int16_t*)data)[i]);
        RAY_BYTE_CASES:     return ray_hash_i64((int64_t)((const uint8_t*)data)[i]);
        case RAY_BOOL:      return ray_hash_i64((int64_t)((const bool*)data)[i]);
        case RAY_F64:
        RAY_TEMPORALF_CASES:
                            return ray_hash_f64(((const double*)data)[i]);
        /* widen so a real and an f64 of the same value land in one bucket */
        case RAY_F32:       return ray_hash_f64((double)((const float*)data)[i]);
        case RAY_DATE:      return ray_hash_i64((int64_t)((const int32_t*)data)[i]);
        case RAY_MONTH:     return ray_hash_i64((int64_t)((const int32_t*)data)[i]);
        case RAY_TIME:      return ray_hash_i64((int64_t)((const int32_t*)data)[i]);
        case RAY_MINUTE:    return ray_hash_i64((int64_t)((const int32_t*)data)[i]);
        case RAY_SECOND:    return ray_hash_i64((int64_t)((const int32_t*)data)[i]);
        case RAY_TIMESTAMP: return ray_hash_i64(((const int64_t*)data)[i]);
        case RAY_TIMESPAN:  return ray_hash_i64(((const int64_t*)data)[i]);
        case RAY_SYM: {
            /* Hashes the raw cell id, i.e. the BUILD side's id space.
             * Cross-domain probes never reach this hash — they are
             * translated into the build side's domain up front in
             * hashset_find_xrow (sym-domain Phase 2). */
            uint64_t s = ray_read_sym(data, i, src->type, src->attrs);
            return ray_hash_i64((int64_t)s);
        }
        case RAY_GUID:
            return ray_hash_bytes((const uint8_t*)data + i * 16, 16);
        case RAY_STR: {
            size_t l = 0;
            const char* p = ray_str_vec_get(src, i, &l);
            return p ? ray_hash_bytes(p, l) : 0;
        }
        case RAY_LIST:      return item_hash_at(((ray_t**)data)[i], 0, 1);
        default:
            return ray_hash_i64(i);
    }
}

/* Compare two rows for equality, dispatched the same way as the hash. */
static int hs_eq_rows(ray_t* a_src, int64_t ai, int8_t at, void* a_data,
                      ray_t* b_src, int64_t bi, int8_t bt, void* b_data) {
    if (at == bt && at != RAY_LIST) {
        switch (at) {
            case RAY_I64:       return ((const int64_t*)a_data)[ai] == ((const int64_t*)b_data)[bi];
            case RAY_I32:       return ((const int32_t*)a_data)[ai] == ((const int32_t*)b_data)[bi];
            case RAY_I16:       return ((const int16_t*)a_data)[ai] == ((const int16_t*)b_data)[bi];
            RAY_BYTE_CASES:     return ((const uint8_t*)a_data)[ai] == ((const uint8_t*)b_data)[bi];
            case RAY_BOOL:      return ((const bool*)a_data)[ai] == ((const bool*)b_data)[bi];
            case RAY_F64:
            RAY_TEMPORALF_CASES:
                                return ((const double*)a_data)[ai] == ((const double*)b_data)[bi];
            case RAY_F32:       return ((const float*)a_data)[ai] == ((const float*)b_data)[bi];
            RAY_TEMPORAL32_CASES:     return ((const int32_t*)a_data)[ai] == ((const int32_t*)b_data)[bi];
            RAY_TEMPORAL64_CASES: return ((const int64_t*)a_data)[ai] == ((const int64_t*)b_data)[bi];
            case RAY_SYM: {
                /* Raw index equality is only meaningful within ONE id
                 * space — gate on domain identity (sym-domain Phase 2);
                 * cross-domain rows fall through to the boxed compare
                 * below (collection_elem re-expresses through each
                 * cell's domain).  Pre-flip both sides are the runtime
                 * singleton: byte-identical fast path. */
                if (ray_sym_vec_domain(a_src) != ray_sym_vec_domain(b_src))
                    break;
                uint64_t sa = ray_read_sym(a_data, ai, a_src->type, a_src->attrs);
                uint64_t sb = ray_read_sym(b_data, bi, b_src->type, b_src->attrs);
                return sa == sb;
            }
            case RAY_GUID:
                return memcmp((const uint8_t*)a_data + ai * 16,
                              (const uint8_t*)b_data + bi * 16, 16) == 0;
            case RAY_STR: {
                size_t al = 0, bl = 0;
                const char* ap = ray_str_vec_get(a_src, ai, &al);
                const char* bp = ray_str_vec_get(b_src, bi, &bl);
                if (!ap) ap = "";
                if (!bp) bp = "";
                return al == bl && memcmp(ap, bp, al) == 0;
            }
        }
    }
    /* Fall back to atom_eq via boxed values.  Used for cross-type
     * comparisons (e.g. except over typed I64 vs F64 vec) and the
     * RAY_LIST path.  collection_elem allocates a temporary atom for
     * typed vecs; the cost is paid only on collisions / mixed types. */
    int alloc_a = 0, alloc_b = 0;
    ray_t* a = collection_elem(a_src, ai, &alloc_a);
    ray_t* b = collection_elem(b_src, bi, &alloc_b);
    int eq = (a && b) ? atom_eq(a, b) : 0;
    if (alloc_a && a) ray_release(a);
    if (alloc_b && b) ray_release(b);
    return eq;
}

/* True if the row at index i in src is null. */
static inline int hs_row_is_null(ray_t* src, int64_t i, void* data) {
    if (src->type == RAY_LIST) {
        ray_t* e = ((ray_t**)data)[i];
        return !e || RAY_ATOM_IS_NULL(e);
    }
    return (src->attrs & RAY_ATTR_HAS_NULLS) && ray_vec_is_null(src, i);
}

/* Probe the ROW lane for the row (probe_src, probe_i).  Returns the stored
 * row index from the build-side vec on hit, HS_EMPTY on miss. */
static int64_t hashset_find_xrow(hashset_t* hs, ray_t* probe_src, int64_t probe_i,
                                  int8_t probe_type, void* probe_data) {
    const int64_t* slots = hs->slots;
    if (hs_row_is_null(probe_src, probe_i, probe_data)) return hs->null_idx;
    /* SYM-vec vs SYM-vec probes across DIFFERENT domains cannot compare
     * (or hash) raw ids.  Re-express the probe cell in the build side's
     * domain once, then run the standard raw probe.  Absent from the
     * build domain ⇒ no build row can hold that symbol ⇒ miss. */
    if (probe_type == RAY_SYM && hs->src_type == RAY_SYM) {
        struct ray_sym_domain_s* bdom = ray_sym_vec_domain(hs->src);
        struct ray_sym_domain_s* pdom = ray_sym_vec_domain(probe_src);
        if (bdom != pdom) {
            int64_t pid = ray_read_sym(probe_data, probe_i, probe_type,
                                       probe_src->attrs);
            ray_t* s = ray_sym_domain_str(pdom, pid);
            int64_t xid = s ? ray_sym_domain_find(bdom, ray_str_ptr(s),
                                                  ray_str_len(s)) : -1;
            if (xid < 0) return HS_EMPTY;
            uint64_t sx = ray_hash_i64(xid) & hs->mask;
            while (slots[sx] != HS_EMPTY) {
                int64_t stored = slots[sx];
                if (ray_read_sym(hs->src_data, stored, hs->src_type,
                                 hs->src->attrs) == xid)
                    return stored;
                sx = (sx + 1) & hs->mask;
            }
            return HS_EMPTY;
        }
    }
    uint64_t s = hs_hash_row(probe_src, probe_i, probe_type, probe_data) & hs->mask;
    while (slots[s] != HS_EMPTY) {
        int64_t stored = slots[s];
        if (hs_eq_rows(probe_src, probe_i, probe_type, probe_data,
                       hs->src,    stored,   hs->src_type, hs->src_data))
            return stored;
        s = (s + 1) & hs->mask;
    }
    return HS_EMPTY;
}

/* All-ones (HS_EMPTY) slots of `slot` bytes for an open-addressing table over up to `rows` entries, at most half
 * full; an allocation failure is the owned error */
static ray_t* row_slots(int64_t rows, size_t slot, uint64_t* mask) {
    uint64_t cap = 16;
    while (cap < (uint64_t)rows * 2) cap *= 2;
    uint64_t bytes = cap * slot;
    ray_t* b = bytes > SIZE_MAX ? NULL : ray_alloc((size_t)bytes);
    if (!b) return ray_error("oom", NULL);
    if (RAY_IS_ERR(b)) return b;
    memset(ray_data(b), 0xFF, (size_t)bytes);
    *mask = cap - 1;
    return b;
}

static void hsrow_find(hashset_t* hs, ray_t* probe, int64_t j0, int64_t j1, int64_t* out) {
    void* pd = ray_data(probe);
    for (int64_t j = j0; j < j1; j++) out[j - j0] = hashset_find_xrow(hs, probe, j, probe->type, pd);
}

static void hsrow_build(hashset_t* hs, int64_t* rows) {
    int64_t* slots = hs->slots;
    for (int64_t i = 0, n = hs->src->len; i < n; i++) {
        if (hs_row_is_null(hs->src, i, hs->src_data)) {
            if (hs->null_idx == HS_EMPTY) hs->null_idx = i;
            continue;
        }
        uint64_t s = hs_hash_row(hs->src, i, hs->src_type, hs->src_data) & hs->mask;
        while (slots[s] != HS_EMPTY && !hs_eq_rows(hs->src, i,        hs->src_type, hs->src_data,
                                                   hs->src, slots[s], hs->src_type, hs->src_data))
            s = (s + 1) & hs->mask;
        if (slots[s] == HS_EMPTY) slots[s] = i;
    }
    if (rows) hsrow_find(hs, hs->src, 0, hs->src->len, rows);
}

static uint8_t hs_lane(const ray_t* v) {
    bool sym = v->type == RAY_SYM, flt = float_family(v->type);
    if (!ray_is_vec(v) || v->type == RAY_STR) return HS_ROW;
    switch (col_esz(v)) {
        case 1:  return sym ? HS_SYM8 : HS_U8;
        case 2:  return sym ? HS_SYM16 : HS_U16;
        case 4:  return sym ? HS_SYM32 : flt ? HS_F32 : HS_U32;
        case 8:  return flt ? HS_F64 : HS_U64;
        case 16: return HS_GUID;
        default: return HS_ROW;
    }
}

#define HS_WIDEN(K, T) for (int b = 0; b < n; b++) ((K*)keys)[b] = ((const T*)d)[b]

/* Rows i0.. of v as n keys of its lane's kind, flag[b] saying which rows are none */
static void hs_load(ray_t* v, uint8_t lane, int64_t i0, int n, void* keys, uint8_t* flag) {
    size_t esz = col_esz(v);
    const uint8_t* d = (const uint8_t*)ray_data(v) + (size_t)i0 * esz;
    memset(flag, HS_KEY, (size_t)n);
    switch (lane) {
        case HS_U8:    HS_WIDEN(uint32_t, uint8_t);  break;
        case HS_U16:   HS_WIDEN(uint32_t, uint16_t); break;
        case HS_SYM8:  HS_WIDEN(uint64_t, uint8_t);  break;
        case HS_SYM16: HS_WIDEN(uint64_t, uint16_t); break;
        case HS_SYM32: HS_WIDEN(uint64_t, uint32_t); break;
        case HS_F32:
            for (int b = 0; b < n; b++) {
                float f = ((const float*)d)[b];
                uint32_t bits;
                memcpy(&bits, &f, sizeof bits);
                ((uint32_t*)keys)[b] = bits == UINT32_C(0x80000000) ? 0 : bits;
                flag[b] = f != f ? HS_NAN : HS_KEY;
            }
            break;
        case HS_F64:
            for (int b = 0; b < n; b++) {
                double f = clear_neg_zero(((const double*)d)[b]);
                memcpy((uint64_t*)keys + b, &f, sizeof f);
                flag[b] = f != f ? HS_NAN : HS_KEY;
            }
            break;
        default: memcpy(keys, d, (size_t)n * esz); break;   /* the key is the cell: 4, 8 or 16 bytes */
    }
    if (v->attrs & RAY_ATTR_HAS_NULLS)
        for (int b = 0; b < n; b++) if (ray_vec_is_null(v, i0 + b)) flag[b] = HS_NULL;
}

typedef struct { uint8_t b[16]; } hs_guid_t;
#define HS_HASH_INT(k)   ray_hash_i64((int64_t)(k))
#define HS_HASH_GUID(k)  ray_hash_bytes((k).b, sizeof (k).b)
#define HS_EQ_INT(a, b)  ((a) == (b))
#define HS_EQ_GUID(x, y) ray_guid_eq((x).b, (y).b)

/* One slot kind's build and probe.  build numbers every row with the first row holding its key (HS_EMPTY for a
 * non-null NaN) when `rows` asks: the self-Find, in the one pass. */
#define HS_KERNELS(K, KEY_T, ROW_T, HASH, EQ)                                                                  \
typedef struct { KEY_T key; ROW_T row; } K##_slot_t;                                                           \
static inline void K##_batch(const hashset_t* hs, ray_t* v, uint8_t lane, int64_t i0, int n, KEY_T* keys,      \
                             uint64_t* at, uint8_t* flag) {                                                    \
    hs_load(v, lane, i0, n, keys, flag);                                                                       \
    for (int b = 0; b < n; b++) {                                                                              \
        at[b] = HASH(keys[b]) & hs->mask;                                                                      \
        __builtin_prefetch((const K##_slot_t*)hs->slots + at[b]);                                              \
    }                                                                                                          \
}                                                                                                              \
static inline uint64_t K##_seek(const K##_slot_t* slots, uint64_t mask, uint64_t s, KEY_T key) {               \
    while (slots[s].row != (ROW_T)HS_EMPTY && !EQ(slots[s].key, key)) s = (s + 1) & mask;                      \
    return s;                                                                                                  \
}                                                                                                              \
static void K##_build(hashset_t* hs, int64_t* rows) {                                                          \
    K##_slot_t* slots = hs->slots;                                                                             \
    KEY_T keys[HS_BATCH];                                                                                      \
    uint64_t at[HS_BATCH];                                                                                     \
    uint8_t flag[HS_BATCH];                                                                                    \
    for (int64_t i0 = 0, len = hs->src->len; i0 < len; i0 += HS_BATCH) {                                       \
        int n = len - i0 < HS_BATCH ? (int)(len - i0) : HS_BATCH;                                              \
        K##_batch(hs, hs->src, hs->lane, i0, n, keys, at, flag);                                               \
        for (int b = 0; b < n; b++) {                                                                          \
            int64_t i = i0 + b, r = i;                                                                         \
            if (flag[b] == HS_NAN) r = HS_EMPTY;                                                               \
            else if (flag[b] == HS_NULL) {                                                                     \
                if (hs->null_idx == HS_EMPTY) hs->null_idx = i;                                                \
                r = hs->null_idx;                                                                              \
            } else {                                                                                           \
                uint64_t s = K##_seek(slots, hs->mask, at[b], keys[b]);                                        \
                if (slots[s].row == (ROW_T)HS_EMPTY) slots[s] = (K##_slot_t){ keys[b], (ROW_T)i };             \
                else r = (int64_t)slots[s].row;                                                                \
            }                                                                                                  \
            if (rows) rows[i] = r;                                                                             \
        }                                                                                                      \
    }                                                                                                          \
}                                                                                                              \
static void K##_find(hashset_t* hs, ray_t* probe, int64_t j0, int64_t j1, int64_t* out) {                      \
    const K##_slot_t* slots = hs->slots;                                                                       \
    uint8_t lane = hs_lane(probe);                                                                             \
    KEY_T keys[HS_BATCH];                                                                                      \
    uint64_t at[HS_BATCH];                                                                                     \
    uint8_t flag[HS_BATCH];                                                                                    \
    for (int64_t j = j0; j < j1; j += HS_BATCH) {                                                              \
        int n = j1 - j < HS_BATCH ? (int)(j1 - j) : HS_BATCH;                                                  \
        K##_batch(hs, probe, lane, j, n, keys, at, flag);                                                      \
        for (int b = 0; b < n; b++) {                                                                          \
            ROW_T row = slots[K##_seek(slots, hs->mask, at[b], keys[b])].row;                                  \
            out[j - j0 + b] = flag[b] == HS_NAN ? HS_EMPTY : flag[b] == HS_NULL ? hs->null_idx                 \
                            : row == (ROW_T)HS_EMPTY ? HS_EMPTY : (int64_t)row;                                \
        }                                                                                                      \
    }                                                                                                          \
}

HS_KERNELS(hs32, uint32_t, uint32_t, HS_HASH_INT, HS_EQ_INT)
HS_KERNELS(hs64, uint64_t, int64_t, HS_HASH_INT, HS_EQ_INT)
HS_KERNELS(hsguid, hs_guid_t, int64_t, HS_HASH_GUID, HS_EQ_GUID)

static const struct {
    size_t slot;
    void (*build)(hashset_t* hs, int64_t* rows);
    void (*find)(hashset_t* hs, ray_t* probe, int64_t j0, int64_t j1, int64_t* out);
} HS_KINDS[] = {
    { sizeof(hs32_slot_t), hs32_build, hs32_find },
    { sizeof(hs64_slot_t), hs64_build, hs64_find },
    { sizeof(hsguid_slot_t), hsguid_build, hsguid_find },
    { sizeof(int64_t), hsrow_build, hsrow_find },
};

/* Keys stay inline only where the probe reads them the same way: its type, and for symbols its domain, are src's.
 * 32-bit slots hold 32-bit rows. */
static uint8_t hs_pair_lane(ray_t* src, ray_t* probe) {
    bool mixed = probe && (probe->type != src->type ||
                           (src->type == RAY_SYM && ray_sym_vec_domain(probe) != ray_sym_vec_domain(src)));
    uint8_t lane = hs_lane(src);
    return mixed || (lane <= HS_F32 && src->len >= UINT32_MAX) ? HS_ROW : lane;
}

/* The set of src's rows, for probes by `probe` (NULL: by src alone), released as hs->block; NULL, or the owned
 * error.  An inline table under a longer probe is sized for an eighth of the probe's rows, up to 8 times its own,
 * so most misses end at their first slot; it costs under 12 bytes a probe row, and falls back to its own size when
 * that cannot be had. */
static ray_t* hashset_build(hashset_t* hs, ray_t* src, ray_t* probe, int64_t* rows) {
    hs->lane = hs_pair_lane(src, probe);
    size_t slot = HS_KINDS[hs->lane >> 4].slot;
    int64_t n = src->len, m = probe && hs->lane != HS_ROW ? probe->len / 8 : 0, wide = m < 8 * n ? m : 8 * n;
    /* widened only within 64 MB: past that the memory costs more than the shorter probe chains save */
    int64_t budget = (int64_t)((64u << 20) / (2 * slot));
    if (wide > budget) wide = budget;
    hs->block = row_slots(wide > n ? wide : n, slot, &hs->mask);
    if (RAY_IS_ERR(hs->block) && wide > n) {
        ray_release(hs->block);
        hs->block = row_slots(n, slot, &hs->mask);
    }
    if (RAY_IS_ERR(hs->block)) return hs->block;
    hs->slots = ray_data(hs->block);
    hs->null_idx = HS_EMPTY;
    hs->src = src;
    hs->src_type = src->type;
    hs->src_data = ray_data(src);
    HS_KINDS[hs->lane >> 4].build(hs, rows);
    return NULL;
}

/* out[j - j0] = the build row equal to probe row j, the first of them, or HS_EMPTY */
static void hashset_find(hashset_t* hs, ray_t* probe, int64_t j0, int64_t j1, int64_t* out) {
    HS_KINDS[hs->lane >> 4].find(hs, probe, j0, j1, out);
}

/* Find the other way round, for needles fewer than the list: the set is the NEEDLES', built with rows = out, and
 * one pass of `list` hands each key's first needle its first row (stopping once all have one).  out[j] is needle
 * j's first row in list or HS_EMPTY; until the last pass a key's first needle holds itself, then -2 - its row. */
static void hashset_first_rows(hashset_t* hs, ray_t* list, int64_t* out) {
    int64_t m = hs->src->len, left = 0, rows[HS_BATCH];
    for (int64_t j = 0; j < m; j++) left += out[j] == j;
    for (int64_t i = 0, n = list->len; i < n && left; i += HS_BATCH) {
        int64_t c = n - i < HS_BATCH ? n - i : HS_BATCH;
        hashset_find(hs, list, i, i + c, rows);
        for (int64_t b = 0; b < c; b++) {
            int64_t j = rows[b];
            if (j != HS_EMPTY && out[j] == j) { out[j] = -2 - (i + b); left--; }
        }
    }
    for (int64_t j = 0; j < m; j++)
        out[j] = out[j] == j ? HS_EMPTY : out[j] < HS_EMPTY ? -2 - out[j] : out[j] == HS_EMPTY ? HS_EMPTY : out[out[j]];
}

/* qsort comparator state for distinct_sort_indices: thread-local so
 * the standard qsort entry point can pull it without a context arg.
 * Single-threaded VM-eval is the only caller, so TLS is fine. */
static _Thread_local ray_t* g_dsort_src;
static _Thread_local int8_t g_dsort_type;
static _Thread_local const void* g_dsort_data;

static int distinct_sort_cmp(const void* a, const void* b) {
    int64_t ia = *(const int64_t*)a;
    int64_t ib = *(const int64_t*)b;
    switch (g_dsort_type) {
        case RAY_I64: RAY_TEMPORAL64_CASES: {
            int64_t va = ((const int64_t*)g_dsort_data)[ia];
            int64_t vb = ((const int64_t*)g_dsort_data)[ib];
            return (va > vb) - (va < vb);
        }
        case RAY_I32: RAY_TEMPORAL32_CASES: {
            int32_t va = ((const int32_t*)g_dsort_data)[ia];
            int32_t vb = ((const int32_t*)g_dsort_data)[ib];
            return (va > vb) - (va < vb);
        }
        case RAY_I16: {
            int16_t va = ((const int16_t*)g_dsort_data)[ia];
            int16_t vb = ((const int16_t*)g_dsort_data)[ib];
            return (va > vb) - (va < vb);
        }
        RAY_BYTE_CASES: case RAY_BOOL: {
            uint8_t va = ((const uint8_t*)g_dsort_data)[ia];
            uint8_t vb = ((const uint8_t*)g_dsort_data)[ib];
            return (va > vb) - (va < vb);
        }
        case RAY_F64: RAY_TEMPORALF_CASES: {
            double va = ((const double*)g_dsort_data)[ia];
            double vb = ((const double*)g_dsort_data)[ib];
            return (va > vb) - (va < vb);
        }
        default: {
            /* Fall back to boxed compare for less-common element kinds. */
            int alloc_a = 0, alloc_b = 0;
            ray_t* a_e = collection_elem(g_dsort_src, ia, &alloc_a);
            ray_t* b_e = collection_elem(g_dsort_src, ib, &alloc_b);
            double va = a_e ? as_f64(a_e) : 0.0;
            double vb = b_e ? as_f64(b_e) : 0.0;
            if (alloc_a && a_e) ray_release(a_e);
            if (alloc_b && b_e) ray_release(b_e);
            return (va > vb) - (va < vb);
        }
    }
}

/* Sort `count` indices by their numeric value in `src`.  Preserves
 * the existing `distinct` semantic of returning numeric output sorted. */
static void distinct_sort_indices(ray_t* src, int64_t* idx, int64_t count) {
    g_dsort_src = src;
    g_dsort_type = src->type;
    g_dsort_data = ray_data(src);
    qsort(idx, (size_t)count, sizeof(int64_t), distinct_sort_cmp);
}

/* ══════════════════════════════════════════
 * Higher-order functions
 * ══════════════════════════════════════════ */

/* (map fn val vec) — apply binary fn(val, elem) to each element of vec.
 * Also supports (map fn vec) for unary mapping. */
ray_t* ray_map_fn(ray_t** args, int64_t n) {
    if (n < 2) return ray_error("domain", "map: requires at least 2 args (fn and vec), got %lld", (long long)n);
    for (int64_t i = 0; i < n; i++)
        if (ray_is_lazy(args[i])) args[i] = ray_lazy_materialize(args[i]);

    ray_t* fn = args[0];
    ray_t* _bx = NULL;

    if (n == 2) {
        /* Unary map: (map fn vec) */
        ray_t* vec = unbox_vec_arg(args[1], &_bx);
        if (RAY_IS_ERR(vec)) return vec;
        if (!is_list(vec)) { if (_bx) ray_release(_bx); return ray_error("type", "map: vec arg must be a list, got %s", ray_type_name(vec->type)); }
        int64_t len = ray_len(vec);
        ray_t* result = ray_alloc(len * sizeof(ray_t*));
        if (!result) { if (_bx) ray_release(_bx); return ray_error("oom", NULL); }
        result->type = RAY_LIST;
        result->len = len;
        ray_t** out = (ray_t**)ray_data(result);
        ray_t** elems = (ray_t**)ray_data(vec);
        for (int64_t i = 0; i < len; i++) {
            out[i] = call_fn1(fn, elems[i]);
            /* Materialise a lazy result (e.g. the lambda returned
             * (count (distinct x)) — distinct/count of a vec is lazy).  A LIST
             * of unforced lazy nodes breaks every downstream consumer that
             * doesn't force per element (sum, ==, +). */
            if (ray_is_lazy(out[i])) out[i] = ray_lazy_materialize(out[i]);
            if (RAY_IS_ERR(out[i])) {
                for (int64_t j = 0; j < i; j++) ray_release(out[j]);
                result->len = 0; ray_release(result); if (_bx) ray_release(_bx);
                return out[i];
            }
        }
        if (_bx) ray_release(_bx);
        return result;
    }

    /* Binary map: (map fn val vec) — apply fn(val, elem) */
    ray_t* val = args[1];
    ray_t* vec = unbox_vec_arg(args[2], &_bx);
    if (RAY_IS_ERR(vec)) return vec;
    /* If vec is scalar, just call fn(val, vec) once */
    if (!is_list(vec)) {
        if (_bx) ray_release(_bx);
        return call_fn2(fn, val, args[2]);
    }
    int64_t len = ray_len(vec);
    ray_t* result = ray_alloc(len * sizeof(ray_t*));
    if (!result) { if (_bx) ray_release(_bx); return ray_error("oom", NULL); }
    result->type = RAY_LIST;
    result->len = len;
    ray_t** out = (ray_t**)ray_data(result);
    ray_t** elems = (ray_t**)ray_data(vec);
    for (int64_t i = 0; i < len; i++) {
        out[i] = call_fn2(fn, val, elems[i]);
        if (ray_is_lazy(out[i])) out[i] = ray_lazy_materialize(out[i]);
        if (RAY_IS_ERR(out[i])) {
            for (int64_t j = 0; j < i; j++) ray_release(out[j]);
            result->len = 0; ray_release(result); if (_bx) ray_release(_bx);
            return out[i];
        }
    }
    if (_bx) ray_release(_bx);
    return result;
}

/* (pmap fn val vec) — same as map, parallel not implemented yet (sequential fallback) */
ray_t* ray_pmap_fn(ray_t** args, int64_t n) {
    return ray_map_fn(args, n);
}

/* (fold fn vec) or (fold fn init vec) — reduce with binary fn */
ray_t* ray_fold_fn(ray_t** args, int64_t n) {
    if (n < 2) return ray_error("domain", "fold: requires at least 2 args (fn and vec), got %lld", (long long)n);
    for (int64_t i = 0; i < n; i++)
        if (ray_is_lazy(args[i])) args[i] = ray_lazy_materialize(args[i]);

    ray_t* fn = args[0];
    ray_t* vec;
    ray_t* acc;
    ray_t* _bx = NULL;
    if (n == 2) {
        /* (fold fn vec) — use first element as initial value */
        vec = unbox_vec_arg(args[1], &_bx);
        if (RAY_IS_ERR(vec)) return vec;
        if (!is_list(vec)) { if (_bx) ray_release(_bx); return ray_error("type", "fold: vec arg must be a list, got %s", ray_type_name(vec->type)); }
        int64_t len = ray_len(vec);
        if (len == 0) { if (_bx) ray_release(_bx); return ray_error("domain", "fold: empty list has no initial value, got %lld", (long long)len); }
        ray_t** elems = (ray_t**)ray_data(vec);
        ray_retain(elems[0]);
        acc = elems[0];
        for (int64_t i = 1; i < len; i++) {
            ray_t* next = call_fn2(fn, acc, elems[i]);
            ray_release(acc);
            if (RAY_IS_ERR(next)) { if (_bx) ray_release(_bx); return next; }
            acc = next;
        }
        if (_bx) ray_release(_bx);
        return acc;
    }

    /* (fold fn init vec) */
    ray_retain(args[1]);
    acc = args[1];
    vec = unbox_vec_arg(args[2], &_bx);
    if (RAY_IS_ERR(vec)) { ray_release(acc); return vec; }
    if (!is_list(vec)) { ray_release(acc); if (_bx) ray_release(_bx); return ray_error("type", "fold: vec arg must be a list, got %s", ray_type_name(vec->type)); }
    int64_t len = ray_len(vec);
    ray_t** elems = (ray_t**)ray_data(vec);
    for (int64_t i = 0; i < len; i++) {
        ray_t* next = call_fn2(fn, acc, elems[i]);
        ray_release(acc);
        if (RAY_IS_ERR(next)) { if (_bx) ray_release(_bx); return next; }
        acc = next;
    }
    if (_bx) ray_release(_bx);
    return acc;
}

/* (scan fn vec) — running fold, returns vector of partial results */
ray_t* ray_scan_fn(ray_t** args, int64_t n) {
    if (n < 2) return ray_error("domain", "scan: requires at least 2 args (fn and vec), got %lld", (long long)n);
    for (int64_t i = 0; i < n; i++)
        if (ray_is_lazy(args[i])) args[i] = ray_lazy_materialize(args[i]);

    ray_t* fn = args[0];
    ray_t* _bx = NULL;
    ray_t* vec = unbox_vec_arg(args[1], &_bx);
    if (RAY_IS_ERR(vec)) return vec;
    if (!is_list(vec)) { if (_bx) ray_release(_bx); return ray_error("type", "scan: vec arg must be a list, got %s", ray_type_name(vec->type)); }
    int64_t len = ray_len(vec);
    if (len == 0) {
        if (_bx) ray_release(_bx);
        ray_t* result = ray_alloc(0);
        if (!result) return ray_error("oom", NULL);
        result->type = RAY_LIST;
        result->len = 0;
        return result;
    }

    ray_t* result = ray_alloc(len * sizeof(ray_t*));
    if (!result) { if (_bx) ray_release(_bx); return ray_error("oom", NULL); }
    result->type = RAY_LIST;
    result->len = len;
    ray_t** out = (ray_t**)ray_data(result);
    ray_t** elems = (ray_t**)ray_data(vec);

    ray_retain(elems[0]);
    out[0] = elems[0];
    for (int64_t i = 1; i < len; i++) {
        out[i] = call_fn2(fn, out[i - 1], elems[i]);
        if (RAY_IS_ERR(out[i])) {
            for (int64_t j = 0; j < i; j++) ray_release(out[j]);
            result->len = 0; ray_release(result); if (_bx) ray_release(_bx);
            return out[i];
        }
    }
    if (_bx) ray_release(_bx);
    return result;
}

/* (filter vec mask) — filter vector by boolean mask */
ray_t* ray_filter_fn(ray_t* vec, ray_t* mask) {
    if (ray_is_lazy(vec)) vec = ray_lazy_materialize(vec);
    if (ray_is_lazy(mask)) mask = ray_lazy_materialize(mask);

    /* Table filter: apply mask to each column */
    if (vec->type == RAY_TABLE && ray_is_vec(mask) && mask->type == RAY_BOOL) {
        int64_t ncols = ray_table_ncols(vec);
        int64_t nrows = ray_table_nrows(vec);
        if (nrows != mask->len) return ray_error("length", "filter: mask length must equal table row count %lld, got %lld", (long long)nrows, (long long)mask->len);
        ray_t* result = ray_table_new(ncols);
        if (RAY_IS_ERR(result)) return result;
        for (int64_t c = 0; c < ncols; c++) {
            int64_t cn = ray_table_col_name(vec, c);
            ray_t* src_col = ray_table_get_col_idx(vec, c);
            ray_t* filtered = ray_filter_fn(src_col, mask);
            if (RAY_IS_ERR(filtered)) { ray_release(result); return filtered; }
            result = ray_table_add_col(result, cn, filtered);
            ray_release(filtered);
            if (RAY_IS_ERR(result)) return result;
        }
        return result;
    }

    /* String filter: STR atom + bool mask → filter characters */
    if (ray_is_atom(vec) && (-vec->type) == RAY_STR && ray_is_vec(mask) && mask->type == RAY_BOOL) {
        const char* sp = ray_str_ptr(vec);
        size_t slen = ray_str_len(vec);
        int64_t mlen = mask->len;
        if ((int64_t)slen != mlen) return ray_error("length", "filter: mask length must equal string length %lld, got %lld", (long long)slen, (long long)mlen);
        bool* mb = (bool*)ray_data(mask);
        int64_t count = 0;
        for (int64_t i = 0; i < mlen; i++) if (mb[i]) count++;
        char buf[8192];
        if ((size_t)count > sizeof(buf)) return ray_error("limit", NULL);
        int64_t j = 0;
        for (int64_t i = 0; i < mlen; i++) {
            if (mb[i]) buf[j++] = sp[i];
        }
        return ray_str(buf, (size_t)count);
    }

    /* Fast path: typed vector + typed bool mask */
    if (ray_is_vec(vec) && ray_is_vec(mask) && mask->type == RAY_BOOL) {
        int64_t len = vec->len;
        int64_t mlen = mask->len;
        if (len != mlen) return ray_error("length", "filter: mask length must equal vec length %lld, got %lld", (long long)len, (long long)mlen);
        bool* mb = (bool*)ray_data(mask);

        /* Count true values */
        int64_t count = 0;
        for (int64_t i = 0; i < len; i++) if (mb[i]) count++;

        int8_t vtype = vec->type;
        int esz = ray_elem_size(vtype);
        ray_t* result = ray_vec_new(vtype, count);
        if (RAY_IS_ERR(result)) return result;
        result->len = count;
        char* src = (char*)ray_data(vec);
        char* dst = (char*)ray_data(result);
        int64_t j = 0;
        for (int64_t i = 0; i < len; i++) {
            if (mb[i]) {
                memcpy(dst + j * esz, src + i * esz, esz);
                if (ray_vec_is_null(vec, i))
                    ray_vec_set_null(result, j, true);
                j++;
            }
        }
        return result;
    }

    /* Fallback: boxed list path */
    ray_t *_bx1 = NULL, *_bx2 = NULL;
    vec = unbox_vec_arg(vec, &_bx1);
    if (RAY_IS_ERR(vec)) return vec;
    mask = unbox_vec_arg(mask, &_bx2);
    if (RAY_IS_ERR(mask)) { if (_bx1) ray_release(_bx1); return mask; }
    if (!is_list(vec) || !is_list(mask)) { if (_bx1) ray_release(_bx1); if (_bx2) ray_release(_bx2); return ray_error("type", "filter: vec and mask must be lists, got %s and %s", ray_type_name(vec->type), ray_type_name(mask->type)); }
    int64_t len = ray_len(vec);
    int64_t mlen = ray_len(mask);
    if (len != mlen) return ray_error("length", "filter: mask length must equal vec length %lld, got %lld", (long long)len, (long long)mlen);

    ray_t** velems = (ray_t**)ray_data(vec);
    ray_t** melems = (ray_t**)ray_data(mask);

    /* Validate mask is all booleans */
    for (int64_t i = 0; i < len; i++) {
        if (melems[i]->type != -RAY_BOOL) { if (_bx1) ray_release(_bx1); if (_bx2) ray_release(_bx2); return ray_error("type", "filter: mask elements must be bool, got %s", ray_type_name(melems[i]->type)); }
    }
    /* Count true values */
    int64_t count = 0;
    for (int64_t i = 0; i < len; i++) {
        if (melems[i]->b8) count++;
    }

    ray_t* result = ray_alloc(count * sizeof(ray_t*));
    if (!result) { if (_bx1) ray_release(_bx1); if (_bx2) ray_release(_bx2); return ray_error("oom", NULL); }
    result->type = RAY_LIST;
    result->len = count;
    ray_t** out = (ray_t**)ray_data(result);
    int64_t j = 0;
    for (int64_t i = 0; i < len; i++) {
        if (melems[i]->b8) {
            ray_retain(velems[i]);
            out[j++] = velems[i];
        }
    }
    if (_bx1) ray_release(_bx1);
    if (_bx2) ray_release(_bx2);
    return result;
}

/* (apply fn vec1 vec2) — zip-apply fn element-wise over two vectors */
ray_t* ray_apply_fn(ray_t** args, int64_t n) {
    if (n < 3) return ray_error("domain", "apply: requires at least 3 args (fn and two vecs), got %lld", (long long)n);
    for (int64_t i = 0; i < n; i++)
        if (ray_is_lazy(args[i])) args[i] = ray_lazy_materialize(args[i]);

    ray_t* fn = args[0];

    /* If both args are scalars, just call fn(a, b) once */
    if (ray_is_atom(args[1]) && ray_is_atom(args[2]))
        return call_fn2(fn, args[1], args[2]);

    ray_t *_bx1 = NULL, *_bx2 = NULL;
    ray_t* vec1 = unbox_vec_arg(args[1], &_bx1);
    if (RAY_IS_ERR(vec1)) return vec1;
    ray_t* vec2 = unbox_vec_arg(args[2], &_bx2);
    if (RAY_IS_ERR(vec2)) { if (_bx1) ray_release(_bx1); return vec2; }
    if (!is_list(vec1) || !is_list(vec2)) { if (_bx1) ray_release(_bx1); if (_bx2) ray_release(_bx2); return ray_error("type", "apply: both vec args must be lists, got %s and %s", ray_type_name(vec1->type), ray_type_name(vec2->type)); }
    int64_t len1 = ray_len(vec1);
    int64_t len2 = ray_len(vec2);
    int64_t len = len1 < len2 ? len1 : len2;

    ray_t* result = ray_alloc(len * sizeof(ray_t*));
    if (!result) { if (_bx1) ray_release(_bx1); if (_bx2) ray_release(_bx2); return ray_error("oom", NULL); }
    result->type = RAY_LIST;
    result->len = len;
    ray_t** out = (ray_t**)ray_data(result);
    ray_t** e1 = (ray_t**)ray_data(vec1);
    ray_t** e2 = (ray_t**)ray_data(vec2);

    for (int64_t i = 0; i < len; i++) {
        out[i] = call_fn2(fn, e1[i], e2[i]);
        if (RAY_IS_ERR(out[i])) {
            for (int64_t j = 0; j < i; j++) ray_release(out[j]);
            result->len = 0; ray_release(result); if (_bx1) ray_release(_bx1); if (_bx2) ray_release(_bx2);
            return out[i];
        }
    }
    if (_bx1) ray_release(_bx1);
    if (_bx2) ray_release(_bx2);
    return result;
}

/* ══════════════════════════════════════════
 * Collection operations
 * ══════════════════════════════════════════ */

/* rayfall's value equality of two values: atoms, lists, symbol vectors, dicts and tables by value, a function by
 * identity.  q's sameness is q_match.c's. */
int atom_eq(ray_t* a, ray_t* b) {
    int a_null = atom_is_oob_null(a);
    int b_null = atom_is_oob_null(b);
    if (a_null && b_null) return 1;
    if (a_null || b_null) return 0;
    if (a->type != b->type) {
        if (is_numeric(a) && is_numeric(b))
            return as_f64(a) == as_f64(b);
        return 0;
    }
    switch (a->type) {
    case -RAY_I64:  return a->i64 == b->i64;
    case -RAY_I32:  return a->i32 == b->i32;
    case -RAY_I16:  return a->i16 == b->i16;
    RAY_BYTE_ATOM_CASES: return a->u8 == b->u8;
    case -RAY_F64:
    case -RAY_DATETIME:
    case -RAY_F32:  return a->f64 == b->f64;   /* real atoms carry f64 too */
    case -RAY_BOOL: return a->b8 == b->b8;
    case -RAY_SYM:  return a->i64 == b->i64;
    case -RAY_DATE: case -RAY_TIME: case -RAY_MONTH:
    case -RAY_MINUTE: case -RAY_SECOND:
        return a->i32 == b->i32;
    case -RAY_TIMESTAMP: case -RAY_TIMESPAN:
        return a->i64 == b->i64;
    case -RAY_GUID:
        return memcmp(ray_guid_bytes((ray_t*)a), ray_guid_bytes((ray_t*)b), 16) == 0;
    case -RAY_STR:
        return ray_str_len(a) == ray_str_len(b) &&
               memcmp(ray_str_ptr(a), ray_str_ptr(b), ray_str_len(a)) == 0;
    case RAY_LIST: {
        /* Structural compare: lists are equal iff same length AND every
         * pair of elements is atom_eq.  Without this, two structurally-
         * identical lists with different element pointers compared via
         * the default branch's memcmp on ray_t** — i.e. pointer
         * identity, never structurally equal — which broke (group LIST)
         * (every row its own bucket) and dict/distinct fallbacks. */
        if (a->len != b->len) return 0;
        ray_t** ea = (ray_t**)ray_data(a);
        ray_t** eb = (ray_t**)ray_data(b);
        for (int64_t i = 0; i < a->len; i++) {
            if (!ea[i] || !eb[i]) {
                if (ea[i] != eb[i]) return 0;
                continue;
            }
            if (!atom_eq(ea[i], eb[i])) return 0;
        }
        return 1;
    }
    case RAY_SYM:                                 /* a cell's width and domain are storage, not value */
        if (a->len != b->len) return 0;
        for (int64_t i = 0; i < a->len; i++)
            if (sym_cell_runtime_id(a, i) != sym_cell_runtime_id(b, i)) return 0;
        return 1;
    case RAY_DICT:
        return atom_eq(ray_dict_keys(a), ray_dict_keys(b)) && atom_eq(ray_dict_vals(a), ray_dict_vals(b));
    case RAY_TABLE: {
        int64_t k = ray_table_ncols(a);
        if (k != ray_table_ncols(b)) return 0;
        for (int64_t j = 0; j < k; j++)
            if (ray_table_col_name(a, j) != ray_table_col_name(b, j) ||
                !atom_eq(ray_table_get_col_idx(a, j), ray_table_get_col_idx(b, j))) return 0;
        return 1;
    }
    default:
        /* a typed vector: same length, payload memcmp */
        if (a->type > 0 && a->type <= RAY_STR && a->len == b->len) {
            int esz = ray_elem_size(a->type);
            return memcmp(ray_data(a), ray_data(b), (size_t)(a->len * esz)) == 0;
        }
        return a == b;              /* a function: q's sameness is q_match.c's; identity never merges two here */
    }
}

/* Forward declaration */
ray_t* list_to_typed_vec(ray_t* list, int8_t orig_vec_type);

/* The rows of typed vector x that open a key, ascending, into p (room for every row): the first of each, and every
 * non-null NaN (it equals nothing) — the self-Find's build pass, kept to the rows that answer themselves.  Their
 * count; *err is the owned error. */
static int64_t distinct_rows(ray_t* x, int64_t* p, ray_t** err) {
    int64_t n = x->len, m = 0;
    hashset_t hs;
    *err = hashset_build(&hs, x, NULL, p);
    if (*err) return 0;
    ray_release(hs.block);
    for (int64_t i = 0; i < n; i++) {
        int64_t first = p[i] == i || p[i] == HS_EMPTY;
        p[m] = i;
        m += first;
    }
    return m;
}

ray_t* ray_distinct_rows_fn(ray_t* x) {
    ray_t* rows = ray_vec_new(RAY_I64, x->len > 0 ? x->len : 1);
    ray_t* err = NULL;
    if (RAY_IS_ERR(rows)) return rows;
    rows->len = distinct_rows(x, (int64_t*)ray_data(rows), &err);
    if (err) ray_release(rows);
    return err ? err : rows;
}

/* Eager vector dedup — called by the DAG executor's OP_DISTINCT case.
 * Factored out so the executor doesn't go through ray_distinct_fn, which
 * is now a lazy producer for vectors and would re-wrap into a chain. */
ray_t* distinct_vec_eager(ray_t* x) {
    int64_t len = ray_len(x);
    if (len == 0) { ray_retain(x); return x; }

    /* Fast path: when a fresh, null-free sort index is attached, walk the
     * permutation once to collect the first-in-run row ids.  The walk
     * produces ids in value-ascending order (matching the hashset path's
     * distinct_sort_indices contract) in O(n) with no hash table.
     * Guard on ray_index_has to avoid a consult bump when no index exists
     * (mirrors the find fast-path's !has_nulls && ray_index_has gate). */
    if (x->type != RAY_SYM && x->type != RAY_GUID && x->type != RAY_STR
            && ray_index_has(x)) {
        ray_idx_consults[IDX_SITE_DISTINCT]++;
        int64_t count = 0;
        ray_t* ids = ray_index_distinct_ids(x, &count);
        if (ids) {
            ray_idx_hits[IDX_SITE_DISTINCT]++;
            ray_t* result = ray_gather_by_idx(x, (int64_t*)ray_data(ids), count);
            ray_release(ids);
            return result;
        }
    }

    int64_t idx_stack[256];
    int64_t* idx = (len <= 256) ? idx_stack : (int64_t*)ray_sys_alloc((size_t)len * sizeof(int64_t));
    if (!idx) return ray_error("oom", NULL);

    /* SYM presence-bitmap dedup: a SYM code is a position in [0, domain_count),
     * so for a small domain a domain_count-byte "seen" array collects the
     * first-occurrence row ids in O(n) with NO hashing — identical first-
     * appearance order to the hashset path below.  Gate dc<=len so the array
     * never costs more than the data it replaces; larger domains fall through. */
    if (x->type == RAY_SYM) {
        int64_t dc = ray_sym_domain_count(ray_sym_vec_domain(x));
        if (dc > 0 && dc <= 65536 && dc <= len) {
            uint8_t* seen = (uint8_t*)ray_sys_alloc((size_t)dc);
            if (!seen) { if (idx != idx_stack) ray_sys_free(idx); return ray_error("oom", NULL); }
            memset(seen, 0, (size_t)dc);
            const void* data = ray_data(x);
            int8_t ty = x->type; uint16_t at = x->attrs;
            int64_t count = 0;
            for (int64_t i = 0; i < len; i++) {
                int64_t code = ray_read_sym(data, i, ty, at);
                if (!seen[code]) { seen[code] = 1; idx[count++] = i; }
            }
            ray_sys_free(seen);
            ray_t* result = ray_gather_by_idx(x, idx, count);
            if (idx != idx_stack) ray_sys_free(idx);
            return result;
        }
    }

    /* Dict-encoded STR: dedup on the int32 dict-code vector (codes in
     * [0, n_distinct)) via a presence array — first-occurrence order, no
     * string hashing.  Mirrors the SYM presence path; gated nd<=len so the
     * seen[] array never costs more than the data it replaces. */
    if (x->type == RAY_STR && ray_index_kind(x) == RAY_IDX_DICT) {
        ray_index_t* dix = ray_index_payload(x->index);
        int64_t nd = dix->u.dict.n_distinct;
        ray_t* codes_v = dix->u.dict.codes;
        if (nd > 0 && nd <= len && codes_v && !RAY_IS_ERR(codes_v)
            && codes_v->len == len) {
            const int32_t* codes = (const int32_t*)ray_data(codes_v);
            uint8_t* seen = (uint8_t*)ray_sys_alloc((size_t)nd);
            if (!seen) { if (idx != idx_stack) ray_sys_free(idx); return ray_error("oom", NULL); }
            memset(seen, 0, (size_t)nd);
            int64_t count = 0;
            for (int64_t i = 0; i < len; i++) {
                int32_t c = codes[i];
                if (c >= 0 && c < nd && !seen[c]) { seen[c] = 1; idx[count++] = i; }
            }
            ray_sys_free(seen);
            ray_t* result = ray_gather_by_idx(x, idx, count);
            if (idx != idx_stack) ray_sys_free(idx);
            return result;
        }
    }

    ray_t* err = NULL;
    int64_t count = distinct_rows(x, idx, &err);
    if (err) {
        if (idx != idx_stack) ray_sys_free(idx);
        return err;
    }

    /* Sort unique indices by value for numeric/temporal types — preserves
     * pre-existing distinct semantics.  qsort-based; was O(count^2). */
    if (x->type != RAY_SYM && x->type != RAY_GUID && x->type != RAY_STR && count > 1) {
        distinct_sort_indices(x, idx, count);
    }

    ray_t* result = ray_gather_by_idx(x, idx, count);
    if (idx != idx_stack) ray_sys_free(idx);
    return result;
}

static ray_t* parted_to_flat_vec(ray_t* x) {
    if (!x || !RAY_IS_PARTED(x->type)) return ray_error("type", NULL);
    int8_t base = (int8_t)RAY_PARTED_BASETYPE(x->type);
    ray_t** segs = (ray_t**)ray_data(x);
    int64_t total = 0;
    for (int64_t s = 0; s < x->len; s++)
        if (segs[s]) total += segs[s]->len;

    ray_t* out = ray_vec_new(base, base == RAY_STR ? 0 : total);
    if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
    if (base != RAY_STR) out->len = total;

    int64_t pos = 0;
    for (int64_t s = 0; s < x->len; s++) {
        ray_t* seg = segs[s];
        if (!seg) continue;
        for (int64_t i = 0; i < seg->len; i++) {
            if (base == RAY_STR) {
                size_t slen = 0;
                const char* sp = ray_str_vec_get(seg, i, &slen);
                out = ray_str_vec_append(out, sp ? sp : "", sp ? slen : 0);
                if (!out || RAY_IS_ERR(out)) return out ? out : ray_error("oom", NULL);
                if (ray_vec_is_null(seg, i)) ray_vec_set_null(out, pos, true);
            } else {
                int allocated = 0;
                ray_t* elem = collection_elem(seg, i, &allocated);
                if (!elem || RAY_IS_ERR(elem) || store_typed_elem(out, pos, elem) != 0) {
                    if (allocated && elem && !RAY_IS_ERR(elem)) ray_release(elem);
                    ray_release(out);
                    return elem && RAY_IS_ERR(elem) ? elem : ray_error("type", NULL);
                }
                if (allocated) ray_release(elem);
            }
            pos++;
        }
    }
    return out;
}

/* (distinct x) — remove duplicates. Dispatches on type:
 *   table → deduplicate rows (via DAG GROUP with zero aggs)
 *   vector → remove duplicate elements, preserving first occurrence
 *   string → unique chars, sorted */
ray_t* ray_distinct_fn(ray_t* x) {
    /* Extend an existing lazy chain — must come before the lazy-materialise
     * guard so the chain is preserved rather than collapsed. */
    if (ray_is_lazy(x)) return ray_lazy_append(x, OP_DISTINCT);

    /* Table distinct: dispatch to table-specific implementation */
    if (x->type == RAY_TABLE)
        return ray_table_distinct_fn(x);

    if (RAY_IS_PARTED(x->type)) {
        ray_t* flat = parted_to_flat_vec(x);
        if (!flat || RAY_IS_ERR(flat)) return flat ? flat : ray_error("oom", NULL);
        ray_t* out = distinct_vec_eager(flat);
        ray_release(flat);
        return out;
    }

    /* String distinct: unique chars, sorted */
    if (ray_is_atom(x) && (-x->type) == RAY_STR) {
        const char* sp = ray_str_ptr(x);
        size_t slen = ray_str_len(x);
        if (slen == 0) { ray_retain(x); return x; }
        char uniq[256];
        int nu = 0;
        for (size_t i = 0; i < slen; i++) {
            int dup = 0;
            for (int j = 0; j < nu; j++) { if (uniq[j] == sp[i]) { dup = 1; break; } }
            if (!dup && nu < 256) uniq[nu++] = sp[i];
        }
        /* Sort */
        for (int i = 0; i < nu - 1; i++)
            for (int j = i + 1; j < nu; j++)
                if ((unsigned char)uniq[i] > (unsigned char)uniq[j]) { char t = uniq[i]; uniq[i] = uniq[j]; uniq[j] = t; }
        return ray_str(uniq, (size_t)nu);
    }

    /* Typed vector path: start a fresh lazy chain.  The DAG executor will
     * call distinct_vec_eager() when the chain is materialised. */
    if (ray_is_vec(x)) {
        ray_graph_t* g = ray_graph_new(NULL);
        if (!g) return ray_error("oom", NULL);
        ray_op_t* in = ray_graph_input_vec(g, x);
        ray_op_t* op = ray_distinct_op(g, in);
        return ray_lazy_wrap(g, op);
    }

    ray_t* _bx = NULL;
    x = unbox_vec_arg(x, &_bx);
    if (RAY_IS_ERR(x)) return x;
    if (!is_list(x)) { if (_bx) ray_release(_bx); return ray_error("type", "distinct: argument must be a list, got %s", ray_type_name(x->type)); }
    int64_t len = ray_len(x);
    if (len == 0) { if (_bx) ray_release(_bx); ray_retain(x); return x; }
    ray_t** elems = (ray_t**)ray_data(x);

    ray_t* result = ray_alloc(len * sizeof(ray_t*));
    if (!result) { if (_bx) ray_release(_bx); return ray_error("oom", NULL); }
    result->type = RAY_LIST;
    ray_t** out = (ray_t**)ray_data(result);
    int64_t count = 0;

    for (int64_t i = 0; i < len; i++) {
        int dup = 0;
        for (int64_t j = 0; j < count; j++) {
            if (atom_eq(out[j], elems[i])) { dup = 1; break; }
        }
        if (!dup) {
            ray_retain(elems[i]);
            out[count++] = elems[i];
        }
    }
    result->len = count;
    /* Sort: atoms before vectors (scalars have negative type) */
    for (int64_t i = 0; i < count - 1; i++) {
        for (int64_t j = i + 1; j < count; j++) {
            int ai = ray_is_atom(out[i]);
            int aj = ray_is_atom(out[j]);
            if (!ai && aj) {
                ray_t* tmp = out[i]; out[i] = out[j]; out[j] = tmp;
            }
        }
    }
    if (_bx) ray_release(_bx);
    return result;
}

static int attr_contains(ray_t* vec, ray_t* val);

/* sym val in sym vec over one domain: an id IS its symbol, so a bitmap of vec's ids answers each cell with one load
 * where the hashset hashes and compares.  0 declines: two domains, or a domain too wide for the sizes. */
static int sym_in_dense(ray_t* val, ray_t* vec, bool* out) {
    struct ray_sym_domain_s* dom = ray_sym_vec_domain(vec);
    if (ray_sym_vec_domain(val) != dom) return 0;
    int64_t nd = ray_sym_domain_count(dom), n = val->len;
    if (nd <= 0 || nd > 64 * (n + vec->len)) return 0;
    ray_t* hdr = NULL;
    uint64_t* bits = (uint64_t*)scratch_calloc(&hdr, (size_t)((nd + 63) / 64) * 8);
    if (!bits) return 0;
    const void* yd = ray_data(vec);
    for (int64_t j = 0; j < vec->len; j++) {
        uint64_t id = (uint64_t)ray_read_sym(yd, j, RAY_SYM, vec->attrs);
        if (id < (uint64_t)nd) bits[id >> 6] |= 1ull << (id & 63);
    }
#define SYM_IN_PROBE(T) do {                                                         \
        const T* xd = (const T*)ray_data(val);                                       \
        for (int64_t i = 0; i < n; i++) {                                            \
            uint64_t id = (uint64_t)xd[i];                                           \
            out[i] = id < (uint64_t)nd && (bits[id >> 6] >> (id & 63) & 1);         \
        } } while (0)
    switch (val->attrs & RAY_SYM_W_MASK) {
        case RAY_SYM_W8:  SYM_IN_PROBE(uint8_t);  break;
        case RAY_SYM_W16: SYM_IN_PROBE(uint16_t); break;
        case RAY_SYM_W32: SYM_IN_PROBE(uint32_t); break;
        default:          SYM_IN_PROBE(int64_t);  break;
    }
#undef SYM_IN_PROBE
    scratch_free(hdr);
    return 1;
}

/* Find's twin of sym_in_dense: a table of each id's first row answers each needle with one load.  0 declines, as
 * there; the table is 64 times the bitmap, so the domain must be narrower. */
#define SYM_DENSE_SHARE 8
#define FIND_FEW_SHARE 8
static int sym_find_dense(ray_t* vec, ray_t* val, ray_t* result) {
    struct ray_sym_domain_s* dom = ray_sym_vec_domain(vec);
    if (ray_sym_vec_domain(val) != dom) return 0;
    int64_t nd = ray_sym_domain_count(dom), n = val->len;
    if (nd <= 0 || nd > n + vec->len) return 0;
    ray_t* hdr = NULL;
    int64_t* first = (int64_t*)scratch_alloc(&hdr, (size_t)nd * 8);
    if (!first) return 0;
    for (int64_t id = 0; id < nd; id++) first[id] = NULL_I64;
    const void* xd = ray_data(vec);
    for (int64_t j = vec->len - 1; j >= 0; j--) {
        uint64_t id = (uint64_t)ray_read_sym(xd, j, RAY_SYM, vec->attrs);
        if (id < (uint64_t)nd) first[id] = j;
    }
    const void* yd = ray_data(val);
    int64_t* out = (int64_t*)ray_data(result);
    bool any_null = false;
    for (int64_t i = 0; i < n; i++) {
        uint64_t id = (uint64_t)ray_read_sym(yd, i, RAY_SYM, val->attrs);
        any_null |= (out[i] = id < (uint64_t)nd ? first[id] : NULL_I64) == NULL_I64;
    }
    if (any_null) result->attrs |= RAY_ATTR_HAS_NULLS;
    scratch_free(hdr);
    return 1;
}

/* Comparing short symbol columns by stored id is cheaper than resolving
 * strings for each midpoint of a lexical search. */
static bool use_sorted_lookup(ray_t* col) {
    return ray_attr_is_sorted(col) && (col->type != RAY_SYM || col->len >= 512);
}

static int sorted_bounds_run(ray_t* vec, ray_t* keys, int64_t j0, int64_t m, int64_t first, int upper, int64_t* out);

/* The integer lanes by the batch lower bound, a block of keys at a time so the item a key lands on is still in
 * cache when it is compared: a hit where that item holds the key's own bytes.  The first key asks ray_sorted_span
 * whether the lane applies.  False, with nothing written, where it does not or the batch has no lane (sym, guid). */
static bool sorted_probe_batch(ray_t* col, ray_t* keys, ray_t* result) {
    enum { BLOCK = 4096 };
    int64_t lo[BLOCK], a, b, n = col->len, m = keys->len;
    int alloc = 0;
    ray_t* k0 = collection_elem(keys, 0, &alloc);
    bool ok = !RAY_IS_ERR(k0) && ray_sorted_span(col, k0, NULL, &a, &b);
    if (alloc && RAY_IS_ERR(k0)) ray_error_free(k0);
    else if (alloc) ray_release(k0);
    int64_t* out = result->type == RAY_I64 ? (int64_t*)ray_data(result) : NULL;
    bool* members = out ? NULL : (bool*)ray_data(result);
    const char* p = (const char*)ray_data(col), *q = (const char*)ray_data(keys);
    size_t w = col_esz(col);
    bool missing = false;
    for (int64_t j = 0; ok && j < m; j += BLOCK) {
        int64_t mb = m - j < BLOCK ? m - j : BLOCK;
        ok = sorted_bounds_run(col, keys, j, mb, 0, 0, lo) != 0;
        for (int64_t i = 0; ok && i < mb; i++) {
            bool hit = lo[i] < n && memcmp(p + lo[i] * w, q + (j + i) * w, w) == 0;
            if (out) out[j + i] = hit ? lo[i] : NULL_I64;
            else members[j + i] = hit;
            missing |= !hit;
        }
    }
    if (ok && out && missing) result->attrs |= RAY_ATTR_HAS_NULLS;
    return ok;
}

/* The cost rule of a search in a sorted list.  The batch (sorted_probe_batch) costs a binary search a key, or a
 * short gallop where the keys are sorted too: it is taken while the keys are at most SORTED_BATCH_SHARE of the
 * list, and at any count when the keys carry s# or, on a lane the batch serves, ascend (a scan that random keys
 * leave at their first descent).  Past that the hash's one pass over the list is cheaper, and the
 * caller takes it.  The per-key span serves what the batch does not while the keys are few.  Keep the scalar span's
 * exact eligibility rules.  An eighth: random keys into 10M longs cross over between n/8 and n/6 (1M, near n/2). */
#define SORTED_BATCH_SHARE 8
static bool sorted_probe_vec(ray_t* col, ray_t* keys, ray_t* result) {
    if (!use_sorted_lookup(col) || col->type != keys->type || (keys->attrs & RAY_ATTR_HAS_NULLS))
        return false;

    /* Float append can retain the marker across a tolerant inversion (Dkwqvn). Keep
     * large exact batches, Find's or membership's, on the hash for these types. */
    bool floats = col->type == RAY_F32 || col->type == RAY_F64 || col->type == RAY_DATETIME;
    if (keys->len > FIND_SCAN_NEEDLES && floats) return false;

    /* probe_vec's 256-entry table answers a one-byte lane in one pass */
    bool table = col->type == RAY_BOOL || ray_is_bytelike(col->type);
    if (!floats && !table && col->len >= 64 && keys->len >= 1024 &&
        (keys->len <= col->len / SORTED_BATCH_SHARE || ray_attr_is_sorted(keys) ||
         (sorted_bounds_run(col, keys, 0, 0, 0, 0, NULL) && ray_attr_verify_ascending(keys))) &&
        sorted_probe_batch(col, keys, result))
        return true;
    if (keys->len > col->len / 32) return false;

    int64_t* out = result->type == RAY_I64 ? (int64_t*)ray_data(result) : NULL;
    bool* members = out ? NULL : (bool*)ray_data(result);
    bool missing = false;
    for (int64_t i = 0; i < keys->len; i++) {
        int alloc = 0;
        ray_t* key = collection_elem(keys, i, &alloc);
        if (RAY_IS_ERR(key)) {
            if (alloc) ray_error_free(key);
            return false;
        }
        int64_t lo, hi;
        bool ok = ray_sorted_span(col, key, NULL, &lo, &hi);
        if (alloc) ray_release(key);
        if (!ok) return false;
        if (out) {
            out[i] = hi > lo ? lo : NULL_I64;
            missing |= hi == lo;
        } else {
            members[i] = hi > lo;
        }
    }
    if (missing) result->attrs |= RAY_ATTR_HAS_NULLS;
    return true;
}

static bool attr_probe_vec(ray_t* col, ray_t* keys, ray_t* result) {
    if (!ray_index_has(col) && !use_sorted_lookup(col)) return false;
    idx_site_t site = result->type == RAY_I64 ? IDX_SITE_FIND : IDX_SITE_IN;
    ray_idx_consults[site]++;
    if (!ray_index_probe_vec(col, keys, result) && !sorted_probe_vec(col, keys, result))
        return false;
    ray_idx_hits[site]++;
    return true;
}

/* The plain-vector strategy is calibrated for same-type, null-free heap
 * values. Preserve the existing routes for views, attributes and type
 * promotion. Symbol scans were measured in the runtime domain. */
static bool plain_probe_pair(ray_t* col, ray_t* keys) {
    uint8_t special = RAY_ATTR_HAS_NULLS | RAY_ATTR_SLICE | RAY_ATTR_ARENA |
                      RAY_ATTR_SORTED | RAY_ATTR_HAS_INDEX;
    if (col->type != keys->type || col->type == RAY_STR || col->len == 0 ||
        col->mmod || keys->mmod || ((col->attrs | keys->attrs) & special))
        return false;
    if (col->type == RAY_SYM &&
        (ray_sym_vec_domain(col) != ray_sym_runtime_domain() ||
         ray_sym_vec_domain(keys) != ray_sym_runtime_domain()))
        return false;
    return true;
}

static int64_t find_atom(ray_t* vec, ray_t* val);

/* Fill either Find's position vector or membership's mask from the same
 * first-occurrence scan. Consumes result, returns it or an owned error. */
static ray_t* scan_probe_vec(ray_t* col, ray_t* keys, ray_t* result) {
    int64_t* positions = result->type == RAY_I64 ? ray_data(result) : NULL;
    bool* members = positions ? NULL : ray_data(result);
    bool missing = false;
    for (int64_t i = 0; i < keys->len; i++) {
        int alloc = 0;
        ray_t* key = collection_elem(keys, i, &alloc);
        if (!key || RAY_IS_ERR(key)) {
            ray_release(result);
            return key ? key : ray_error("oom", NULL);
        }
        int64_t row = find_atom(col, key);
        if (alloc) ray_release(key);
        if (positions) {
            positions[i] = row >= 0 ? row : NULL_I64;
            missing |= row < 0;
        } else {
            members[i] = row >= 0;
        }
    }
    if (missing) result->attrs |= RAY_ATTR_HAS_NULLS;
    return result;
}

/* An integer lane whose values span few slots answers each needle with one load from a table indexed by value - min,
 * slot 0 the null sentinel's (dense_key_span), so a value one below the least misses rather than reading it: first
 * rows for Find, a byte each for membership.  Measured against the hash under 10M needles, membership's table wins 8x
 * at a 4M span and Find's 3x; the fill costs the hash's whole run once the span passes 8 to 16 times the items and
 * needles together. */
#define DIRECT_SPAN (1 << 22)
#define DIRECT_SHARE 8
#define DIRECT_LANE(T, NUL)                                                                                 \
    do {                                                                                                    \
        const T* xd = ray_data(vec);                                                                        \
        const T* yd = ray_data(val);                                                                        \
        for (int64_t j = n - 1; j >= 0; j--) {                                                              \
            uint64_t k = xd[j] == NUL ? 0 : (uint64_t)(int64_t)xd[j] - lo;                                  \
            if (first) first[k] = j;                                                                        \
            else has[k] = 1;                                                                                \
        }                                                                                                   \
        for (int64_t i = 0; i < m; i++) {                                                                   \
            uint64_t d = (uint64_t)(int64_t)yd[i] - lo;                                                     \
            uint64_t k = yd[i] == NUL ? 0 : d - 1 < span - 1 ? d : span;                                    \
            if (first) missing |= (positions[i] = first[k]) < 0;                                            \
            else members[i] = has[k];                                                                       \
        }                                                                                                   \
    } while (0)
static bool direct_probe_vec(ray_t* vec, ray_t* val, ray_t* result) {
    int64_t n = vec->len, m = val->len, mn, range;
    uint8_t w = col_esz(vec);
    if (n == 0 || w < 2 || val->type != vec->type || vec->type == RAY_SYM ||
        !dense_key_span(vec, n, true, DIRECT_SPAN, &mn, &range) || range > DIRECT_SHARE * (n + m))
        return false;
    int64_t* positions = result->type == RAY_I64 ? ray_data(result) : NULL;
    bool* members = positions ? NULL : ray_data(result);
    ray_t* hdr = NULL;
    int64_t* first = positions ? (int64_t*)scratch_alloc(&hdr, (size_t)(range + 1) * sizeof *first) : NULL;
    uint8_t* has = positions ? NULL : (uint8_t*)scratch_calloc(&hdr, (size_t)range + 1);
    if (!first && !has) return false;
    for (int64_t k = 0; first && k <= range; k++) first[k] = NULL_I64;
    uint64_t lo = (uint64_t)mn, span = (uint64_t)range;
    bool missing = false;
    if (w == 2) DIRECT_LANE(int16_t, NULL_I16);
    else if (w == 4) DIRECT_LANE(int32_t, NULL_I32);
    else DIRECT_LANE(int64_t, NULL_I64);
#undef DIRECT_LANE
    if (missing) result->attrs |= RAY_ATTR_HAS_NULLS;
    scratch_free(hdr);
    return true;
}

/* Find's positions (an I64 result) or membership's mask (a BOOL one) for two typed vectors, one lookup for both: a
 * few same-type needles scan (O(n·m), m small), the rest read a first-row table (sym, byte, a narrow integer span) or
 * hash (O(n+m)).  Consumes result; returns it or an owned error. */
static ray_t* probe_vec(ray_t* vec, ray_t* val, ray_t* result) {
    int64_t vlen = val->len;
    int64_t* out = result->type == RAY_I64 ? (int64_t*)ray_data(result) : NULL;
    bool* members = out ? NULL : (bool*)ray_data(result);
    if (vlen == 0) return result;                /* no needles: nothing to index the domain for */
    /* The first-row table reads each item and each needle once, so past a share of the list in needles
     * no index beats it: a g# sym list of 1M crosses near n/9 (100k needles 1.1 ms each way). */
    bool sym = val->type == RAY_SYM && vec->type == RAY_SYM;
    bool dense_first = sym && vlen > vec->len / SYM_DENSE_SHARE;
    if (dense_first && (out ? sym_find_dense(vec, val, result) : sym_in_dense(val, vec, members))) return result;
    if (attr_probe_vec(vec, val, result)) return result;
    if (val->type == vec->type && vlen <= FIND_SCAN_NEEDLES) {
        /* Hash setup is cheap in small domains. For larger ones,
         * the crossover depends heavily on first-hit position. */
        int scan_limit = vec->len <= 64 ? 16 : vec->len <= 256 ? 32 : FIND_SCAN_NEEDLES;
        if (vlen <= scan_limit || vec->type == RAY_BOOL || ray_is_bytelike(vec->type) ||
            !plain_probe_pair(vec, val))
            return scan_probe_vec(vec, val, result);
    }
    if (sym && !dense_first && (out ? sym_find_dense(vec, val, result) : sym_in_dense(val, vec, members)))
        return result;
    if (val->type == vec->type && (vec->type == RAY_BOOL || ray_is_bytelike(vec->type)) &&
        !((vec->attrs | val->attrs) & RAY_ATTR_HAS_NULLS)) {
        int64_t first[256];
        bool any_null = false;
        for (int b = 0; b < 256; b++) first[b] = NULL_I64;
        const uint8_t* xd = ray_data(vec);
        const uint8_t* yd = ray_data(val);
        for (int64_t j = ray_len(vec) - 1; j >= 0; j--) first[xd[j]] = j;
        if (members) for (int64_t i = 0; i < vlen; i++) members[i] = first[yd[i]] >= 0;
        else for (int64_t i = 0; i < vlen; i++) any_null |= (out[i] = first[yd[i]]) == NULL_I64;
        if (any_null) result->attrs |= RAY_ATTR_HAS_NULLS;
        return result;
    }
    bool few = vlen * FIND_FEW_SHARE <= vec->len && hs_pair_lane(val, vec) != HS_ROW;
    if (!few && direct_probe_vec(vec, val, result)) return result;
    /* Hash fast path: both sides typed vecs — O(n+m).  Membership asks the few-needle pass for rows too. */
    ray_t* rhdr = NULL;
    int64_t* rows = out ? out : few ? (int64_t*)scratch_alloc(&rhdr, (size_t)vlen * sizeof *rows) : NULL;
    if (few && !rows) few = false;
    hashset_t hs;
    ray_t* err = hashset_build(&hs, few ? val : vec, few ? vec : val, few || (out && val == vec) ? rows : NULL);
    if (err) {
        scratch_free(rhdr);
        ray_release(result);
        return err;
    }
    if (few) hashset_first_rows(&hs, vec, rows);
    else if (out && val != vec) hashset_find(&hs, val, 0, vlen, out);
    else if (!out) {
        int64_t batch[HS_BATCH];
        for (int64_t i = 0; i < vlen; i += HS_BATCH) {
            int64_t c = vlen - i < HS_BATCH ? vlen - i : HS_BATCH;
            hashset_find(&hs, val, i, i + c, batch);
            for (int64_t b = 0; b < c; b++) members[i + b] = batch[b] != HS_EMPTY;
        }
    }
    ray_release(hs.block);
    bool any_null = false;
    if (out) {
        for (int64_t i = 0; i < vlen; i++)
            if (out[i] == HS_EMPTY) { out[i] = NULL_I64; any_null = true; }
    } else if (few) {
        for (int64_t i = 0; i < vlen; i++) members[i] = rows[i] != HS_EMPTY;
    }
    scratch_free(rhdr);
    if (any_null) result->attrs |= RAY_ATTR_HAS_NULLS;
    return result;
}

/* (in val vec) — check membership */
ray_t* ray_in_fn(ray_t* val, ray_t* vec) {
    if (ray_is_lazy(val)) val = ray_lazy_materialize(val);
    if (ray_is_lazy(vec)) vec = ray_lazy_materialize(vec);
    /* STR in STR: for each char of val, check membership in vec string */
    if (ray_is_atom(val) && (-val->type) == RAY_STR && ray_is_atom(vec) && (-vec->type) == RAY_STR) {
        const char* vp = ray_str_ptr(val);
        size_t vlen = ray_str_len(val);
        const char* sp = ray_str_ptr(vec);
        size_t slen = ray_str_len(vec);
        ray_t* result = ray_vec_new(RAY_BOOL, (int64_t)vlen);
        if (RAY_IS_ERR(result)) return result;
        result->len = (int64_t)vlen;
        bool* out = (bool*)ray_data(result);
        for (size_t i = 0; i < vlen; i++) {
            out[i] = false;
            for (size_t j = 0; j < slen; j++) {
                if (vp[i] == sp[j]) { out[i] = true; break; }
            }
        }
        return result;
    }
    /* Scalar in scalar: equality check */
    if (ray_is_atom(val) && ray_is_atom(vec))
        return make_bool(atom_eq(val, vec) ? 1 : 0);
    /* STR in LIST: for each char of val, check membership in list elements */
    if (ray_is_atom(val) && (-val->type) == RAY_STR && (vec->type == RAY_LIST)) {
        const char* vp = ray_str_ptr(val);
        size_t vlen = ray_str_len(val);
        ray_t* result = ray_vec_new(RAY_BOOL, (int64_t)vlen);
        if (RAY_IS_ERR(result)) return result;
        result->len = (int64_t)vlen;
        bool* out_b = (bool*)ray_data(result);
        ray_t** list_elems = (ray_t**)ray_data(vec);
        int64_t list_len = ray_len(vec);
        for (size_t i = 0; i < vlen; i++) {
            out_b[i] = false;
            ray_t* ch = ray_str(&vp[i], 1);
            for (int64_t j = 0; j < list_len; j++) {
                if (atom_eq(ch, list_elems[j])) { out_b[i] = true; break; }
            }
            ray_release(ch);
        }
        return result;
    }
    /* Vector val: map in over each element */
    if (is_collection(val) && !ray_is_atom(val)) {
        int64_t vlen = ray_len(val);
        if (vlen == 0) {
            /* Empty collection → return empty list */
            return ray_list_new(0);
        }
        /* two typed vecs: Find's lookup, answering a row-aligned bool vec */
        if (ray_is_vec(val) && ray_is_vec(vec)) {
            ray_t* result = ray_vec_new(RAY_BOOL, vlen);
            if (RAY_IS_ERR(result)) return result;
            result->len = vlen;
            return probe_vec(vec, val, result);
        }
        /* Probe first element to check if result is scalar or vector */
        int alloc0 = 0;
        ray_t* e0 = collection_elem(val, 0, &alloc0);
        if (RAY_IS_ERR(e0)) return e0;
        ray_t* r0 = ray_in_fn(e0, vec);
        if (alloc0) ray_release(e0);
        if (RAY_IS_ERR(r0)) return r0;
        if (ray_is_atom(r0) && r0->type == -RAY_BOOL) {
            /* All results are scalar bools — use typed bool vector */
            ray_t* result = ray_vec_new(RAY_BOOL, vlen);
            if (RAY_IS_ERR(result)) { ray_release(r0); return result; }
            result->len = vlen;
            bool* out = (bool*)ray_data(result);
            out[0] = r0->b8;
            ray_release(r0);
            for (int64_t i = 1; i < vlen; i++) {
                int alloc = 0;
                ray_t* elem = collection_elem(val, i, &alloc);
                if (RAY_IS_ERR(elem)) { ray_release(result); return elem; }
                ray_t* r = ray_in_fn(elem, vec);
                if (alloc) ray_release(elem);
                if (RAY_IS_ERR(r)) { ray_release(result); return r; }
                out[i] = r->b8;
                ray_release(r);
            }
            return result;
        } else {
            /* Results are non-scalar — collect as list */
            ray_t* result = ray_list_new(vlen);
            if (RAY_IS_ERR(result)) { ray_release(r0); return result; }
            result = ray_list_append(result, r0);
            ray_release(r0);
            if (RAY_IS_ERR(result)) return result;
            for (int64_t i = 1; i < vlen; i++) {
                int alloc = 0;
                ray_t* elem = collection_elem(val, i, &alloc);
                if (RAY_IS_ERR(elem)) { ray_release(result); return elem; }
                ray_t* r = ray_in_fn(elem, vec);
                if (alloc) ray_release(elem);
                if (RAY_IS_ERR(r)) { ray_release(result); return r; }
                result = ray_list_append(result, r);
                ray_release(r);
                if (RAY_IS_ERR(result)) return result;
            }
            return result;
        }
    }
    /* Typed vector: search without boxing */
    if (ray_is_vec(vec) && ray_is_atom(val)) {
        int64_t len = vec->len;
        bool has_nulls = (vec->attrs & RAY_ATTR_HAS_NULLS) != 0;
        bool val_null = atom_is_oob_null(val);
        int lane = !val_null && (!has_nulls || ray_attr_is_sorted(vec)) ? attr_contains(vec, val) : -1;
        if (lane >= 0) return make_bool(lane);
        if (has_nulls) {
            for (int64_t i = 0; i < len; i++) {
                if (ray_vec_is_null(vec, i)) {
                    if (val_null) return make_bool(1);
                    continue;
                }
                int alloc = 0;
                ray_t* elem = collection_elem(vec, i, &alloc);
                int eq = atom_eq(val, elem);
                if (alloc) ray_release(elem);
                if (eq) return make_bool(1);
            }
        } else {
            if (val_null) return make_bool(0); /* no nulls in vec, null val → no match */
            for (int64_t i = 0; i < len; i++) {
                int alloc = 0;
                ray_t* elem = collection_elem(vec, i, &alloc);
                int eq = atom_eq(val, elem);
                if (alloc) ray_release(elem);
                if (eq) return make_bool(1);
            }
        }
        return make_bool(0);
    }
    ray_t* _bx = NULL;
    vec = unbox_vec_arg(vec, &_bx);
    if (RAY_IS_ERR(vec)) return vec;
    if (!is_list(vec)) { if (_bx) ray_release(_bx); return ray_error("type", "in: vec arg must be a list, got %s", ray_type_name(vec->type)); }
    int64_t len = ray_len(vec);
    ray_t** elems = (ray_t**)ray_data(vec);
    for (int64_t i = 0; i < len; i++) {
        if (atom_eq(val, elems[i])) { if (_bx) ray_release(_bx); return make_bool(1); }
    }
    if (_bx) ray_release(_bx);
    return make_bool(0);
}

/* Helper: convert a boxed list result back to a typed vector if the original was typed */
ray_t* list_to_typed_vec(ray_t* list, int8_t orig_vec_type) {
    if (!list || RAY_IS_ERR(list) || list->type != RAY_LIST) return list;
    int64_t count = list->len;
    /* For SYM and STR types, only convert when empty (to get [] instead of ()) */
    if (orig_vec_type == RAY_SYM || orig_vec_type == RAY_STR) {
        if (count == 0) {
            ray_release(list);
            return ray_vec_new(orig_vec_type, 0);
        }
        return list; /* Keep as boxed list for non-empty SYM/STR */
    }
    ray_t* vec = ray_vec_new(orig_vec_type, count);
    if (RAY_IS_ERR(vec)) return vec;
    vec->len = count;
    ray_t** elems = (ray_t**)ray_data(list);
    for (int64_t i = 0; i < count; i++)
        store_typed_elem(vec, i, elems[i]);
    /* Release the list (ray_release_owned_refs handles child elements) */
    ray_release(list);
    return vec;
}

/* (except vec1 vec2) — elements in vec1 not in vec2 */
ray_t* ray_except_fn(ray_t* vec1, ray_t* vec2) {
    if (ray_is_lazy(vec1)) vec1 = ray_lazy_materialize(vec1);
    if (ray_is_lazy(vec2)) vec2 = ray_lazy_materialize(vec2);

    if (ray_is_vec(vec1) && (ray_is_vec(vec2) || ray_is_atom(vec2))) {
        int64_t len1 = vec1->len;
        int64_t idx_stack[256];
        int64_t* idx = (len1 <= 256) ? idx_stack : (int64_t*)ray_sys_alloc((size_t)len1 * sizeof(int64_t));
        if (!idx) return ray_error("oom", NULL);
        int64_t count = 0;
        if (ray_is_atom(vec2)) {
            /* Scalar: filter out matching elements (single compare per row). */
            for (int64_t i = 0; i < len1; i++) {
                int alloc = 0;
                ray_t* elem = collection_elem(vec1, i, &alloc);
                int eq = atom_eq(elem, vec2);
                if (alloc) ray_release(elem);
                if (!eq) idx[count++] = i;
            }
        } else {
            hashset_t hs;
            ray_t* err = hashset_build(&hs, vec2, vec1, NULL);
            if (err) {
                if (idx != idx_stack) ray_sys_free(idx);
                return err;
            }
            hashset_find(&hs, vec1, 0, len1, idx);
            ray_release(hs.block);
            for (int64_t i = 0; i < len1; i++)
                if (idx[i] == HS_EMPTY) idx[count++] = i;
        }
        ray_t* result = ray_gather_by_idx(vec1, idx, count);
        if (idx != idx_stack) ray_sys_free(idx);
        return result;
    }

    /* Boxed list fallback: a typed vec1 gathers its survivors by index so the result keeps its type */
    ray_t* orig1 = ray_is_vec(vec1) ? vec1 : NULL;
    ray_t *_bx1 = NULL, *_bx2 = NULL;
    vec1 = unbox_vec_arg(vec1, &_bx1);
    if (RAY_IS_ERR(vec1)) return vec1;
    vec2 = unbox_vec_arg(vec2, &_bx2);
    if (RAY_IS_ERR(vec2)) { if (_bx1) ray_release(_bx1); return vec2; }
    if (!is_list(vec1)) { if (_bx1) ray_release(_bx1); if (_bx2) ray_release(_bx2); return ray_error("type", "except: first arg must be a list, got %s", ray_type_name(vec1->type)); }
    int64_t len1 = ray_len(vec1);
    ray_t** e1 = (ray_t**)ray_data(vec1);

    int64_t idx_stack[256];
    int64_t* idx = (len1 <= 256) ? idx_stack : (int64_t*)ray_sys_alloc((size_t)len1 * sizeof(int64_t));
    if (!idx) { if (_bx1) ray_release(_bx1); if (_bx2) ray_release(_bx2); return ray_error("oom", NULL); }
    int64_t count = 0;

    if (ray_is_atom(vec2)) {
        for (int64_t i = 0; i < len1; i++)
            if (!atom_eq(e1[i], vec2)) idx[count++] = i;
    } else {
        int64_t len2 = ray_len(vec2);
        ray_t** e2 = (ray_t**)ray_data(vec2);
        for (int64_t i = 0; i < len1; i++) {
            int found = 0;
            for (int64_t j = 0; j < len2; j++) {
                if (atom_eq(e1[i], e2[j])) { found = 1; break; }
            }
            if (!found) idx[count++] = i;
        }
    }
    ray_t* result;
    if (orig1) result = ray_gather_by_idx(orig1, idx, count);
    else {
        result = ray_alloc(count * sizeof(ray_t*));
        if (result) {
            result->type = RAY_LIST;
            result->len = count;
            ray_t** out = (ray_t**)ray_data(result);
            for (int64_t k = 0; k < count; k++) { ray_retain(e1[idx[k]]); out[k] = e1[idx[k]]; }
        } else result = ray_error("oom", NULL);
    }
    if (idx != idx_stack) ray_sys_free(idx);
    if (_bx1) ray_release(_bx1);
    if (_bx2) ray_release(_bx2);
    return result;
}

/* (union vec1 vec2) — elements in vec1 + elements in vec2 not already in vec1 */
ray_t* ray_union_fn(ray_t* vec1, ray_t* vec2) {
    if (ray_is_lazy(vec1)) vec1 = ray_lazy_materialize(vec1);
    if (ray_is_lazy(vec2)) vec2 = ray_lazy_materialize(vec2);

    if (ray_is_vec(vec1) && ray_is_vec(vec2)) {
        ray_t* part2 = ray_except_fn(vec2, vec1);
        if (RAY_IS_ERR(part2)) return part2;
        ray_t* result = ray_concat_fn(vec1, part2);
        ray_release(part2);
        return result;
    }

    /* Boxed list fallback */
    ray_t *_bx1 = NULL, *_bx2 = NULL;
    vec1 = unbox_vec_arg(vec1, &_bx1);
    if (RAY_IS_ERR(vec1)) return vec1;
    vec2 = unbox_vec_arg(vec2, &_bx2);
    if (RAY_IS_ERR(vec2)) { if (_bx1) ray_release(_bx1); return vec2; }
    if (!is_list(vec1) || !is_list(vec2)) { if (_bx1) ray_release(_bx1); if (_bx2) ray_release(_bx2); return ray_error("type", "union: both args must be lists, got %s and %s", ray_type_name(vec1->type), ray_type_name(vec2->type)); }
    int64_t len1 = ray_len(vec1), len2 = ray_len(vec2);
    ray_t** e1 = (ray_t**)ray_data(vec1);
    ray_t** e2 = (ray_t**)ray_data(vec2);

    ray_t* result = ray_alloc((len1 + len2) * sizeof(ray_t*));
    if (!result) { if (_bx1) ray_release(_bx1); if (_bx2) ray_release(_bx2); return ray_error("oom", NULL); }
    result->type = RAY_LIST;
    ray_t** out = (ray_t**)ray_data(result);
    int64_t count = 0;
    for (int64_t i = 0; i < len1; i++) { ray_retain(e1[i]); out[count++] = e1[i]; }
    for (int64_t i = 0; i < len2; i++) {
        int found = 0;
        for (int64_t j = 0; j < count; j++)
            if (atom_eq(out[j], e2[i])) { found = 1; break; }
        if (!found) { ray_retain(e2[i]); out[count++] = e2[i]; }
    }
    result->len = count;
    if (_bx1) ray_release(_bx1);
    if (_bx2) ray_release(_bx2);
    return result;
}

/* (sect vec1 vec2) — intersection: elements in both */
ray_t* ray_sect_fn(ray_t* vec1, ray_t* vec2) {
    if (ray_is_lazy(vec1)) vec1 = ray_lazy_materialize(vec1);
    if (ray_is_lazy(vec2)) vec2 = ray_lazy_materialize(vec2);

    if (ray_is_vec(vec1) && ray_is_vec(vec2)) {
        int64_t len1 = vec1->len;
        int64_t idx_stack[256];
        int64_t* idx = (len1 <= 256) ? idx_stack : (int64_t*)ray_sys_alloc((size_t)len1 * sizeof(int64_t));
        if (!idx) return ray_error("oom", NULL);
        hashset_t hs;
        ray_t* err = hashset_build(&hs, vec2, vec1, NULL);
        if (err) {
            if (idx != idx_stack) ray_sys_free(idx);
            return err;
        }
        hashset_find(&hs, vec1, 0, len1, idx);
        ray_release(hs.block);
        int64_t count = 0;
        for (int64_t i = 0; i < len1; i++)
            if (idx[i] != HS_EMPTY) idx[count++] = i;
        ray_t* result = ray_gather_by_idx(vec1, idx, count);
        if (idx != idx_stack) ray_sys_free(idx);
        return result;
    }

    /* Boxed list fallback */
    ray_t *_bx1 = NULL, *_bx2 = NULL;
    vec1 = unbox_vec_arg(vec1, &_bx1);
    if (RAY_IS_ERR(vec1)) return vec1;
    vec2 = unbox_vec_arg(vec2, &_bx2);
    if (RAY_IS_ERR(vec2)) { if (_bx1) ray_release(_bx1); return vec2; }
    if (!is_list(vec1) || !is_list(vec2)) { if (_bx1) ray_release(_bx1); if (_bx2) ray_release(_bx2); return ray_error("type", "sect: both args must be lists, got %s and %s", ray_type_name(vec1->type), ray_type_name(vec2->type)); }
    int64_t len1 = ray_len(vec1);
    ray_t** e1 = (ray_t**)ray_data(vec1);
    ray_t** e2 = (ray_t**)ray_data(vec2);
    int64_t len2 = ray_len(vec2);

    ray_t* result = ray_alloc(len1 * sizeof(ray_t*));
    if (!result) { if (_bx1) ray_release(_bx1); if (_bx2) ray_release(_bx2); return ray_error("oom", NULL); }
    result->type = RAY_LIST;
    ray_t** out = (ray_t**)ray_data(result);
    int64_t count = 0;
    for (int64_t i = 0; i < len1; i++) {
        for (int64_t j = 0; j < len2; j++) {
            if (atom_eq(e1[i], e2[j])) { ray_retain(e1[i]); out[count++] = e1[i]; break; }
        }
    }
    result->len = count;
    if (_bx1) ray_release(_bx1);
    if (_bx2) ray_release(_bx2);
    return result;
}

#define TAKE_FILL(T) { T* p = (T*)d, v; memcpy(&v, d, sizeof v); for (int64_t i = start; i < end; i++) p[i] = v; return; }
/* copies row 0's bytes over [start, end): row 0 is seeded by store_typed_elem, so every per-type rule is its */
static void take_fill(void* ctx, uint32_t task, int64_t start, int64_t end) {
    ray_t* r = ctx;
    char* d = ray_data(r);
    size_t w = ray_sym_elem_size(r->type, r->attrs), k = 1;
    if (start < 1) start = 1;
    while (k < w && d[k] == d[0]) k++;
    if (k == w) { memset(d + start * w, d[0], (size_t)(end - start) * w); return; }
    switch (w) {
        case 2: TAKE_FILL(uint16_t)
        case 4: TAKE_FILL(uint32_t)
        case 8: TAKE_FILL(uint64_t)
    }
    if (w == 16) for (int64_t i = start; i < end; i++) memcpy(d + i * 16, d, 16);
}
#undef TAKE_FILL

/* items [start, start+count) of a typed vector, copied as one block */
static ray_t* take_vec_range(ray_t* vec, int64_t start, int64_t count) {
    int esz = col_esz(vec);
    ray_t* result = col_vec_new(vec, count);
    if (RAY_IS_ERR(result)) return result;
    result->len = count;
    memcpy(ray_data(result), (char*)ray_data(vec) + start * esz, (size_t)(count * esz));
    /* SYM ids copied verbatim — resolve over the source domain. */
    if (vec->type == RAY_SYM) ray_sym_vec_adopt_domain(result, vec);
    col_propagate_str_pool(result, vec);
    /* the sentinels came with the copy; this sets HAS_NULLS and canonical NaNs, reading a slice's parent flag */
    bool has_nulls = (vec->attrs & RAY_ATTR_HAS_NULLS) ||
                     ((vec->attrs & RAY_ATTR_SLICE) && vec->slice_parent &&
                      (vec->slice_parent->attrs & RAY_ATTR_HAS_NULLS));
    if (has_nulls) {
        for (int64_t i = 0; i < count; i++)
            if (ray_vec_is_null(vec, start + i))
                ray_vec_set_null(result, i, true);
    }
    return result;
}

static ray_t* take_list_range(ray_t* vec, int64_t start, int64_t count) {
    ray_t** elems = (ray_t**)ray_data(vec);
    ray_t* result = ray_alloc(count * sizeof(ray_t*));
    if (!result) return ray_error("oom", NULL);
    result->type = RAY_LIST;
    result->len = count;
    ray_t** out = (ray_t**)ray_data(result);
    for (int64_t i = 0; i < count; i++) {
        ray_retain(elems[start + i]);
        out[i] = elems[start + i];
    }
    return result;
}

/* (take vec n) — first n elements (positive) or last |n| elements (negative) */
ray_t* ray_take_fn(ray_t* vec, ray_t* n_obj) {
    if (ray_is_lazy(vec)) vec = ray_lazy_materialize(vec);
    /* N must be an integer (or 2-elem i64 vector for range-take).  Reject
     * floats up front: as_i64(f64) reads the bit pattern and would cause
     * e.g. (take 1.0 2.0) to attempt a 4.6-quintillion-element allocation
     * and surface as "oom" — misleading for what is really a type error. */
    if (ray_is_atom(n_obj) && n_obj->type == -RAY_F64)
        return ray_error("type", "take: count must be an integer, got %s", ray_type_name(n_obj->type));
    /* Range take: (take collection [start amount]) — slice from start for amount elements */
    if (ray_is_vec(n_obj) && n_obj->type == RAY_I64 && ray_len(n_obj) == 2) {
        int64_t* idx = (int64_t*)ray_data(n_obj);
        int64_t start = idx[0];
        int64_t amount = idx[1];
        if (amount < 0) return ray_error("length", "take: range amount must be non-negative, got %lld", (long long)amount);

        /* Table range take */
        if (vec->type == RAY_TABLE) {
            int64_t ncols = ray_table_ncols(vec);
            ray_t* result = ray_table_new(ncols);
            if (RAY_IS_ERR(result)) return result;
            for (int64_t i = 0; i < ncols; i++) {
                ray_t* col = ray_table_get_col_idx(vec, i);
                int64_t name_id = ray_table_col_name(vec, i);
                ray_t* taken = ray_take_fn(col, n_obj);
                if (RAY_IS_ERR(taken)) { ray_release(result); return taken; }
                result = ray_table_add_col(result, name_id, taken);
                ray_release(taken);
                if (RAY_IS_ERR(result)) return result;
            }
            return result;
        }

        /* String range take */
        if (ray_is_atom(vec) && (-vec->type) == RAY_STR) {
            const char* s = ray_str_ptr(vec);
            int64_t slen = (int64_t)ray_str_len(vec);
            if (start < 0) start = slen + start;
            if (start < 0) start = 0;
            if (start >= slen) return ray_str("", 0);
            int64_t end = start + amount;
            if (end > slen) end = slen;
            return ray_str(s + start, (size_t)(end - start));
        }

        /* Typed vector range take */
        if (ray_is_vec(vec)) {
            int64_t len = ray_len(vec);
            if (start < 0) start = len + start;
            if (start < 0) start = 0;
            if (start >= len) {
                ray_t* empty = ray_vec_new(vec->type, 0);
                /* Empty STR result still needs the source's pool reference
                 * so downstream ops have a consistent owner. */
                if (vec->type == RAY_STR && !RAY_IS_ERR(empty))
                    col_propagate_str_pool(empty, vec);
                return empty;
            }
            int64_t end = start + amount;
            if (end > len) end = len;
            return take_vec_range(vec, start, end - start);
        }

        /* Dict range take — slice both keys and vals in parallel. */
        if (vec->type == RAY_DICT) {
            ray_t* keys = ray_dict_keys(vec);
            ray_t* vals = ray_dict_vals(vec);
            int64_t len = keys ? keys->len : 0;
            if (start < 0) start = len + start;
            if (start < 0) start = 0;
            int64_t end = start + amount;
            if (end > len) end = len;
            if (end < start) end = start;
            int64_t count = end - start;

            ray_t* nk = ray_vec_slice(keys, start, count);
            if (!nk || RAY_IS_ERR(nk)) return nk ? nk : ray_error("oom", NULL);

            ray_t* nv;
            if (vals && vals->type == RAY_LIST) {
                nv = ray_alloc(count * sizeof(ray_t*));
                if (!nv) { ray_release(nk); return ray_error("oom", NULL); }
                nv->type = RAY_LIST;
                nv->len  = count;
                ray_t** vsrc = (ray_t**)ray_data(vals);
                ray_t** vdst = (ray_t**)ray_data(nv);
                for (int64_t i = 0; i < count; i++) {
                    vdst[i] = vsrc[start + i];
                    if (vdst[i]) ray_retain(vdst[i]);
                }
            } else {
                nv = ray_vec_slice(vals, start, count);
                if (!nv || RAY_IS_ERR(nv)) { ray_release(nk); return nv ? nv : ray_error("oom", NULL); }
            }
            return ray_dict_new(nk, nv);
        }

        /* Boxed list range take */
        if (vec->type == RAY_LIST) {
            int64_t len = ray_len(vec);
            if (start < 0) start = len + start;
            if (start < 0) start = 0;
            if (start >= len) {
                ray_t* result = ray_alloc(0);
                result->type = RAY_LIST;
                result->len = 0;
                return result;
            }
            int64_t end = start + amount;
            if (end > len) end = len;
            return take_list_range(vec, start, end - start);
        }

        return ray_error("type", "take: range take unsupported for %s", ray_type_name(vec->type));
    }
    /* Char take: (take 'a' n) → string of n copies of char */
    if (ray_is_atom(vec) && vec->type == -RAY_STR && ray_str_len(vec) == 1 && ray_is_atom(n_obj) && is_numeric(n_obj)) {
        int64_t n = as_i64(n_obj);
        int64_t count = n < 0 ? -n : n;
        char buf[8192];
        if (count > (int64_t)sizeof(buf)) return ray_error("limit", NULL);
        for (int64_t i = 0; i < count; i++) buf[i] = vec->sdata[0];
        return ray_str(buf, (size_t)count);
    }
    /* Scalar take: (take value n) → repeat value n times */
    if (ray_is_atom(vec) && (-vec->type) != RAY_STR && ray_is_atom(n_obj) && is_numeric(n_obj)) {
        int64_t n = as_i64(n_obj);
        int64_t count = n < 0 ? -n : n;
        int8_t vtype = -(vec->type);
        ray_t* result = ray_vec_new(vtype, count);
        if (RAY_IS_ERR(result)) return result;
        result->len = count;
        if (count == 0) return result;
        store_typed_elem(result, 0, vec);
        ray_run_plan_t plan = ray_run_plan(count, ray_pardbg_min(RAY_PARALLEL_THRESHOLD));
        ray_run(&plan, take_fill, result);
        return result;
    }
    /* String take: (take "hello" 3) → "hel", with wrapping extension */
    if (ray_is_atom(vec) && (-vec->type) == RAY_STR && ray_is_atom(n_obj) && is_numeric(n_obj)) {
        const char* s = ray_str_ptr(vec);
        int64_t slen = (int64_t)ray_str_len(vec);
        int64_t n = as_i64(n_obj);
        int64_t abs_n = n < 0 ? -n : n;
        char buf[8192];
        if (abs_n > (int64_t)sizeof(buf)) return ray_error("limit", NULL);
        if (slen == 0) {
            return ray_str("", 0);
        }
        if (n >= 0) {
            for (int64_t i = 0; i < abs_n; i++) buf[i] = s[i % slen];
        } else {
            for (int64_t i = 0; i < abs_n; i++) {
                int64_t si = slen - (abs_n - i) % slen;
                if (si == slen) si = 0;
                buf[i] = s[si];
            }
        }
        return ray_str(buf, (size_t)abs_n);
    }
    /* Table take: apply take to each column */
    if (vec->type == RAY_TABLE && is_numeric(n_obj)) {
        int64_t ncols = ray_table_ncols(vec);
        ray_t* result = ray_table_new(ncols);
        if (RAY_IS_ERR(result)) return result;
        for (int64_t i = 0; i < ncols; i++) {
            ray_t* col = ray_table_get_col_idx(vec, i);
            int64_t name_id = ray_table_col_name(vec, i);
            ray_t* taken = ray_take_fn(col, n_obj);
            if (RAY_IS_ERR(taken)) { ray_release(result); return taken; }
            result = ray_table_add_col(result, name_id, taken);
            ray_release(taken);
            if (RAY_IS_ERR(result)) return result;
        }
        return result;
    }
    /* Dict take: apply take to keys and vals in parallel.  Wrapping for
     * |n| > pair count works the same as for typed vectors. */
    if (vec->type == RAY_DICT && is_numeric(n_obj)) {
        ray_t* keys = ray_dict_keys(vec);
        ray_t* vals = ray_dict_vals(vec);
        if (!keys) return ray_error("type", "take: dict has no keys vector");
        ray_t* nk = ray_take_fn(keys, n_obj);
        if (RAY_IS_ERR(nk)) return nk;
        ray_t* nv = vals ? ray_take_fn(vals, n_obj) : ray_list_new(0);
        if (!nv || RAY_IS_ERR(nv)) { ray_release(nk); return nv ? nv : ray_error("oom", NULL); }
        return ray_dict_new(nk, nv);
    }
    /* Typed vector take with extension */
    if (ray_is_vec(vec) && is_numeric(n_obj)) {
        int64_t len = ray_len(vec);
        int64_t n = as_i64(n_obj);
        int64_t abs_n = n < 0 ? -n : n;
        if (abs_n <= len) return take_vec_range(vec, n < 0 ? len - abs_n : 0, abs_n);
        int8_t vtype = vec->type;
        int esz = ray_sym_elem_size(vtype, vec->attrs);
        ray_t* result = (vtype == RAY_SYM)
                      ? ray_sym_vec_new(vec->attrs & RAY_SYM_W_MASK, abs_n)
                      : ray_vec_new(vtype, abs_n);
        if (RAY_IS_ERR(result)) return result;
        result->len = abs_n;
        char* src = (char*)ray_data(vec);
        char* dst = (char*)ray_data(result);
        if (len == 0) {
            /* charv null is the BLANK (0x20), not the zero byte */
            memset(dst, vtype == RAY_CHARV ? 0x20 : 0, (size_t)(abs_n * esz));
        } else if (n >= 0 && abs_n > 0) {
            /* Doubling tile-copy: O(log(abs_n/len)) memcpys instead of
             * abs_n calls of esz bytes each.  Invariant: after every
             * memcpy `copied` is a multiple of `len`, so dst[0..copied)
             * holds a perfect tile and we can keep doubling from dst[0].
             * The final partial copy is < copied so it stays within the
             * already-tiled prefix. */
            int64_t to_copy = abs_n < len ? abs_n : len;
            memcpy(dst, src, (size_t)(to_copy * esz));
            int64_t copied = to_copy;
            while (copied + copied <= abs_n) {
                memcpy(dst + copied * esz, dst, (size_t)(copied * esz));
                copied *= 2;
            }
            int64_t remaining = abs_n - copied;
            if (remaining > 0)
                memcpy(dst + copied * esz, dst, (size_t)(remaining * esz));
        } else if (n < 0) {
            /* Negative: take from end with wrap */
            for (int64_t i = 0; i < abs_n; i++) {
                int64_t si = len - (abs_n - i) % len;
                if (si == len) si = 0;
                memcpy(dst + i * esz, src + si * esz, esz);
            }
        }
        /* RAY_STR: the copied ray_str_t records still reference the
         * source's str_pool by pool_off — propagate the pool ray_t
         * (with retain) so the result owns a valid backing store.
         * Without this, a subsequent op (e.g. asc) would see
         * result->str_pool == NULL while the elements still point
         * past the SSO threshold, tripping the assertion in
         * ray_str_t_ptr / strsort_repack_window / strkey_cmp. */
        if (vtype == RAY_STR) col_propagate_str_pool(result, vec);
        /* SYM ids copied verbatim — resolve over the source domain. */
        if (vtype == RAY_SYM) ray_sym_vec_adopt_domain(result, vec);
        /* Propagate null bitmap — check parent's flag for slices */
        bool has_nulls = len > 0 &&
                         ((vec->attrs & RAY_ATTR_HAS_NULLS) ||
                          ((vec->attrs & RAY_ATTR_SLICE) && vec->slice_parent &&
                           (vec->slice_parent->attrs & RAY_ATTR_HAS_NULLS)));
        if (has_nulls) {
            if (n >= 0) {
                for (int64_t i = 0; i < abs_n; i++)
                    if (ray_vec_is_null(vec, i % len))
                        ray_vec_set_null(result, i, true);
            } else {
                for (int64_t i = 0; i < abs_n; i++) {
                    int64_t si = len - (abs_n - i) % len;
                    if (si == len) si = 0;
                    if (ray_vec_is_null(vec, si))
                        ray_vec_set_null(result, i, true);
                }
            }
        }
        return result;
    }
    ray_t* _bx = NULL;
    vec = unbox_vec_arg(vec, &_bx);
    if (RAY_IS_ERR(vec)) return vec;
    if (!is_list(vec) || !is_numeric(n_obj))
        { if (_bx) ray_release(_bx); return ray_error("type", "take: requires a list and a numeric count, got %s and %s", ray_type_name(vec->type), ray_type_name(n_obj->type)); }
    int64_t len = ray_len(vec);
    int64_t n = as_i64(n_obj);
    ray_t** elems = (ray_t**)ray_data(vec);

    int64_t abs_n = n < 0 ? -n : n;
    if (abs_n <= len) {
        ray_t* run = take_list_range(vec, n < 0 ? len - abs_n : 0, abs_n);
        if (_bx) ray_release(_bx);
        return run;
    }
    int64_t elem_count = abs_n;
    ray_t* result = ray_alloc(elem_count * sizeof(ray_t*));
    if (!result) { if (_bx) ray_release(_bx); return ray_error("oom", NULL); }
    result->type = RAY_LIST;
    result->len = elem_count;
    ray_t** out = (ray_t**)ray_data(result);
    if (len == 0) {
        result->len = 0;
    } else if (n >= 0) {
        for (int64_t i = 0; i < elem_count; i++) {
            ray_retain(elems[i % len]);
            out[i] = elems[i % len];
        }
    } else {
        for (int64_t i = 0; i < elem_count; i++) {
            int64_t si = len - (elem_count - i) % len;
            if (si == len) si = 0;
            ray_retain(elems[si]);
            out[i] = elems[si];
        }
    }
    if (_bx) ray_release(_bx);
    return result;
}

/* (at vec idx) or (at table 'col) — index into vector or table */
ray_t* ray_at_fn(ray_t* vec, ray_t* idx) {
    if (ray_is_lazy(vec)) vec = ray_lazy_materialize(vec);
    /* Table column access by symbol key — return the typed vector directly.
     * A column loaded from a splayed/parted table is still in
     * segmented (RAY_IS_PARTED) form; the query path flattens it lazily, but a
     * direct `(at table 'col)` must materialize it so downstream `(at col i)` /
     * count / formatting see a dense vector instead of failing with `type`. */
    if (vec->type == RAY_TABLE && idx->type == -RAY_SYM) {
        ray_t* col = ray_table_get_col(vec, idx->i64);
        if (!col) return ray_error("domain", "at: unknown table column");
        if (RAY_IS_PARTED(col->type)) return parted_to_flat_vec(col);
        if (col->type == RAY_MAPCOMMON) return materialize_mapcommon(col);
        ray_retain(col);
        return col;
    }

    /* Table row access by integer index: (at table 0) → {col1: val1, col2: val2} */
    if (vec->type == RAY_TABLE && ray_is_atom(idx) &&
        (idx->type == -RAY_I64 || idx->type == -RAY_I32 ||
         idx->type == -RAY_I16 || idx->type == -RAY_BYTE_ONLY)) {
        int64_t row = as_i64(idx);
        int64_t nrows = ray_table_nrows(vec);
        if (row < 0 || row >= nrows) return ray_error("domain", "at: row index %lld out of range for table of %lld rows", (long long)row, (long long)nrows);
        int64_t ncols = ray_table_ncols(vec);
        /* Build a dict: keys SYM vec + vals LIST */
        ray_t* keys = ray_sym_vec_new(RAY_SYM_W64, ncols);
        if (RAY_IS_ERR(keys)) return keys;
        ray_t* vals = ray_list_new(ncols);
        if (RAY_IS_ERR(vals)) { ray_release(keys); return vals; }
        for (int64_t c = 0; c < ncols; c++) {
            int64_t key_id = ray_table_col_name(vec, c);
            keys = ray_vec_append(keys, &key_id);
            if (RAY_IS_ERR(keys)) { ray_release(vals); return keys; }
            ray_t* col = ray_table_get_col_idx(vec, c);
            int alloc = 0;
            ray_t* val = collection_elem(col, row, &alloc);
            if (RAY_IS_ERR(val)) { ray_release(keys); ray_release(vals); return val; }
            vals = ray_list_append(vals, val);
            if (alloc) ray_release(val);
            if (RAY_IS_ERR(vals)) { ray_release(keys); return vals; }
        }
        return ray_dict_new(keys, vals);
    }

    /* Table row selection by index vector: apply the row ids to each
     * column and return a table.  Keep this before the generic collection
     * fallback; otherwise a table indexed by millions of row ids becomes
     * a LIST of row dictionaries. */
    if (vec->type == RAY_TABLE && idx->type == RAY_I64) {
        int64_t nrows = ray_table_nrows(vec);
        int64_t nidx = ray_len(idx);
        int64_t* ids = (int64_t*)ray_data(idx);
        for (int64_t i = 0; i < nidx; i++) {
            if (ids[i] < 0 || ids[i] >= nrows)
                return ray_error("domain", "at: row index %lld out of range for table of %lld rows", (long long)ids[i], (long long)nrows);
        }

        int64_t ncols = ray_table_ncols(vec);
        ray_t* result = ray_table_new(ncols);
        if (!result || RAY_IS_ERR(result)) return result ? result : ray_error("oom", NULL);
        for (int64_t c = 0; c < ncols; c++) {
            ray_t* col = ray_table_get_col_idx(vec, c);
            int64_t name = ray_table_col_name(vec, c);
            if (!col) continue;
            ray_t* gathered = ray_gather_by_idx(col, ids, nidx);
            if (!gathered || RAY_IS_ERR(gathered)) {
                ray_release(result);
                return gathered ? gathered : ray_error("oom", NULL);
            }
            result = ray_table_add_col(result, name, gathered);
            ray_release(gathered);
            if (!result || RAY_IS_ERR(result))
                return result ? result : ray_error("oom", NULL);
        }
        return result;
    }

    /* Dict key access: (at dict key) → value or 0Nl if missing */
    if (vec->type == RAY_DICT) {
        ray_t* v = ray_dict_get(vec, idx);
        if (v) return v;
        return ray_typed_null(-RAY_I64); /* 0Nl for missing key */
    }

    /* String indexing: (at "hello" 1) → 'e', (at "hello" [0 4]) → "ho" */
    if (ray_is_atom(vec) && (-vec->type) == RAY_STR) {
        const char* s = ray_str_ptr(vec);
        size_t slen = ray_str_len(vec);
        if (is_collection(idx)) {
            /* Multiple indices → build string from chars */
            int64_t idxlen = ray_len(idx);
            char buf[8192];
            if ((size_t)idxlen > sizeof(buf)) return ray_error("limit", NULL);
            for (int64_t j = 0; j < idxlen; j++) {
                int alloc = 0;
                ray_t* ie = collection_elem(idx, j, &alloc);
                int64_t k = as_i64(ie);
                if (alloc) ray_release(ie);
                if (k < 0 || (size_t)k >= slen) return ray_error("domain", "at: string index %lld out of range for length %lld", (long long)k, (long long)slen);
                buf[j] = s[k];
            }
            return ray_str(buf, (size_t)idxlen);
        }
        int64_t i = as_i64(idx);
        if (i < 0 || (size_t)i >= slen) return ray_error("domain", "at: string index %lld out of range for length %lld", (long long)i, (long long)slen);
        /* Return 1-char string atom */
        return ray_str(&s[i], 1);
    }

    /* Vector index: (at vec [i j k]) → vector of values */
    if (is_collection(idx) && idx->type != -RAY_SYM) {
        int64_t idxlen = ray_len(idx);
        ray_t* result = ray_alloc(idxlen * sizeof(ray_t*));
        if (!result) return ray_error("oom", NULL);
        result->type = RAY_LIST;
        result->len = idxlen;
        ray_t** out = (ray_t**)ray_data(result);
        for (int64_t j = 0; j < idxlen; j++) {
            int alloc = 0;
            ray_t* idx_elem = collection_elem(idx, j, &alloc);
            if (RAY_IS_ERR(idx_elem)) {
                /* len was pre-set to idxlen: zero it BEFORE the release or
                 * ray_release walks the unfilled slots as child pointers
                 * (uninitialized garbage -> heap corruption).  Same pattern
                 * as ray_map_fn's error path. */
                for (int64_t k = 0; k < j; k++) ray_release(out[k]);
                result->len = 0;
                ray_release(result);
                return idx_elem;
            }
            ray_t* sub_idx = idx_elem;
            ray_t* val = ray_at_fn(vec, sub_idx);
            if (alloc) ray_release(idx_elem);
            if (RAY_IS_ERR(val)) {
                for (int64_t k = 0; k < j; k++) ray_release(out[k]);
                result->len = 0;
                ray_release(result);
                return val;
            }
            out[j] = val;
        }
        return result;
    }

    if (idx->type != -RAY_I64 && idx->type != -RAY_I32 &&
        idx->type != -RAY_I16 && idx->type != -RAY_BYTE_ONLY)
        return ray_error("type", "at: index must be an integer, got %s", ray_type_name(idx->type));
    int64_t i = as_i64(idx);

    /* Typed vector: extract element directly */
    if (ray_is_vec(vec)) {
        int64_t len = ray_len(vec);
        if (i < 0 || i >= len) return ray_typed_null(-vec->type); /* out of bounds → typed null */
        int alloc = 0;
        ray_t* elem = collection_elem(vec, i, &alloc);
        /* collection_elem always allocates for typed vecs, so elem is owned */
        return elem;
    }

    if (!is_list(vec)) return ray_error("type", "at: cannot index %s", ray_type_name(vec->type));
    int64_t len = ray_len(vec);
    if (i < 0 || i >= len) return ray_typed_null(-RAY_I64); /* out of bounds → 0Nl */
    ray_t* elem = ((ray_t**)ray_data(vec))[i];
    ray_retain(elem);
    return elem;
}


/* The one bucket every null row cell hashes to (join.c's JOIN_NULL_HASH); equality decides. */
#define ROW_NULL_HASH 0x9E3779B97F4A7C15ULL

/* One typed pass for an atom needle over a typed vector, from `start`: atom_eq's law hoisted out of the loop.  A
 * same-type slot compares raw payloads (a sym cell at its width, the needle re-expressed in a file domain first),
 * a cross-type numeric pair compares as f64, and any other pair meets only at a null.  The row, or -1. */
static int64_t find_scan(ray_t* vec, ray_t* val, int64_t start) {
    int64_t n = vec->len;
    bool has_nulls = (vec->attrs & RAY_ATTR_HAS_NULLS) != 0;
    const void* a = ray_data(vec);
    if (atom_is_oob_null(val)) {
        if (has_nulls) for (int64_t i = start; i < n; i++) if (ray_vec_is_null(vec, i)) return i;
        return -1;
    }
    if (!ray_is_atom(val)) return -1;
#define FIND_SCAN(EQ) do {                                          \
        if (has_nulls) {                                            \
            for (int64_t i = start; i < n; i++) {                   \
                if (ray_vec_is_null(vec, i)) continue;              \
                if (EQ) return i;                                   \
            }                                                       \
        } else {                                                    \
            for (int64_t i = start; i < n; i++)                     \
                if (EQ) return i;                                   \
        }                                                           \
        return -1;                                                  \
    } while (0)
    if (val->type == -vec->type) {
        switch (vec->type) {
        case RAY_I64: RAY_TEMPORAL64_CASES: { int64_t v = val->i64; FIND_SCAN(((const int64_t*)a)[i] == v); }
        case RAY_I32: RAY_TEMPORAL32_CASES: { int32_t v = val->i32; FIND_SCAN(((const int32_t*)a)[i] == v); }
        case RAY_I16:                       { int16_t v = val->i16; FIND_SCAN(((const int16_t*)a)[i] == v); }
        case RAY_BOOL:                      { bool v = val->b8;     FIND_SCAN(((const bool*)a)[i] == v); }
        RAY_BYTE_CASES:                     { uint8_t v = val->u8;  FIND_SCAN(((const uint8_t*)a)[i] == v); }
        case RAY_F64: RAY_TEMPORALF_CASES:  { double v = val->f64;  FIND_SCAN(((const double*)a)[i] == v); }
        case RAY_F32:                       { double v = val->f64;  FIND_SCAN((double)((const float*)a)[i] == v); }
        case RAY_GUID: {
            const uint8_t* g = ray_guid_bytes(val);
            FIND_SCAN(memcmp((const uint8_t*)a + i * 16, g, 16) == 0);
        }
        case RAY_SYM: {
            int64_t v = val->i64;
            struct ray_sym_domain_s* dom = ray_sym_vec_domain(vec);
            if (dom != ray_sym_runtime_domain()) {
                ray_t* s = ray_sym_str(v);
                v = s ? ray_sym_domain_find(dom, ray_str_ptr(s), ray_str_len(s)) : -1;
                if (v < 0) return -1;
            }
            switch (vec->attrs & RAY_SYM_W_MASK) {
            case RAY_SYM_W8:  FIND_SCAN(((const uint8_t*)a)[i] == v);
            case RAY_SYM_W16: FIND_SCAN(((const uint16_t*)a)[i] == v);
            case RAY_SYM_W32: FIND_SCAN(((const uint32_t*)a)[i] == v);
            default:          FIND_SCAN(((const int64_t*)a)[i] == v);
            }
        }
        case RAY_STR: {
            const char* kp = ray_str_ptr(val);
            size_t kl = ray_str_len(val);
            for (int64_t i = start; i < n; i++) {
                if (has_nulls && ray_vec_is_null(vec, i)) continue;
                size_t l = 0;
                const char* p = ray_str_vec_get(vec, i, &l);
                if ((p ? l : 0) == kl && (kl == 0 || memcmp(p, kp, kl) == 0)) return i;
            }
            return -1;
        }
        default: return -1;
        }
    }
    if (!is_numeric(val)) return -1;
    double v = as_f64(val);
    switch (vec->type) {
    case RAY_I64:   FIND_SCAN((double)((const int64_t*)a)[i] == v);
    case RAY_I32:   FIND_SCAN((double)((const int32_t*)a)[i] == v);
    case RAY_I16:   FIND_SCAN((double)((const int16_t*)a)[i] == v);
    case RAY_BOOL:  FIND_SCAN((double)((const bool*)a)[i] == v);
    RAY_BYTE_CASES: FIND_SCAN((double)((const uint8_t*)a)[i] == v);
    case RAY_F64:   FIND_SCAN(((const double*)a)[i] == v);
    case RAY_F32:   FIND_SCAN((double)((const float*)a)[i] == v);
    default:        return -1;
    }
#undef FIND_SCAN
}

/* Symbol ids are not in lexical order, and the two vectors may use
 * different domains or id widths. Resolve each cell in its own domain. */
static int64_t sorted_sym_bound(ray_t* col, int64_t lo, int64_t hi, ray_t* key, int64_t j, int upper) {
    ray_t* k = ray_is_atom(key) ? ray_sym_str(key->i64) : ray_sym_vec_cell(key, j);
    if (!k) return -1;
    while (lo < hi) {
        int64_t mid = lo + (hi - lo) / 2;
        ray_t* value = ray_sym_vec_cell(col, mid);
        if (!value) return -1;
        int c = ray_str_cmp(value, k);
        if (upper ? c <= 0 : c < 0) lo = mid + 1; else hi = mid;
    }
    return lo;
}

static int64_t sorted_guid_bound(ray_t* vec, int64_t lo, int64_t hi, ray_t* key, int64_t j, int upper) {
    const uint8_t* p = (const uint8_t*)ray_data(vec);
    const uint8_t* k = ray_is_atom(key) ? ray_guid_bytes(key) : (const uint8_t*)ray_data(key) + j * 16;
    while (lo < hi) {
        int64_t mid = lo + (hi - lo) / 2;
        int c = memcmp(p + mid * 16, k, 16);
        if (upper ? c <= 0 : c < 0) lo = mid + 1; else hi = mid;
    }
    return lo;
}

int64_t ray_sorted_bound(ray_t* vec, int64_t lo, int64_t hi, ray_t* key, int64_t j, int upper) {
    const void* a = ray_data(vec);
#define SORTED_BOUND(T, F) do {                                                          \
        const T* p = (const T*)a;                                                        \
        T k = ray_is_atom(key) ? (T)key->F : ((const T*)ray_data(key))[j];               \
        while (lo < hi) {                                                                \
            int64_t mid = lo + (hi - lo) / 2;                                            \
            if (upper ? p[mid] <= k : p[mid] < k) lo = mid + 1; else hi = mid;           \
        }                                                                                \
        return lo;                                                                       \
    } while (0)
    switch (vec->type) {
    case RAY_I64: RAY_TEMPORAL64_CASES: SORTED_BOUND(int64_t, i64);
    case RAY_I32: RAY_TEMPORAL32_CASES: SORTED_BOUND(int32_t, i32);
    case RAY_I16:                       SORTED_BOUND(int16_t, i16);
    case RAY_BOOL:                      SORTED_BOUND(bool,    b8);
    RAY_BYTE_CASES:                     SORTED_BOUND(uint8_t, u8);
    case RAY_F64: RAY_TEMPORALF_CASES:  SORTED_BOUND(double,  f64);
    case RAY_F32:                       SORTED_BOUND(float,   f64);
    case RAY_SYM: return sorted_sym_bound(vec, lo, hi, key, j, upper);
    case RAY_GUID: return sorted_guid_bound(vec, lo, hi, key, j, upper);
    default:                            return -1;
    }
#undef SORTED_BOUND
}

/* The bounds of keys [j0, j0 + m) into out[0..m), every key searched on its own: a run of keys starts afresh,
 * whatever the keys before it were, so a list cut anywhere answers as the list whole.  Fewer than 1024 keys, and
 * doubles that do not ascend, take the per-key search.  0 on a lane with no batch (sym, guid). */
static int sorted_bounds_run(ray_t* vec, ray_t* keys, int64_t j0, int64_t m, int64_t first, int upper, int64_t* out) {
    int64_t n = vec->len - first;
    int64_t offset = first - upper;
#define BEFORE(v, k) (upper ? (v) <= (k) : (v) < (k))
#define ADVANCE(r, k) do {                                                              \
        uint64_t at = (uint64_t)((r) + 1) + (uint64_t)step - 1;                         \
        if (at < (uint64_t)n && BEFORE(p[at], (k))) (r) = (int64_t)at;                  \
    } while (0)
#define SORTED_BATCH(T, FLOAT) do {                                                     \
        const T* p = (const T*)ray_data(vec) + first;                                   \
        const T* q = (const T*)ray_data(keys) + j0;                                     \
        bool each = m < 1024;                                                           \
        bool ordered = !each && !(FLOAT && isnan((double)q[0]));                        \
        for (int64_t j = 1; ordered && j < 32; j++)                                     \
            ordered = q[j] >= q[j - 1];                                                 \
        /* Sample the rank span of sparse probes before reusing bounds. */              \
        bool nearby = ordered;                                                          \
        if (nearby && n / keys->len > 256) {                                            \
            int64_t lo = ray_sorted_bound(vec, first, vec->len, keys, j0, upper);       \
            int64_t hi = ray_sorted_bound(vec, first, vec->len, keys, j0 + 31, upper);  \
            nearby = hi - lo <= 1024;                                                   \
        }                                                                               \
        int64_t j = 0;                                                                  \
        if (nearby) {                                                                   \
            int64_t lo = ray_sorted_bound(vec, first, vec->len, keys, j0, upper) - first;\
            out[0] = lo + offset;                                                       \
            for (j = 1; j < m; j++) {                                                   \
                T k = q[j];                                                             \
                if (!(k >= q[j - 1])) break;                                            \
                if (lo == n || !BEFORE(p[lo], k)) {                                     \
                    out[j] = lo + offset;                                               \
                    continue;                                                           \
                }                                                                       \
                int64_t stride = 1;                                                     \
                while (stride < n - lo && BEFORE(p[lo + stride], k)) {                  \
                    lo += stride;                                                       \
                    stride *= 2;                                                        \
                    if (stride > 1024) break;                                           \
                }                                                                       \
                /* one wide jump bisects the rest, two in a row are sparse keys: the batch below.  A \
                 * float s# may hold a tolerant inversion (Dkwqvn): it leaves at the first. */   \
                if (stride > 1024 && (FLOAT || (j > 1 && out[j - 1] - out[j - 2] > 1024))) break;\
                int64_t hi = stride > 1024 ? n : lo + (stride < n - lo ? stride : n - lo);\
                lo++;                                                                   \
                while (lo < hi) {                                                       \
                    int64_t mid = lo + (hi - lo) / 2;                                   \
                    if (BEFORE(p[mid], k)) lo = mid + 1; else hi = mid;                 \
                }                                                                       \
                out[j] = lo + offset;                                                   \
            }                                                                           \
            if (j == m) return 1;                                                       \
        }                                                                               \
        each = each || (FLOAT && sizeof(T) == sizeof(double) && !ordered);              \
        int64_t stride = 1;                                                             \
        while (stride <= n / 2) stride *= 2;                                            \
        for (; !each && j <= m - 4; j += 4) {                                           \
            int64_t a = -1, b = -1, c = -1, d = -1;                                     \
            T ka = q[j], kb = q[j + 1], kc = q[j + 2], kd = q[j + 3];                   \
            for (int64_t step = stride; step > 0; step /= 2) {                          \
                ADVANCE(a, ka); ADVANCE(b, kb); ADVANCE(c, kc); ADVANCE(d, kd);         \
            }                                                                           \
            out[j]     = FLOAT && !upper && isnan((double)ka) ? 0 : a + 1 + offset;     \
            out[j + 1] = FLOAT && !upper && isnan((double)kb) ? 0 : b + 1 + offset;     \
            out[j + 2] = FLOAT && !upper && isnan((double)kc) ? 0 : c + 1 + offset;     \
            out[j + 3] = FLOAT && !upper && isnan((double)kd) ? 0 : d + 1 + offset;     \
        }                                                                               \
        for (; j < m; j++) {                                                            \
            out[j] = FLOAT && isnan((double)q[j]) ? (upper ? first - 1 : 0)             \
                   : ray_sorted_bound(vec, first, vec->len, keys, j0 + j, upper) - upper;\
        }                                                                               \
        return 1;                                                                       \
    } while (0)
    switch (vec->type) {
    case RAY_I64: RAY_TEMPORAL64_CASES: SORTED_BATCH(int64_t, 0);
    case RAY_I32: RAY_TEMPORAL32_CASES: SORTED_BATCH(int32_t, 0);
    case RAY_I16: SORTED_BATCH(int16_t, 0);
    case RAY_BOOL: SORTED_BATCH(bool, 0);
    RAY_BYTE_CASES: SORTED_BATCH(uint8_t, 0);
    case RAY_F32: SORTED_BATCH(float, 1);
    case RAY_F64: RAY_TEMPORALF_CASES: SORTED_BATCH(double, 1);
    default: return 0;
    }
#undef SORTED_BATCH
#undef ADVANCE
#undef BEFORE
}

typedef struct {
    ray_t* vec, *keys;
    int64_t first, at, *out;
    int upper;
} sorted_bounds_t;

/* A task writes its own keys' slots whole, so one run twice writes the same answers. */
static void sorted_bounds_task(void* ctx, uint32_t task, int64_t start, int64_t end) {
    (void)task;
    const sorted_bounds_t* b = ctx;
    sorted_bounds_run(b->vec, b->keys, b->at + start, end - start, b->first, b->upper, b->out + b->at + start);
}

/* kdbx/ref/mt-primitives.md:29: a lookup's probe phase is what runs in parallel.  The keys go to the runner a
 * slab at a time, the interrupt polled between slabs (a task never polls it), over a domain no task writes.  A
 * run of no keys answers whether the lane has a batch, before anything is dispatched. */
int ray_sorted_bounds_vec(ray_t* vec, ray_t* keys, int64_t first, int upper, int64_t* out) {
    const int64_t slab = INT64_C(1) << 20;
    int64_t m = keys->len;
    if (vec->len - first < 64 || m < 1024 || !sorted_bounds_run(vec, keys, 0, 0, first, upper, out)) return 0;
    sorted_bounds_t b = { .vec = vec, .keys = keys, .first = first, .out = out, .upper = upper };
    for (; b.at < m; b.at += slab) {
        if (ray_interrupted()) return -1;
        ray_run_plan_t plan = ray_run_plan(m - b.at < slab ? m - b.at : slab, ray_pardbg_min(RAY_PARALLEL_THRESHOLD));
        ray_run(&plan, sorted_bounds_task, &b);
    }
    return 1;
}

bool ray_sorted_span(ray_t* vec, ray_t* a, ray_t* b, int64_t* lo, int64_t* hi) {
    if (!ray_attr_is_sorted(vec)) return false;
    /* Integer and temporal integer sentinels, and the all-zero guid, already sort below every non-null
     * key. A pessimistic mapped null flag does not invalidate those bounds. */
    if (vec->attrs & RAY_ATTR_HAS_NULLS) {
        switch (vec->type) {
        case RAY_I16: case RAY_I32: case RAY_I64: case RAY_GUID:
        RAY_TEMPORAL32_CASES: RAY_TEMPORAL64_CASES:
            break;
        default:
            return false;
        }
    }
    if (!a || !ray_is_atom(a) || a->type != -vec->type || atom_is_oob_null(a)) return false;
    if (b && (!ray_is_atom(b) || b->type != -vec->type || atom_is_oob_null(b))) return false;
    *lo = ray_sorted_bound(vec, 0, vec->len, a, 0, 0);
    if (*lo < 0) return false;
    *hi = ray_sorted_bound(vec, 0, vec->len, b ? b : a, 0, 1);
    return true;
}

/* `val` a member of the attributed vector `vec`: 1/0 through the index (hash first, then the sorted lane), -1 when no
 * lane applies — the scan owns nulls, promotion and every other type. */
static int attr_contains(ray_t* vec, ray_t* val) {
    int64_t key, lo, hi;
    if (ray_index_has(vec) && ray_index_atom_key(vec, val, &key)) {
        ray_idx_consults[IDX_SITE_IN]++;
        int r = ray_index_has_key(vec, key);
        if (r >= 0) { ray_idx_hits[IDX_SITE_IN]++; return r; }
    }
    if (use_sorted_lookup(vec)) {
        ray_idx_consults[IDX_SITE_IN]++;
        if (ray_sorted_span(vec, val, NULL, &lo, &hi)) { ray_idx_hits[IDX_SITE_IN]++; return hi > lo; }
    }
    return -1;
}

/* An atom needle over a typed vector: the index when the domain carries one, else the typed scan.  The row, or -1. */
static int64_t find_atom(ray_t* vec, ray_t* val) {
    bool has_nulls = (vec->attrs & RAY_ATTR_HAS_NULLS) != 0;
    bool val_null = atom_is_oob_null(val);

    /* Float and cross-family needles fall through to the scan, which owns promotion semantics. */
    if (!val_null && ray_is_atom(val) && ray_index_has(vec) && (!has_nulls || ray_index_wake(vec) == RAY_IDX_PART)) {
        int64_t needle;
        if (ray_index_atom_key(vec, val, &needle)) {
            ray_idx_consults[IDX_SITE_FIND]++;
            int64_t row = ray_index_find_row(vec, needle);
            if (row >= -1) {   /* -2 means not eligible — fall through */
                ray_idx_hits[IDX_SITE_FIND]++;
                return row;
            }
        }
    }
    if (use_sorted_lookup(vec)) {
        ray_idx_consults[IDX_SITE_FIND]++;
        int64_t lo, hi;
        if (ray_sorted_span(vec, val, NULL, &lo, &hi)) { ray_idx_hits[IDX_SITE_FIND]++; return hi > lo ? lo : -1; }
    }
    return find_scan(vec, val, 0);
}

/* (find vec val) — index of first occurrence, or -1 */
ray_t* ray_find_fn(ray_t* vec, ray_t* val) {
    if (ray_is_lazy(vec)) vec = ray_lazy_materialize(vec);
    if (ray_is_lazy(val)) val = ray_lazy_materialize(val);
    /* String find: (find "hello" 'l') → index of char in string */
    if (ray_is_atom(vec) && (-vec->type) == RAY_STR && ray_is_atom(val) && val->type == -RAY_STR && ray_str_len(val) == 1) {
        const char* s = ray_str_ptr(vec);
        size_t slen = ray_str_len(vec);
        char c = ray_str_ptr(val)[0];
        for (size_t i = 0; i < slen; i++) {
            if (s[i] == c) return make_i64((int64_t)i);
        }
        return ray_typed_null(-RAY_I64);
    }
    /* Vector val: (find vec [v1 v2]) → dense I64 [idx1 idx2]; two typed vectors share membership's lookup */
    if (is_collection(val) && !ray_is_atom(val)) {
        int64_t vlen = ray_len(val);
        ray_t* result = ray_vec_new(RAY_I64, vlen);
        if (RAY_IS_ERR(result)) return result;
        result->len = vlen;
        if (ray_is_vec(val) && ray_is_vec(vec)) return probe_vec(vec, val, result);
        /* Fallback (LIST/mixed): per-element scalar find into the dense buffer. */
        int64_t* out = (int64_t*)ray_data(result);
        bool any_null = false;
        for (int64_t j = 0; j < vlen; j++) {
            int alloc = 0;
            ray_t* ve = collection_elem(val, j, &alloc);
            ray_t* one = ray_find_fn(vec, ve);   /* scalar → i64 atom or 0Nl */
            if (alloc) ray_release(ve);
            if (RAY_IS_ERR(one)) { ray_release(result); return one; }
            if (RAY_ATOM_IS_NULL(one)) { out[j] = NULL_I64; any_null = true; }
            else out[j] = one->i64;
            ray_release(one);
        }
        if (any_null) result->attrs |= RAY_ATTR_HAS_NULLS;
        return result;
    }
    if (ray_is_vec(vec)) {
        int64_t row = find_atom(vec, val);
        return row < 0 ? ray_typed_null(-RAY_I64) : make_i64(row);
    }
    ray_t* _bx = NULL;
    vec = unbox_vec_arg(vec, &_bx);
    if (RAY_IS_ERR(vec)) return vec;
    if (!is_list(vec)) { if (_bx) ray_release(_bx); return ray_error("type", "find: vec arg must be a list, got %s", ray_type_name(vec->type)); }
    int64_t len = ray_len(vec);
    ray_t** elems = (ray_t**)ray_data(vec);
    for (int64_t i = 0; i < len; i++) {
        if (atom_eq(elems[i], val)) { if (_bx) ray_release(_bx); return make_i64(i); }
    }
    if (_bx) ray_release(_bx);
    return ray_typed_null(-RAY_I64); /* 0Nl = not found */
}

/* ===== Find over ROWS ======================================================
 * k domain columns searched as ONE row key, m probe rows given as k columns (a 1-item column broadcasts).  Rows
 * meet cell by cell under Find's own compare law — the typed scan's for a single needle, the hashset's for many —
 * and a null is an ordinary key value (`0N~0N`), meeting only another null.  A boxed cell meets its partner under
 * the caller's `eq`, which owns what a nested value is, and hashes by its content (ray_item_hash) only where both
 * sides of its column are boxed (rows_typed).  Nothing is materialised per call. */

static inline int64_t row_idx(ray_t* col, int64_t j) { return ray_len(col) == 1 ? 0 : j; }

static inline int row_cell_null(ray_t* col, int64_t i) {
    if (col->type != RAY_LIST) return ray_vec_is_null(col, i);
    ray_t* e = ((ray_t**)ray_data(col))[i];
    return !e || atom_is_oob_null(e);
}

static int row_cell_eq(ray_t* d, int64_t i, ray_t* p, int64_t j, ray_cell_eq_t eq) {
    if (d->type == RAY_LIST || p->type == RAY_LIST) {
        int da = 0, pa = 0;
        ray_t* a = collection_elem(d, i, &da);
        ray_t* b = collection_elem(p, j, &pa);
        int r = a == b || (a && b && !RAY_IS_ERR(a) && !RAY_IS_ERR(b) && eq(a, b));
        if (da && a) ray_release(a);
        if (pa && b) ray_release(b);
        return r;
    }
    int dn = row_cell_null(d, i), pn = row_cell_null(p, j);
    if (dn || pn) return dn == pn;
    return hs_eq_rows(d, i, d->type, ray_data(d), p, j, p->type, ray_data(p));
}

static int rows_eq(ray_t* const* d, int64_t i, ray_t* const* p, int64_t j, int64_t k, ray_cell_eq_t eq) {
    for (int64_t t = 0; t < k; t++)
        if (!row_cell_eq(d[t], row_idx(d[t], i), p[t], row_idx(p[t], j), eq)) return 0;
    return 1;
}

/* Sym cells hash at their RUNTIME id so a file-domain column and its probe land in one bucket (join.c's law). */
static uint64_t row_hash(ray_t* const* c, int64_t k, int64_t j) {
    uint64_t h = 0;
    for (int64_t t = 0; t < k; t++) {
        ray_t* v = c[t];
        int64_t i = row_idx(v, j);
        uint64_t hc = row_cell_null(v, i)  ? ROW_NULL_HASH
                    : v->type == RAY_SYM   ? ray_hash_i64(sym_cell_runtime_id(v, i))
                    : v->type == RAY_LIST  ? ray_row_item_hash(((ray_t**)ray_data(v))[i])
                                           : hs_hash_row(v, i, v->type, ray_data(v));
        h = t ? ray_hash_combine(h, hc) : hc;
    }
    return h;
}

/* Candidates come from column 0's typed scan (the index for the first one); the other columns are checked in
 * place at each, so a miss costs one pass over one column.  A boxed column 0 walks `eq`.  *checks counts the
 * candidates examined — the scan's cost beyond the pass, which a low-cardinality column 0 makes proportional to n.
 * The row, -1 for none; a cell that cannot be read lands in *err (owned) with -1. */
static int64_t row_scan(ray_t* const* d, ray_t* const* p, int64_t k, int64_t j, int64_t start, int64_t* checks,
                        ray_cell_eq_t eq, ray_t** err) {
    ray_t* d0 = d[0];
    int64_t n = ray_len(d0), hit = -1;
    int alloc = 0;
    ray_t* cell = collection_elem(p[0], row_idx(p[0], j), &alloc);
    if (!cell || RAY_IS_ERR(cell)) { *err = cell ? cell : ray_error("oom", NULL); return -1; }
    for (int64_t i = start; i < n; i++) {
        if (d0->type == RAY_LIST) {
            ray_t** e = (ray_t**)ray_data(d0);
            while (i < n && !(e[i] ? eq(e[i], cell) : atom_is_oob_null(cell))) i++;
            if (i >= n) break;
        } else if ((i = i ? find_scan(d0, cell, i) : find_atom(d0, cell)) < 0) break;
        ++*checks;
        if (rows_eq(d + 1, i, p + 1, j, k - 1, eq)) { hit = i; break; }
    }
    if (alloc) ray_release(cell);
    return hit;
}

/* the slot of row i of cols in a hash of PROBE rows: its owner probe, or HS_EMPTY */
static uint64_t class_slot(const int64_t* slots, uint64_t mask, ray_t* const* probe, int64_t k, ray_t* const* cols,
                           int64_t i, ray_cell_eq_t eq) {
    uint64_t s = row_hash(cols, k, i) & mask;
    while (slots[s] != HS_EMPTY && !rows_eq(probe, slots[s], cols, i, k, eq)) s = (s + 1) & mask;
    return s;
}

int ray_item_has_enum(ray_t* e) { return item_has_enum(e, 0); }

int ray_items_have_enum(ray_t* c, int64_t from) {
    for (int64_t i = from; i < c->len; i++) if (item_has_enum(((ray_t**)ray_data(c))[i], 0)) return 1;
    return 0;
}

/* The precondition of hashing rows: each column typed on both sides, or boxed on both and free of enumerations (a
 * boxed cell hashes by content, a typed one by its lane, and the two would not meet). */
static int rows_typed(ray_t* const* dom, ray_t* const* probe, int64_t k) {
    for (int64_t t = 0; t < k; t++) {
        if (dom[t]->type == RAY_LIST && probe[t]->type == RAY_LIST) {
            if (ray_items_have_enum(dom[t], 0) || (probe[t] != dom[t] && ray_items_have_enum(probe[t], 0))) return 0;
        } else if (!ray_is_vec(dom[t]) || !ray_is_vec(probe[t])) return 0;
    }
    return 1;
}

/* rows_typed, answered once and only when a scan needs it: over a boxed column it is a pass of the domain */
static int rows_hashable(int* typed, ray_t* const* dom, ray_t* const* probe, int64_t k) {
    if (*typed < 0) *typed = rows_typed(dom, probe, k);
    return *typed;
}

/* A boxed column's answers by item OBJECT: one object is one content, so a list whose items are a few shared objects
 * (a dictionary's range indexed by a long vector) hashes each object once. */
#define ROW_MEMO 256
typedef struct { ray_t* p; int64_t r; } row_memo_t;
static inline row_memo_t* memo_at(row_memo_t* memo, ray_t* p) {
    return &memo[((uintptr_t)p >> 4) * UINT64_C(0x9E3779B97F4A7C15) >> 56];
}

/* The hashed Find of one boxed column d, probe rows j..m of p into out; true when one missed */
static bool find_boxed_hashed(ray_t* d, ray_t* p, int64_t* slots, uint64_t mask, int64_t j, int64_t m, int64_t* out,
                              ray_cell_eq_t eq) {
    ray_t* const* de = (ray_t* const*)ray_data(d);
    ray_t* const* pe = (ray_t* const*)ray_data(p);
    row_memo_t memo[ROW_MEMO] = {{0}};
    bool any_null = false;
    for (int64_t i = 0, n = ray_len(d); i < n; i++) {   /* the first of equal rows keeps its slot: Find's answer */
        row_memo_t* c = de[i] ? memo_at(memo, de[i]) : NULL;
        if (c && c->p == de[i]) continue;
        uint64_t s = class_slot(slots, mask, &d, 1, &d, i, eq);
        if (slots[s] == HS_EMPTY) slots[s] = i;
        if (c) *c = (row_memo_t){ de[i], slots[s] };
    }
    for (; j < m; j++) {
        ray_t* e = pe[row_idx(p, j)];
        row_memo_t* c = e ? memo_at(memo, e) : NULL;
        int64_t r = c && c->p == e ? c->r : slots[class_slot(slots, mask, &d, 1, &p, j, eq)];
        if (c) *c = (row_memo_t){ e, r };
        if (r == HS_EMPTY) { out[j] = NULL_I64; any_null = true; } else out[j] = r;
    }
    return any_null;
}

/* A few rows scan and many hash, at FIND_SCAN_NEEDLES as for a vector needle (a row's scan costs a needle's, the
 * row hash more than the column hashset, so the crossover only rises with k).  The scan also hands over to the
 * hash once its in-place checks exceed n — about a hash build's cost — which a low-cardinality column 0 reaches
 * within a few rows. */
ray_t* ray_find_rows_fn(ray_t* const* dom, ray_t* const* probe, int64_t k, int64_t m, ray_cell_eq_t eq) {
    int64_t n = ray_len(dom[0]), j = 0, checks = 0;
    int typed = m > FIND_SCAN_NEEDLES ? rows_typed(dom, probe, k) : -1;
    ray_t* result = ray_vec_new(RAY_I64, m > 0 ? m : 1);
    if (RAY_IS_ERR(result)) return result;
    result->len = m;
    int64_t* out = (int64_t*)ray_data(result);
    bool any_null = false;
    ray_t* err = NULL;
    if (typed != 1)
        for (; j < m && !(checks > n && rows_hashable(&typed, dom, probe, k)); j++) {
            int64_t r = row_scan(dom, probe, k, j, 0, &checks, eq, &err);
            if (err) { ray_release(result); return err; }
            if (r < 0) { out[j] = NULL_I64; any_null = true; } else out[j] = r;
        }
    if (j < m) {
        uint64_t mask;
        ray_t* block = row_slots(n, sizeof(int64_t), &mask);
        if (RAY_IS_ERR(block)) { ray_release(result); return block; }
        int64_t* slots = (int64_t*)ray_data(block);
        if (k == 1 && dom[0]->type == RAY_LIST && probe[0]->type == RAY_LIST)
            any_null |= find_boxed_hashed(dom[0], probe[0], slots, mask, j, m, out, eq);
        else {
            for (int64_t i = 0; i < n; i++) {             /* the first of equal rows keeps its slot: Find's answer */
                uint64_t s = class_slot(slots, mask, dom, k, dom, i, eq);
                if (slots[s] == HS_EMPTY) slots[s] = i;
            }
            for (; j < m; j++) {
                int64_t r = slots[class_slot(slots, mask, dom, k, probe, j, eq)];
                if (r == HS_EMPTY) { out[j] = NULL_I64; any_null = true; } else out[j] = r;
            }
        }
        ray_release(block);
    }
    if (any_null) result->attrs |= RAY_ATTR_HAS_NULLS;
    return result;
}

/* The equivalence classes bin over a table searches within: for each probe row every domain row equal to it on
 * the k columns, in row order, a LIST of m I64 vectors.  A few rows, or columns rows_typed refuses, walk the scan twice
 * (count, fill) under the same threshold and budget as above; the rest hash the PROBE rows and pass over the
 * domain once (count, fill), so m typed rows cost O(n + m).  Equal probe rows among the hashed share one class. */
ray_t* ray_find_rows_class_fn(ray_t* const* dom, ray_t* const* probe, int64_t k, int64_t m, ray_cell_eq_t eq) {
    int64_t n = ray_len(dom[0]), j = 0, checks = 0;
    int typed = m > FIND_SCAN_NEEDLES ? rows_typed(dom, probe, k) : -1;
    ray_t* out = ray_list_new(m > 0 ? m : 1);
    if (RAY_IS_ERR(out)) return out;
    ray_t* err = NULL;
    if (typed != 1)
        for (; j < m && !(checks > n && rows_hashable(&typed, dom, probe, k)); j++) {
            int64_t cn = 0, t = 0;
            for (int64_t r = row_scan(dom, probe, k, j, 0, &checks, eq, &err); r >= 0; r = row_scan(dom, probe, k, j, r + 1, &checks, eq, &err)) cn++;
            ray_t* c = err ? err : ray_vec_new(RAY_I64, cn > 0 ? cn : 1);
            if (RAY_IS_ERR(c)) { ray_release(out); return c; }
            c->len = cn;
            int64_t* cd = (int64_t*)ray_data(c);
            for (int64_t r = row_scan(dom, probe, k, j, 0, &checks, eq, &err); r >= 0; r = row_scan(dom, probe, k, j, r + 1, &checks, eq, &err)) cd[t++] = r;
            if (err) { ray_release(c); ray_release(out); return err; }
            out = ray_list_append(out, c);
            ray_release(c);
            if (RAY_IS_ERR(out)) return out;
        }
    if (j == m) return out;
    uint64_t mask;
    ray_t* sb = row_slots(m - j, sizeof(int64_t), &mask);
    ray_t* cb = RAY_IS_ERR(sb) ? sb : ray_alloc((size_t)m * sizeof(int64_t));
    if (!cb || RAY_IS_ERR(cb)) {
        ray_t* e = cb ? cb : ray_error("oom", NULL);
        if (sb != e) ray_release(sb);
        ray_release(out);
        return e;
    }
    int64_t* slots = (int64_t*)ray_data(sb);
    int64_t* cnt = (int64_t*)ray_data(cb);
    for (int64_t i = j; i < m; i++) {                     /* the first of equal probe rows owns the class */
        uint64_t s = class_slot(slots, mask, probe, k, probe, i, eq);
        if (slots[s] == HS_EMPTY) slots[s] = i;
        cnt[i] = 0;
    }
    for (int64_t i = 0; i < n; i++) { int64_t c = slots[class_slot(slots, mask, probe, k, dom, i, eq)]; if (c != HS_EMPTY) cnt[c]++; }
    for (int64_t i = j; i < m && !RAY_IS_ERR(out); i++) {
        int64_t c = slots[class_slot(slots, mask, probe, k, probe, i, eq)];
        ray_t* v = c == i ? ray_vec_new(RAY_I64, cnt[i] > 0 ? cnt[i] : 1) : ((ray_t**)ray_data(out))[c];
        if (RAY_IS_ERR(v)) { ray_release(out); out = v; break; }
        if (c == i) v->len = cnt[i];
        out = ray_list_append(out, v);
        if (c == i) ray_release(v);
        cnt[i] = 0;
    }
    if (!RAY_IS_ERR(out)) {
        ray_t** cls = (ray_t**)ray_data(out);
        for (int64_t i = 0; i < n; i++) {
            int64_t c = slots[class_slot(slots, mask, probe, k, dom, i, eq)];
            if (c != HS_EMPTY) ((int64_t*)ray_data(cls[c]))[cnt[c]++] = i;
        }
    }
    ray_release(sb);
    ray_release(cb);
    return out;
}

/* (til n) — generate integer sequence [0, 1, ..., n-1] */
static void til_fill(void* ctx, uint32_t worker_id, int64_t start, int64_t end) {
    (void)worker_id;
    int64_t* out = (int64_t*)ctx;
    for (int64_t i = start; i < end; i++)
        out[i] = i;
}

ray_t* ray_til_fn(ray_t* x) {
    if (!ray_is_atom(x) || x->type != -RAY_I64) return ray_error("type", "til: argument must be an i64 atom, got %s", ray_type_name(x->type));
    int64_t n = x->i64;
    if (n < 0) return ray_error("domain", "til: count must be non-negative, got %lld", (long long)n);
    if (n == 0) return ray_vec_new(RAY_I64, 0);

    ray_t* vec = ray_vec_new(RAY_I64, n);
    if (!vec || RAY_IS_ERR(vec)) return vec;
    vec->len = n;
    int64_t* out = (int64_t*)ray_data(vec);
    ray_pool_dispatch(ray_pool_get(), til_fill, out, n);
    return vec;
}

/* Shared eager kernel — called by the OP_REVERSE executor and ray_reverse_fn. */
ray_t* reverse_vec_eager(ray_t* x) {
    if (x->len <= 1) { ray_retain(x); return x; }
    return ray_gather_by_idx(x, NULL, x->len);
}

/* (reverse vec) — reverse a vector */
ray_t* ray_reverse_fn(ray_t* x) {
    if (!x || RAY_IS_ERR(x)) return x;

    /* Extend an existing lazy chain. */
    if (ray_is_lazy(x)) return ray_lazy_append(x, OP_REVERSE);

    if (ray_is_atom(x)) { ray_retain(x); return x; }

    if (ray_is_vec(x)) return reverse_vec_eager(x);

    /* Boxed list path — eager (DAG cannot yet express list reversal) */
    ray_t* _bx = NULL;
    x = unbox_vec_arg(x, &_bx);
    if (RAY_IS_ERR(x)) return x;
    if (!is_list(x)) { if (_bx) ray_release(_bx); return ray_error("type", "reverse: argument must be a list, got %s", ray_type_name(x->type)); }
    ray_t* result = ray_gather_by_idx(x, NULL, ray_len(x));
    if (_bx) ray_release(_bx);
    return result;
}

/* ══════════════════════════════════════════
 * Binary search
 * ══════════════════════════════════════════ */

/* (rand n max) → vector of n random i64 in [0, max), drawn unbiased from the ONE
 * rng owner (core/rand.h).  A raw `% max` skewed the low residues and, on a
 * 15-bit CRT, could not reach past 32767 at all (peachq 2026-08-10). */
ray_t* ray_rand_fn(ray_t* a, ray_t* b) {
    if (!ray_is_atom(a) || !ray_is_atom(b)) return ray_error("type", "rand: count and max must be atoms, got %s and %s", ray_type_name(a->type), ray_type_name(b->type));
    int64_t n, mx;
    if (a->type == -RAY_I64) n = a->i64;
    else if (a->type == -RAY_I32) n = a->i32;
    else return ray_error("type", "rand: count must be an integer, got %s", ray_type_name(a->type));
    if (b->type == -RAY_I64) mx = b->i64;
    else if (b->type == -RAY_I32) mx = b->i32;
    else return ray_error("type", "rand: max must be an integer, got %s", ray_type_name(b->type));
    if (n < 0) return ray_error("domain", "rand: count must be non-negative, got %lld", (long long)n);
    if (mx <= 0) return ray_error("domain", "rand: max must be positive, got %lld", (long long)mx);
    if (n == 0) return ray_vec_new(RAY_I64, 0);
    ray_t* vec = ray_vec_new(RAY_I64, n);
    if (RAY_IS_ERR(vec)) return vec;
    int64_t* d = (int64_t*)ray_data(vec);
    for (int64_t at = 0; at < n; at += 1 << 20) {   /* a poll per chunk keeps the draw loop branch-free */
        if (ray_interrupted()) { ray_release(vec); return ray_error("stop", "interrupted"); }
        int64_t end = n - at < 1 << 20 ? n : at + (1 << 20);
        for (int64_t i = at; i < end; i++) d[i] = (int64_t)ray_rand_below((uint64_t)mx);
    }
    vec->len = n;
    return vec;
}

/* (bin sorted-vec val) → rightmost index where sorted[i] <= val, -1 if none */
ray_t* ray_bin_fn(ray_t* sorted, ray_t* val) {
    if (!ray_is_vec(sorted) || sorted->type != RAY_I64)
        return ray_error("type", "bin: sorted arg must be an i64 vector, got %s", ray_type_name(sorted->type));
    int64_t* d = (int64_t*)ray_data(sorted);
    int64_t n = sorted->len;

    if (ray_is_atom(val) && (val->type == -RAY_I64 || val->type == -RAY_I32)) {
        int64_t v = val->i64;
        int64_t lo = 0, hi = n - 1, result = -1;
        while (lo <= hi) {
            int64_t mid = lo + (hi - lo) / 2;
            if (d[mid] <= v) { result = mid; lo = mid + 1; }
            else hi = mid - 1;
        }
        return ray_i64(result);
    }
    if (ray_is_vec(val) && val->type == RAY_I64) {
        int64_t* vals = (int64_t*)ray_data(val);
        int64_t vn = val->len;
        ray_t* rvec = ray_vec_new(RAY_I64, vn);
        if (RAY_IS_ERR(rvec)) return rvec;
        int64_t* out = (int64_t*)ray_data(rvec);
        for (int64_t i = 0; i < vn; i++) {
            int64_t v = vals[i];
            int64_t lo = 0, hi = n - 1, r = -1;
            while (lo <= hi) {
                int64_t mid = lo + (hi - lo) / 2;
                if (d[mid] <= v) { r = mid; lo = mid + 1; }
                else hi = mid - 1;
            }
            out[i] = r;
        }
        rvec->len = vn;
        return rvec;
    }
    return ray_error("type", "bin: val must be an i64 atom or vector, got %s", ray_type_name(val->type));
}

/* (binr sorted-vec val) → leftmost index where sorted[i] >= val */
ray_t* ray_binr_fn(ray_t* sorted, ray_t* val) {
    if (!ray_is_vec(sorted) || sorted->type != RAY_I64)
        return ray_error("type", "binr: sorted arg must be an i64 vector, got %s", ray_type_name(sorted->type));
    int64_t* d = (int64_t*)ray_data(sorted);
    int64_t n = sorted->len;

    if (ray_is_atom(val) && (val->type == -RAY_I64 || val->type == -RAY_I32)) {
        int64_t v = val->i64;
        int64_t lo = 0, hi = n - 1, result = n;
        while (lo <= hi) {
            int64_t mid = lo + (hi - lo) / 2;
            if (d[mid] >= v) { result = mid; hi = mid - 1; }
            else lo = mid + 1;
        }
        return ray_i64(result >= n ? n - 1 : result);
    }
    if (ray_is_vec(val) && val->type == RAY_I64) {
        int64_t* vals = (int64_t*)ray_data(val);
        int64_t vn = val->len;
        ray_t* rvec = ray_vec_new(RAY_I64, vn);
        if (RAY_IS_ERR(rvec)) return rvec;
        int64_t* out = (int64_t*)ray_data(rvec);
        for (int64_t i = 0; i < vn; i++) {
            int64_t v = vals[i];
            int64_t lo = 0, hi = n - 1, r = n;
            while (lo <= hi) {
                int64_t mid = lo + (hi - lo) / 2;
                if (d[mid] >= v) { r = mid; hi = mid - 1; }
                else lo = mid + 1;
            }
            out[i] = r >= n ? n - 1 : r;
        }
        rvec->len = vn;
        return rvec;
    }
    return ray_error("type", "binr: val must be an i64 atom or vector, got %s", ray_type_name(val->type));
}

/* ══════════════════════════════════════════
 * Map variants
 * ══════════════════════════════════════════ */

/* (map-left fn fixed vec) → apply fn(fixed, elem) for each elem in vec */
/* Helper for map-left/map-right: iterate over vec calling fn with two args */
static ray_t* map_iterate(ray_t* fn, ray_t* fixed, ray_t* vec, int fixed_is_left) {
    /* If both are scalars, just call once */
    if (!ray_is_vec(vec) && vec->type != RAY_LIST) {
        if (fixed_is_left)
            return call_fn2(fn, fixed, vec);
        else
            return call_fn2(fn, vec, fixed);
    }

    int64_t vn = vec->len;
    ray_t* stack_results[4096];
    ray_t** results = stack_results;
    if (vn > 4096) {
        results = (ray_t**)ray_sys_alloc((size_t)vn * sizeof(ray_t*));
        if (!results) return ray_error("oom", NULL);
    }

    for (int64_t i = 0; i < vn; i++) {
        int alloc = 0;
        ray_t* elem = collection_elem(vec, i, &alloc);
        if (fixed_is_left)
            results[i] = call_fn2(fn, fixed, elem);
        else
            results[i] = call_fn2(fn, elem, fixed);
        if (alloc) ray_release(elem);
        if (RAY_IS_ERR(results[i])) {
            ray_t* err = results[i];
            for (int64_t j = 0; j < i; j++) ray_release(results[j]);
            if (results != stack_results) ray_sys_free(results);
            return err;
        }
    }
    ray_t* out = ray_enlist_fn(results, vn);
    for (int64_t i = 0; i < vn; i++) ray_release(results[i]);
    if (results != stack_results) ray_sys_free(results);
    return out;
}

/* (map-left fn left right): iterate the LEFT operand, pairing each element with
 * the whole RIGHT → fn(left_i, right).
 * (map-right fn left right): iterate the RIGHT operand, pairing the whole LEFT
 * with each element → fn(left, right_i).
 *
 * The iterated side is fixed by the operator, not auto-detected. When that side
 * is an atom there is nothing to iterate, so fn is applied once to (left,right);
 * for an atomic fn that single call is exactly its broadcast over the other
 * operand, so map-left/map-right agree with plain atomic application there.
 * Every call goes through call_fn2, which routes atomic builtins through the
 * broadcasting engine (so a held vector conforms element-wise) and hands
 * lambdas their arguments whole. */
ray_t* ray_map_left_fn(ray_t** args, int64_t n) {
    if (n != 3) return ray_error("domain", "map-left: requires exactly 3 args (fn, left, right), got %lld", (long long)n);
    /* iterate left (vec), hold right (fixed) → fn(left_i, right) */
    return map_iterate(args[0], args[2], args[1], 0);
}

ray_t* ray_map_right_fn(ray_t** args, int64_t n) {
    if (n != 3) return ray_error("domain", "map-right: requires exactly 3 args (fn, left, right), got %lld", (long long)n);
    /* iterate right (vec), hold left (fixed) → fn(left, right_i) */
    return map_iterate(args[0], args[1], args[2], 1);
}

/* ══════════════════════════════════════════
 * Fold/scan variants
 * ══════════════════════════════════════════ */

/* (fold-left fn init coll) — left fold with explicit initial value */
ray_t* ray_fold_left_fn(ray_t** args, int64_t n) {
    /* Same as (fold fn init coll) — fold already goes left-to-right */
    return ray_fold_fn(args, n);
}

/* (fold-right fn init coll) — right fold */
ray_t* ray_fold_right_fn(ray_t** args, int64_t n) {
    if (n < 2) return ray_error("domain", "fold-right: requires at least 2 args (fn and vec), got %lld", (long long)n);
    for (int64_t i = 0; i < n; i++)
        if (ray_is_lazy(args[i])) args[i] = ray_lazy_materialize(args[i]);

    ray_t* fn = args[0];
    ray_t* _bx = NULL;
    ray_t* acc;
    ray_t* vec;

    if (n == 2) {
        /* (fold-right fn vec) — use last element as initial value */
        vec = unbox_vec_arg(args[1], &_bx);
        if (RAY_IS_ERR(vec)) return vec;
        if (!is_list(vec)) { if (_bx) ray_release(_bx); return ray_error("type", "fold-right: vec arg must be a list, got %s", ray_type_name(vec->type)); }
        int64_t len = ray_len(vec);
        if (len == 0) { if (_bx) ray_release(_bx); return ray_error("domain", "fold-right: empty list has no initial value, got %lld", (long long)len); }
        ray_t** elems = (ray_t**)ray_data(vec);
        ray_retain(elems[len - 1]);
        acc = elems[len - 1];
        for (int64_t i = len - 2; i >= 0; i--) {
            ray_t* next = call_fn2(fn, elems[i], acc);
            ray_release(acc);
            if (RAY_IS_ERR(next)) { if (_bx) ray_release(_bx); return next; }
            acc = next;
        }
        if (_bx) ray_release(_bx);
        return acc;
    }

    /* (fold-right fn init coll) */
    ray_retain(args[1]);
    acc = args[1];
    vec = unbox_vec_arg(args[2], &_bx);
    if (RAY_IS_ERR(vec)) { ray_release(acc); return vec; }
    if (!is_list(vec)) { ray_release(acc); if (_bx) ray_release(_bx); return ray_error("type", "fold-right: vec arg must be a list, got %s", ray_type_name(vec->type)); }
    int64_t len = ray_len(vec);
    ray_t** elems = (ray_t**)ray_data(vec);
    for (int64_t i = len - 1; i >= 0; i--) {
        ray_t* next = call_fn2(fn, elems[i], acc);
        ray_release(acc);
        if (RAY_IS_ERR(next)) { if (_bx) ray_release(_bx); return next; }
        acc = next;
    }
    if (_bx) ray_release(_bx);
    return acc;
}

/* (scan-left fn vec) — running left fold (same as scan) */
ray_t* ray_scan_left_fn(ray_t** args, int64_t n) {
    return ray_scan_fn(args, n);
}

/* (scan-right fn vec) — running right fold, returns vector of partial results */
ray_t* ray_scan_right_fn(ray_t** args, int64_t n) {
    if (n < 2) return ray_error("domain", "scan-right: requires at least 2 args (fn and vec), got %lld", (long long)n);
    for (int64_t i = 0; i < n; i++)
        if (ray_is_lazy(args[i])) args[i] = ray_lazy_materialize(args[i]);

    ray_t* fn = args[0];
    ray_t* _bx = NULL;
    ray_t* vec = unbox_vec_arg(args[1], &_bx);
    if (RAY_IS_ERR(vec)) return vec;
    if (!is_list(vec)) { if (_bx) ray_release(_bx); return ray_error("type", "scan-right: vec arg must be a list, got %s", ray_type_name(vec->type)); }
    int64_t len = ray_len(vec);
    if (len == 0) {
        if (_bx) ray_release(_bx);
        ray_t* result = ray_alloc(0);
        if (!result) return ray_error("oom", NULL);
        result->type = RAY_LIST;
        result->len = 0;
        return result;
    }

    ray_t* result = ray_alloc(len * sizeof(ray_t*));
    if (!result) { if (_bx) ray_release(_bx); return ray_error("oom", NULL); }
    result->type = RAY_LIST;
    result->len = len;
    ray_t** out = (ray_t**)ray_data(result);
    ray_t** elems = (ray_t**)ray_data(vec);

    ray_retain(elems[len - 1]);
    out[len - 1] = elems[len - 1];
    for (int64_t i = len - 2; i >= 0; i--) {
        out[i] = call_fn2(fn, elems[i], out[i + 1]);
        if (RAY_IS_ERR(out[i])) {
            for (int64_t j = i + 1; j < len; j++) ray_release(out[j]);
            result->len = 0; ray_release(result); if (_bx) ray_release(_bx);
            return out[i];
        }
    }
    if (_bx) ray_release(_bx);
    return result;
}
