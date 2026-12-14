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

#include "idxop.h"
#include "ops/internal.h"
#include "mem/heap.h"
#include "mem/cow.h"
#include "vec/vec.h"
#include "table/table.h"
#include "table/sym.h"
#include "table/domain.h"
#include "lang/eval.h"
#include "lang/internal.h"   /* ray_row_item_hash, ray_item_has_enum, ray_items_have_enum: a general list's item as a key */
#include "ops/ops.h"
#include "ops/rowsel.h"
#include <math.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

/* ── Routing observability counters (diagnostic, unsynchronized) ── */
uint64_t ray_idx_consults[IDX_SITE__N];
uint64_t ray_idx_hits[IDX_SITE__N];

static void idx_stats_dump(void) {
    static const char* names[IDX_SITE__N] = {
        "filter-zone", "filter-bloom", "filter-hash", "filter-range",
        "in", "find", "sort", "distinct", "asof",
    };
    for (int i = 0; i < IDX_SITE__N; i++)
        if (ray_idx_consults[i] || ray_idx_hits[i])
            fprintf(stderr, "idx_route %-12s consults=%llu hits=%llu\n",
                    names[i],
                    (unsigned long long)ray_idx_consults[i],
                    (unsigned long long)ray_idx_hits[i]);
}

void ray_idx_stats_init(void) {
    if (getenv("RAY_IDX_STATS")) atexit(idx_stats_dump);
}

/* Width of one element of a numeric vector type, or 0 if unsupported. */
static int numeric_elem_size(int8_t t) {
    switch (t) {
    case RAY_BOOL: RAY_BYTE_CASES:                    return 1;
    case RAY_I16:                                     return 2;
    case RAY_I32: case RAY_DATE: case RAY_TIME: case RAY_F32:
    case RAY_MONTH: case RAY_MINUTE: case RAY_SECOND:          return 4;
    case RAY_I64: case RAY_TIMESTAMP: case RAY_F64:
    case RAY_TIMESPAN: case RAY_DATETIME: case RAY_ENUM:       return 8;
    default:                                          return 0;
    }
}

/* 64-bit avalanche mix (splittable hash from Stafford / xxhash). */
static inline uint64_t mix64(uint64_t x) {
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebULL;
    x ^= x >> 31;
    return x;
}

/* The hash index's key width: a numeric lane's, or a guid's 16 bytes. Readers that decode a key as one integer or
 * float keep to numeric_elem_size, which a guid never passes. */
static int hash_elem_size(int8_t t) {
    return t == RAY_GUID ? 16 : numeric_elem_size(t);
}

/* Read row i of a numeric vector as a 64-bit hash-input word — THE one representation law, on the build side and
 * the probe side alike, so the index's equality is the scan's: -0.0 / +0.0 collapse, a NaN routes per-row (its own
 * bucket, which is why a NaN needle never probes).  A guid's word folds all 128 bits, so equal words are only a
 * candidate there: key_match confirms on the bytes. */
static uint64_t numeric_key_word(const uint8_t* base, int8_t type, int64_t i) {
    if (type == RAY_GUID) {
        uint64_t hi, lo;
        memcpy(&hi, base + i * 16, 8);
        memcpy(&lo, base + i * 16 + 8, 8);
        return hi ^ mix64(lo);
    }
    int es = numeric_elem_size(type);
    if (float_family(type)) {
        double v;
        if (es == 4) { float t; memcpy(&t, base + i*4, 4); v = (double)t; }
        else         {           memcpy(&v, base + i*8, 8);                }
        v = clear_neg_zero(v);
        if (v != v) {                   /* NaN: per-row bucket via row hash */
            return (uint64_t)i * 0x9E3779B97F4A7C15ULL;
        }
        uint64_t bits;
        memcpy(&bits, &v, 8);
        return bits;
    }
    int64_t k = 0;
    switch (es) {
    case 1: k = (int64_t)base[i]; break;
    case 2: { int16_t t; memcpy(&t, base + i*2, 2); k = (int64_t)t; break; }
    case 4: { int32_t t; memcpy(&t, base + i*4, 4); k = (int64_t)t; break; }
    case 8: { int64_t t; memcpy(&t, base + i*8, 8); k =          t; break; }
    }
    return (uint64_t)k;
}

/* A guid key's bytes beside its word (NULL for any other type, whose word is the whole key). */
static inline const uint8_t* guid_at(const uint8_t* base, int8_t t, int64_t i) {
    return t == RAY_GUID ? base + i * 16 : NULL;
}

static inline bool same_guid(const uint8_t* base, int8_t t, int64_t r, const uint8_t* g) {
    return t != RAY_GUID || memcmp(base + r * 16, g, 16) == 0;
}

/* Row r holds the key whose word is kw and, for a guid, whose bytes are g. */
static inline bool key_match(const uint8_t* base, int8_t t, int64_t r, uint64_t kw, const uint8_t* g) {
    return numeric_key_word(base, t, r) == kw && same_guid(base, t, r, g);
}

/* A row as the hash keys it: a lane's word, or a general list item's rows hash; a typed null has no key. */
static inline bool row_keyless(const ray_t* v, int64_t i) {
    return v->type != RAY_LIST && ray_vec_is_null((ray_t*)v, i);
}

static inline uint64_t row_key_word(const ray_t* v, const uint8_t* base, int64_t i) {
    return v->type == RAY_LIST ? ray_row_item_hash(((ray_t* const*)base)[i]) : numeric_key_word(base, v->type, i);
}

/* Two items of an ITEMS parent are one key: the same object, or equal under the builder's eq (a hole only meets a
 * hole). */
static inline bool items_same(const ray_index_t* ix, ray_t* a, ray_t* b) {
    return a == b || (a && b && ix->u.hash.eq(a, b));
}

/* Row r holds row i's key, whose word is kw. */
static inline bool rows_match(const ray_index_t* ix, const ray_t* v, const uint8_t* base, int64_t r, int64_t i,
                              uint64_t kw) {
    if (v->type != RAY_LIST) return key_match(base, v->type, r, kw, guid_at(base, v->type, i));
    return items_same(ix, ((ray_t* const*)base)[r], ((ray_t* const*)base)[i]);
}

static bool vec_has_null(const ray_t* v) {
    if (!(v->attrs & RAY_ATTR_HAS_NULLS)) return false;   /* clear => none anywhere */
    for (int64_t i = 0; i < v->len; i++)
        if (ray_vec_is_null((ray_t*)v, i)) return true;
    return false;
}

/* Returns true iff numeric or guid vector v is non-descending under the total order in
 * basics/comparison.md:186-204 — nulls compare EQUAL to each other and BELOW
 * every value, so a leading run of nulls is sorted.  The integer sentinels are
 * their type's minimum (NULL_I16/I32/I64 = INT*_MIN, and every temporal lane
 * reuses one by width), so those scans need no null arm; the float lanes do,
 * because every comparison against NaN is false; the guid null is all zero bytes, first under memcmp.
 * Callers turn false into a verify error; any other type answers false. */
static bool vec_is_ascending(const ray_t* v) {
    int64_t n = v->len;
    if (n < 2) return true;
    const uint8_t* b = (const uint8_t*)ray_data((ray_t*)v);
    switch (v->type) {
    case RAY_BOOL: RAY_BYTE_CASES: {
        const uint8_t* p = b;
        for (int64_t i = 1; i < n; i++) if (p[i] < p[i-1]) return false;
        return true;
    }
    case RAY_I16: {
        const int16_t* p = (const int16_t*)b;
        for (int64_t i = 1; i < n; i++) if (p[i] < p[i-1]) return false;
        return true;
    }
    case RAY_I32: case RAY_DATE: case RAY_TIME:    /* 4-byte int32 lanes */
    case RAY_MONTH: case RAY_MINUTE: case RAY_SECOND: {
        const int32_t* p = (const int32_t*)b;
        for (int64_t i = 1; i < n; i++) if (p[i] < p[i-1]) return false;
        return true;
    }
    case RAY_I64: case RAY_TIMESTAMP: case RAY_TIMESPAN: {
        const int64_t* p = (const int64_t*)b;
        for (int64_t i = 1; i < n; i++) if (p[i] < p[i-1]) return false;
        return true;
    }
    case RAY_F32: {
        const float* p = (const float*)b;
        for (int64_t i = 1; i < n; i++) {
            if (p[i-1] != p[i-1]) continue;                 /* null <= anything */
            if (p[i] != p[i] || p[i] < p[i-1]) return false;
        }
        return true;
    }
    case RAY_F64: case RAY_DATETIME: {
        const double* p = (const double*)b;
        for (int64_t i = 1; i < n; i++) {
            if (p[i-1] != p[i-1]) continue;
            if (p[i] != p[i] || p[i] < p[i-1]) return false;
        }
        return true;
    }
    case RAY_GUID:
        for (int64_t i = 1; i < n; i++) if (memcmp(b + (i - 1) * 16, b + i * 16, 16) > 0) return false;
        return true;
    default: return false;
    }
}

/* Smallest power of two >= n, clamped to >= 1. */
static uint64_t next_pow2(uint64_t n) {
    if (n <= 1) return 1;
    uint64_t p = 1;
    while (p < n) p <<= 1;
    return p;
}

static ray_t* i64_zeroed(int64_t n) {
    ray_t* v = ray_vec_new(RAY_I64, n > 0 ? n : 1);
    if (!v || RAY_IS_ERR(v)) return v;
    v->len = n;
    if (n > 0) memset(ray_data(v), 0, (size_t)n * sizeof(int64_t));
    return v;
}

/* One more row on an index child; ray_vec_append's own doubling keeps a run of appends amortised O(1). */
static int i64_push(ray_t** pv, int64_t x) {
    ray_t* nv = ray_vec_append(*pv, &x);
    if (!nv || RAY_IS_ERR(nv)) { if (nv) ray_error_free(nv); return 0; }
    *pv = nv;
    return 1;
}

/* A child still shared with the block this one was cloned from is copied before the first write. */
static int own_child(ray_t** pc) {
    ray_t* c = ray_cow(*pc);
    if (!c || RAY_IS_ERR(c)) { if (c) ray_error_free(c); return 0; }
    *pc = c;
    return 1;
}

/* True iff all non-null rows are distinct.  Open-addressing probe over a
 * power-of-two table sized ~2x the row count.  v1: numeric vectors only.
 * Returns false on OOM so the caller raises a verify error (conservative). */
static bool vec_all_distinct(const ray_t* v) {
    int64_t n = v->len;
    if (n < 2) return true;
    uint64_t cap = next_pow2((uint64_t)n * 2 + 1);
    if (cap < 16) cap = 16;
    uint64_t mask = cap - 1;
    /* Transient scratch table, deliberately off-heap (freed before return);
     * it is never an owned ray_t, unlike the persistent hash-index table. */
    int64_t* slot = (int64_t*)ray_calloc_raw((size_t)((size_t)cap) * (sizeof(int64_t))); /* 0 = empty; store i+1 */
    if (!slot) return false;
    const uint8_t* base = (const uint8_t*)ray_data((ray_t*)v);
    bool ok = true;
    for (int64_t i = 0; i < n && ok; i++) {
        if (ray_vec_is_null((ray_t*)v, i)) continue;
        uint64_t hi = numeric_key_word(base, v->type, i);
        uint64_t h = mix64(hi) & mask;
        for (;;) {
            int64_t cur = slot[h];
            if (cur == 0) { slot[h] = i + 1; break; }
            if (numeric_key_word(base, v->type, cur - 1) == hi) { ok = false; break; } /* dup */
            h = (h + 1) & mask;
        }
    }
    ray_free_raw(slot);
    return ok;
}

/* every NaN reads as one word, where numeric_key_word gives each its own bucket */
static uint64_t parted_key_word(const uint8_t* base, int8_t type, int64_t i) {
    uint64_t w = numeric_key_word(base, type, i);
    if (!float_family(type)) return w;
    double d;
    if (numeric_elem_size(type) == 4) { float t; memcpy(&t, base + i*4, 4); d = (double)t; }
    else                              { memcpy(&d, base + i*8, 8); }
    return d != d ? 0x7FF8000000000000ULL : w;
}

/* True iff every distinct value forms EXACTLY ONE contiguous run — the kdb `p#`
 * layout requirement.  Blocks may appear in ANY order (unlike `s#`, which needs
 * global ascending order); the sole failure is a distinct value re-appearing in
 * a later, separate run (e.g. `3 3 1 2 2 1` — value 1 in two runs).  Detection:
 * hash-set the value at each run boundary; a boundary value already in the set
 * means the value's blocks are not contiguous -> reject (maps to `'u-fail`).
 * A null is a value like any other (ref/set-attribute.md:25).  Numeric and guid
 * vectors only (caller guarantees hash_elem_size>0).  Returns false on OOM. */
static bool vec_is_parted_contiguous(const ray_t* v) {
    int64_t n = v->len;
    if (n < 2) return true;
    const uint8_t* base = (const uint8_t*)ray_data((ray_t*)v);
    uint64_t cap = next_pow2((uint64_t)n * 2 + 1);
    if (cap < 16) cap = 16;
    uint64_t mask = cap - 1;
    /* Transient scratch (freed before return); 0 = empty, store run-start i+1. */
    int64_t* slot = (int64_t*)ray_calloc_raw((size_t)cap * sizeof(int64_t));
    if (!slot) return false;
    bool ok = true;
    for (int64_t i = 0; i < n && ok; i++) {
        uint64_t hi = parted_key_word(base, v->type, i);
        const uint8_t* g = guid_at(base, v->type, i);
        if (i > 0 && parted_key_word(base, v->type, i - 1) == hi && same_guid(base, v->type, i - 1, g))
            continue;                       /* same run — not a boundary */
        uint64_t h = mix64(hi) & mask;      /* run boundary: value must be new */
        for (;;) {
            int64_t cur = slot[h];
            if (cur == 0) { slot[h] = i + 1; break; }
            if (parted_key_word(base, v->type, cur - 1) == hi && same_guid(base, v->type, cur - 1, g)) {
                ok = false;
                break;
            }
            h = (h + 1) & mask;
        }
    }
    ray_free_raw(slot);
    return ok;
}

/* --------------------------------------------------------------------------
 * Index ray_t allocation / destruction helpers
 *
 * The block layout: 32-byte ray_t header + ray_index_t payload in data[].
 * type = RAY_INDEX, attrs = 0 (the index itself is never sliced or aliased),
 * len = sizeof(ray_index_t) (so callers can sanity-check the payload size).
 * -------------------------------------------------------------------------- */

static ray_t* ray_index_alloc(ray_idx_kind_t kind, int8_t parent_type, int64_t parent_len) {
    ray_t* idx = ray_alloc(sizeof(ray_index_t));
    if (!idx || RAY_IS_ERR(idx)) return idx;
    idx->type  = RAY_INDEX;
    idx->attrs = 0;
    idx->len   = (int64_t)sizeof(ray_index_t);
    memset(idx->data, 0, sizeof(ray_index_t));
    ray_index_t* ix = ray_index_payload(idx);
    ix->kind         = (uint8_t)kind;
    ix->parent_type  = parent_type;
    ix->built_for_len = parent_len;
    return idx;
}

/* --------------------------------------------------------------------------
 * Saved-aux retain / release
 *
 * The 16 byte snapshot preserves the parent's original aux-union bytes
 * across attach/detach.  Numeric parents leave nothing owned in it (bytes
 * 8-15 are at most an int64 link_target).  A RAY_SYM parent's bytes 8-15
 * are its domain pointer, and the parent's own free path stops at the
 * HAS_INDEX branch (heap.c) without releasing it — so while attached the
 * domain ref lives HERE: attach transfers it into the snapshot without a
 * retain, a sole-owner detach moves it back by zeroing the snapshot, and a
 * shared detach / block clone takes one more ref for the second holder.
 * The runtime singleton is immortal, so both are no-ops for it. */

static struct ray_sym_domain_s* saved_sym_domain(const ray_index_t* ix) {
    struct ray_sym_domain_s* d = NULL;
    if (ix->parent_type == RAY_SYM) memcpy(&d, ix->saved_aux + 8, sizeof d);
    return d;
}

void ray_index_release_saved(ray_index_t* ix) {
    struct ray_sym_domain_s* d = saved_sym_domain(ix);
    if (d) ray_sym_domain_release(d);
}

void ray_index_retain_saved(ray_index_t* ix) {
    struct ray_sym_domain_s* d = saved_sym_domain(ix);
    if (d) ray_sym_domain_retain(d);
}

/* --------------------------------------------------------------------------
 * Per-kind payload retain / release
 * -------------------------------------------------------------------------- */

void ray_index_release_payload(ray_index_t* ix) {
    switch ((ray_idx_kind_t)ix->kind) {
    case RAY_IDX_HASH: case RAY_IDX_ITEMS:
        if (ix->u.hash.table && !RAY_IS_ERR(ix->u.hash.table))
            ray_release(ix->u.hash.table);
        if (ix->u.hash.chain && !RAY_IS_ERR(ix->u.hash.chain))
            ray_release(ix->u.hash.chain);
        if (ix->u.hash.first && !RAY_IS_ERR(ix->u.hash.first))
            ray_release(ix->u.hash.first);
        ix->u.hash.table = ix->u.hash.chain = ix->u.hash.first = NULL;
        break;
    case RAY_IDX_SORT:
        if (ix->u.sort.perm && !RAY_IS_ERR(ix->u.sort.perm))
            ray_release(ix->u.sort.perm);
        ix->u.sort.perm = NULL;
        break;
    case RAY_IDX_BLOOM:
        if (ix->u.bloom.bits && !RAY_IS_ERR(ix->u.bloom.bits))
            ray_release(ix->u.bloom.bits);
        ix->u.bloom.bits = NULL;
        break;
    case RAY_IDX_CHUNK_ZONE:
        if (ix->u.chunk_zone.mins && !RAY_IS_ERR(ix->u.chunk_zone.mins))
            ray_release(ix->u.chunk_zone.mins);
        if (ix->u.chunk_zone.maxs && !RAY_IS_ERR(ix->u.chunk_zone.maxs))
            ray_release(ix->u.chunk_zone.maxs);
        if (ix->u.chunk_zone.null_bits && !RAY_IS_ERR(ix->u.chunk_zone.null_bits))
            ray_release(ix->u.chunk_zone.null_bits);
        ix->u.chunk_zone.mins = NULL;
        ix->u.chunk_zone.maxs = NULL;
        ix->u.chunk_zone.null_bits = NULL;
        break;
    case RAY_IDX_PART:
        if (ix->u.part.keys   && !RAY_IS_ERR(ix->u.part.keys))   ray_release(ix->u.part.keys);
        if (ix->u.part.starts && !RAY_IS_ERR(ix->u.part.starts)) ray_release(ix->u.part.starts);
        if (ix->u.part.lens   && !RAY_IS_ERR(ix->u.part.lens))   ray_release(ix->u.part.lens);
        ix->u.part.keys = ix->u.part.starts = ix->u.part.lens = NULL;
        break;
    case RAY_IDX_DICT:
        if (ix->u.dict.codes  && !RAY_IS_ERR(ix->u.dict.codes))  ray_release(ix->u.dict.codes);
        if (ix->u.dict.first_occ && !RAY_IS_ERR(ix->u.dict.first_occ)) ray_release(ix->u.dict.first_occ);
        ix->u.dict.codes = ix->u.dict.first_occ = NULL;
        break;
    case RAY_IDX_CODES:
        if (ix->u.codes.dir   && !RAY_IS_ERR(ix->u.codes.dir))   ray_release(ix->u.codes.dir);
        if (ix->u.codes.slots && !RAY_IS_ERR(ix->u.codes.slots)) ray_release(ix->u.codes.slots);
        if (ix->u.codes.next  && !RAY_IS_ERR(ix->u.codes.next))  ray_release(ix->u.codes.next);
        ix->u.codes.dir = ix->u.codes.slots = ix->u.codes.next = NULL;
        break;
    case RAY_IDX_ZONE:
    case RAY_IDX_NONE:
        break;
    }
}

void ray_index_retain_payload(ray_index_t* ix) {
    switch ((ray_idx_kind_t)ix->kind) {
    case RAY_IDX_HASH: case RAY_IDX_ITEMS:
        if (ix->u.hash.table && !RAY_IS_ERR(ix->u.hash.table))
            ray_retain(ix->u.hash.table);
        if (ix->u.hash.chain && !RAY_IS_ERR(ix->u.hash.chain))
            ray_retain(ix->u.hash.chain);
        if (ix->u.hash.first && !RAY_IS_ERR(ix->u.hash.first))
            ray_retain(ix->u.hash.first);
        break;
    case RAY_IDX_SORT:
        if (ix->u.sort.perm && !RAY_IS_ERR(ix->u.sort.perm))
            ray_retain(ix->u.sort.perm);
        break;
    case RAY_IDX_BLOOM:
        if (ix->u.bloom.bits && !RAY_IS_ERR(ix->u.bloom.bits))
            ray_retain(ix->u.bloom.bits);
        break;
    case RAY_IDX_CHUNK_ZONE:
        if (ix->u.chunk_zone.mins && !RAY_IS_ERR(ix->u.chunk_zone.mins))
            ray_retain(ix->u.chunk_zone.mins);
        if (ix->u.chunk_zone.maxs && !RAY_IS_ERR(ix->u.chunk_zone.maxs))
            ray_retain(ix->u.chunk_zone.maxs);
        if (ix->u.chunk_zone.null_bits && !RAY_IS_ERR(ix->u.chunk_zone.null_bits))
            ray_retain(ix->u.chunk_zone.null_bits);
        break;
    case RAY_IDX_PART:
        if (ix->u.part.keys   && !RAY_IS_ERR(ix->u.part.keys))   ray_retain(ix->u.part.keys);
        if (ix->u.part.starts && !RAY_IS_ERR(ix->u.part.starts)) ray_retain(ix->u.part.starts);
        if (ix->u.part.lens   && !RAY_IS_ERR(ix->u.part.lens))   ray_retain(ix->u.part.lens);
        break;
    case RAY_IDX_DICT:
        if (ix->u.dict.codes  && !RAY_IS_ERR(ix->u.dict.codes))  ray_retain(ix->u.dict.codes);
        if (ix->u.dict.first_occ && !RAY_IS_ERR(ix->u.dict.first_occ)) ray_retain(ix->u.dict.first_occ);
        break;
    case RAY_IDX_CODES:
        if (ix->u.codes.dir   && !RAY_IS_ERR(ix->u.codes.dir))   ray_retain(ix->u.codes.dir);
        if (ix->u.codes.slots && !RAY_IS_ERR(ix->u.codes.slots)) ray_retain(ix->u.codes.slots);
        if (ix->u.codes.next  && !RAY_IS_ERR(ix->u.codes.next))  ray_retain(ix->u.codes.next);
        break;
    case RAY_IDX_ZONE:
    case RAY_IDX_NONE:
        break;
    }
}

/* Clone a RAY_INDEX block, sharing (retaining) its payload child vectors.
 * ray_alloc_copy CANNOT be used here: a RAY_INDEX block's type (97) is outside
 * the vector-type range, so ray_alloc_copy computes data_size==0 and copies
 * only the 32-byte header, silently dropping the ray_index_t payload (kind,
 * markers, child pointers).  Used when a marker must be set on an index block
 * that is shared after copy-on-write. */
ray_t* ray_index_clone(ray_t* blk) {
    ray_index_t* src = ray_index_payload(blk);
    ray_t* nb = ray_index_alloc((ray_idx_kind_t)src->kind, src->parent_type,
                                src->built_for_len);
    if (!nb || RAY_IS_ERR(nb)) return nb ? nb : ray_error("oom", NULL);
    ray_index_t* dst = ray_index_payload(nb);
    memcpy(dst, src, sizeof(ray_index_t));   /* kind, markers, saved_aux, union */
    ray_index_retain_payload(dst);           /* child vectors now referenced twice */
    ray_index_retain_saved(dst);             /* a SYM parent's domain ref, once more */
    return nb;
}

/* --------------------------------------------------------------------------
 * Zone scan -- compute min/max + null count
 *
 * Reads the parent vector before the aux is displaced.  Integer paths
 * cover BOOL/U8/I16/I32/I64/DATE/TIME/TIMESTAMP (all stored in int slots);
 * float paths cover F32/F64.  RAY_SYM/STR/GUID return RAY_ERR_NYI for now;
 * those types will get string-aware min/max in the P4 zone work.
 * -------------------------------------------------------------------------- */

static ray_err_t zone_scan_int(ray_t* v, ray_index_t* ix, int elem_size) {
    int64_t n = v->len;
    int64_t mn = INT64_MAX, mx = INT64_MIN;
    int64_t nn = 0;
    bool any_value = false;
    const uint8_t* base = (const uint8_t*)ray_data(v);

    for (int64_t i = 0; i < n; i++) {
        if (ray_vec_is_null(v, i)) { nn++; continue; }
        int64_t val = 0;
        switch (elem_size) {
        case 1: val = (int64_t)base[i]; break;
        case 2: { int16_t t; memcpy(&t, base + i*2, 2); val = (int64_t)t; break; }
        case 4: { int32_t t; memcpy(&t, base + i*4, 4); val = (int64_t)t; break; }
        case 8: { int64_t t; memcpy(&t, base + i*8, 8); val = t;          break; }
        default: return RAY_ERR_TYPE;
        }
        if (val < mn) mn = val;
        if (val > mx) mx = val;
        any_value = true;
    }
    if (!any_value) { mn = 0; mx = 0; }
    ix->u.zone.min_i  = mn;
    ix->u.zone.max_i  = mx;
    ix->u.zone.n_nulls = nn;
    return RAY_OK;
}

static ray_err_t zone_scan_float(ray_t* v, ray_index_t* ix, int elem_size) {
    int64_t n = v->len;
    double mn = INFINITY, mx = -INFINITY;
    int64_t nn = 0;
    bool any_value = false;
    const uint8_t* base = (const uint8_t*)ray_data(v);

    for (int64_t i = 0; i < n; i++) {
        if (ray_vec_is_null(v, i)) { nn++; continue; }
        double val = 0.0;
        if (elem_size == 4) {
            float t; memcpy(&t, base + i*4, 4); val = (double)t;
        } else {
            memcpy(&val, base + i*8, 8);
        }
        if (isnan(val)) continue;  /* NaNs don't participate in min/max */
        if (val < mn) mn = val;
        if (val > mx) mx = val;
        any_value = true;
    }
    if (!any_value) { mn = 0.0; mx = 0.0; }
    ix->u.zone.min_f  = mn;
    ix->u.zone.max_f  = mx;
    ix->u.zone.n_nulls = nn;
    return RAY_OK;
}

static ray_err_t zone_scan(ray_t* v, ray_index_t* ix) {
    switch (v->type) {
    case RAY_BOOL:
    RAY_BYTE_CASES:     return zone_scan_int(v, ix, 1);
    case RAY_I16:       return zone_scan_int(v, ix, 2);
    case RAY_I32:
    case RAY_DATE:
    case RAY_TIME:      return zone_scan_int(v, ix, 4);  /* TIME is 4-byte int32 */
    case RAY_I64:
    case RAY_TIMESTAMP: return zone_scan_int(v, ix, 8);
    case RAY_F32:       return zone_scan_float(v, ix, 4);
    case RAY_F64:       return zone_scan_float(v, ix, 8);
    default:            return RAY_ERR_NYI;
    }
}

/* --------------------------------------------------------------------------
 * Chunk-zone scan -- per-(1<<chunk_log2)-row min/max + null flag
 *
 * For each chunk g in [0, n_chunks) the scan computes the chunk's min and
 * max value across its row range and sets the chunk's null-bit if any row
 * in that chunk is a null sentinel.  Whole-column extrema fall out as
 * min(mins[*]) / max(maxs[*]) so the reduce min/max path can consume this
 * index without needing a separate column-wide zone.
 * -------------------------------------------------------------------------- */

static ray_err_t chunk_zone_scan_int(ray_t* v, ray_index_t* ix,
                                     int elem_size) {
    uint32_t n_chunks = ix->u.chunk_zone.n_chunks;
    uint8_t  log2     = ix->u.chunk_zone.chunk_log2;
    int64_t  csz      = 1LL << log2;
    int64_t  n        = v->len;
    int64_t* mins     = (int64_t*)ray_data(ix->u.chunk_zone.mins);
    int64_t* maxs     = (int64_t*)ray_data(ix->u.chunk_zone.maxs);
    uint8_t* nbits    = (uint8_t*)ray_data(ix->u.chunk_zone.null_bits);
    const uint8_t* base = (const uint8_t*)ray_data(v);

    for (uint32_t g = 0; g < n_chunks; g++) {
        int64_t s = (int64_t)g * csz;
        int64_t e = s + csz; if (e > n) e = n;
        int64_t mn = INT64_MAX, mx = INT64_MIN;
        bool any_null = false;
        for (int64_t i = s; i < e; i++) {
            if (ray_vec_is_null(v, i)) { any_null = true; continue; }
            int64_t val = 0;
            switch (elem_size) {
            case 1: val = (int64_t)base[i]; break;
            case 2: { int16_t t; memcpy(&t, base + i*2, 2); val = (int64_t)t; break; }
            case 4: { int32_t t; memcpy(&t, base + i*4, 4); val = (int64_t)t; break; }
            case 8: { int64_t t; memcpy(&t, base + i*8, 8); val = t;          break; }
            default: return RAY_ERR_TYPE;
            }
            if (val < mn) mn = val;
            if (val > mx) mx = val;
        }
        /* Empty (all-null) chunks keep mn=INT64_MAX / mx=INT64_MIN so
         * the reduce path's min(mins[*]) / max(maxs[*]) ignores them. */
        mins[g] = mn;
        maxs[g] = mx;
        if (any_null) nbits[g >> 3] |= (uint8_t)(1u << (g & 7));
    }
    return RAY_OK;
}

static ray_err_t chunk_zone_scan_float(ray_t* v, ray_index_t* ix,
                                       int elem_size) {
    uint32_t n_chunks = ix->u.chunk_zone.n_chunks;
    uint8_t  log2     = ix->u.chunk_zone.chunk_log2;
    int64_t  csz      = 1LL << log2;
    int64_t  n        = v->len;
    double*  mins     = (double*)ray_data(ix->u.chunk_zone.mins);
    double*  maxs     = (double*)ray_data(ix->u.chunk_zone.maxs);
    uint8_t* nbits    = (uint8_t*)ray_data(ix->u.chunk_zone.null_bits);
    const uint8_t* base = (const uint8_t*)ray_data(v);

    for (uint32_t g = 0; g < n_chunks; g++) {
        int64_t s = (int64_t)g * csz;
        int64_t e = s + csz; if (e > n) e = n;
        double mn = INFINITY, mx = -INFINITY;
        bool any_null = false;
        for (int64_t i = s; i < e; i++) {
            if (ray_vec_is_null(v, i)) { any_null = true; continue; }
            double val = 0.0;
            if (elem_size == 4) {
                float t; memcpy(&t, base + i*4, 4); val = (double)t;
            } else {
                memcpy(&val, base + i*8, 8);
            }
            if (isnan(val)) { any_null = true; continue; }
            if (val < mn) mn = val;
            if (val > mx) mx = val;
        }
        /* Empty (all-null) chunks keep mn=+inf / mx=-inf so reduce
         * (min/max across mins[]/maxs[]) ignores them. */
        mins[g] = mn;
        maxs[g] = mx;
        if (any_null) nbits[g >> 3] |= (uint8_t)(1u << (g & 7));
    }
    return RAY_OK;
}

static ray_err_t chunk_zone_scan(ray_t* v, ray_index_t* ix) {
    switch (v->type) {
    case RAY_BOOL:
    RAY_BYTE_CASES:     return chunk_zone_scan_int(v, ix, 1);
    case RAY_I16:       return chunk_zone_scan_int(v, ix, 2);
    case RAY_I32:
    case RAY_DATE:
    case RAY_TIME:      return chunk_zone_scan_int(v, ix, 4);  /* TIME is 4-byte int32 */
    case RAY_I64:
    case RAY_TIMESTAMP: return chunk_zone_scan_int(v, ix, 8);
    case RAY_F32:       return chunk_zone_scan_float(v, ix, 4);
    case RAY_F64:       return chunk_zone_scan_float(v, ix, 8);
    default:            return RAY_ERR_NYI;
    }
}

/* --------------------------------------------------------------------------
 * Attach
 *
 * The 16-byte snapshot preserves the parent's aux-union bytes across
 * the attachment so detach can restore them byte-for-byte.  For numeric
 * vectors (the only types that may attach) bytes 0-7 are unused and
 * bytes 8-15 carry link_target when HAS_LINK is set — no owned pointers
 * either way.  We do NOT retain anything here; the index pointer install
 * at bytes 0-7 transfers a single ref to the parent (no extra retain).
 * -------------------------------------------------------------------------- */

static ray_t* attach_finalize(ray_t* parent, ray_t* idx) {
    ray_index_t* ix = ray_index_payload(idx);
    ray_list_unmark(parent);
    /* Snapshot the parent's 16 raw bytes verbatim. */
    memcpy(ix->saved_aux, parent->aux, 16);
    ix->saved_attrs = parent->attrs & RAY_ATTR_HAS_NULLS;

    /* Install the index pointer — overwrites bytes 0-7 with the index ptr.
     * Bytes 8-15 carry link_target when HAS_LINK is set; preserve them.
     * Otherwise zero _idx_pad as a tidy default.
     *
     * IMPORTANT: HAS_NULLS is *preserved* on the parent so the many call
     * sites that use it as a cheap "do I need null logic at all?" gate
     * continue to give correct answers.  The actual null state is read
     * via ray_vec_is_null (sentinel-based), which is unaffected by the
     * index pointer overlay at bytes 0-7. */
    parent->index    = idx;
    /* _idx_pad (bytes 8-15) aliases str_pool on a RAY_STR parent, sym_domain on
     * a RAY_SYM one and the domain id on a RAY_ENUM one — NEVER clear it there
     * (each is read in place while indexed).  HAS_LINK uses it too. */
    if (!(parent->attrs & RAY_ATTR_HAS_LINK) && parent->type != RAY_STR && parent->type != RAY_SYM &&
        parent->type != RAY_ENUM)
        parent->_idx_pad = NULL;
    parent->attrs   |= RAY_ATTR_HAS_INDEX;
    return parent;
}

/* Validate + COW + drop existing index.  Returns the (possibly new) parent
 * pointer and updates *vp.  On error returns a RAY_ERROR; caller must
 * propagate without further modifying *vp. */
#define ATTACH_NUMERIC_ONLY ((int8_t)-1)
static ray_t* check_attach_type(ray_t* v, const char* what, int8_t extra_type) {
    if (!v || RAY_IS_ERR(v))
        return ray_error("type", "%s: null/error vector", what);
    if (!ray_is_vec(v) && v->type != RAY_ENUM && v->type != extra_type)
        return ray_error("type", "%s: index can only attach to a vector", what);
    if (v->attrs & RAY_ATTR_SLICE)
        return ray_error("type", "%s: cannot index a slice; materialize first", what);
    /* Numeric vectors carry any index kind. The caller names the one extra
     * type its representation admits (STR for DICT, SYM for CODES, the general list for ITEMS). */
    if (numeric_elem_size(v->type) == 0 && v->type != extra_type)
        return ray_error("nyi", "%s: only numeric vectors supported (got type %d)",
                         what, (int)v->type);
    return NULL;
}

static ray_t* prepare_attach_ex(ray_t** vp, const char* what, int8_t extra_type) {
    ray_t* v = vp ? *vp : NULL;
    ray_t* invalid = check_attach_type(v, what, extra_type);
    if (invalid) return invalid;
    if (v->attrs & RAY_ATTR_HAS_INDEX) {
        ray_index_drop(&v);
        if (RAY_IS_ERR(v)) return v;
        *vp = v;
    }
    v = ray_cow(v);
    if (!v || RAY_IS_ERR(v)) return v;
    *vp = v;
    return v;
}
static ray_t* prepare_attach(ray_t** vp, const char* what) {
    return prepare_attach_ex(vp, what, ATTACH_NUMERIC_ONLY);
}

ray_t* ray_index_attach_zone(ray_t** vp) {
    ray_t* v = prepare_attach(vp, "zone");
    if (RAY_IS_ERR(v)) return v;

    ray_t* idx = ray_index_alloc(RAY_IDX_ZONE, v->type, v->len);
    if (!idx || RAY_IS_ERR(idx)) return idx;

    ray_err_t err = zone_scan(v, ray_index_payload(idx));
    if (err != RAY_OK) {
        ray_release(idx);
        return ray_error(ray_err_code_str(err), "zone scan failed for type %d", (int)v->type);
    }
    return attach_finalize(v, idx);
}

ray_t* ray_index_attach_chunk_zone(ray_t** vp, uint8_t chunk_log2) {
    ray_t* v = prepare_attach(vp, "chunk_zone");
    if (RAY_IS_ERR(v)) return v;

    if (chunk_log2 == 0) chunk_log2 = 16;          /* default 64 K rows / chunk */
    if (chunk_log2 < 8 || chunk_log2 > 22)
        return ray_error("domain", "chunk_zone: chunk_log2 out of range [8, 22]");
    int64_t csz = 1LL << chunk_log2;
    /* No point indexing a column smaller than one chunk — fall back to
     * the column-wide zone (or no index at all) at that size. */
    if (v->len < csz)
        return ray_error("domain", "chunk_zone: column has fewer rows than one chunk");

    uint32_t n_chunks = (uint32_t)((v->len + csz - 1) / csz);

    ray_t* idx = ray_index_alloc(RAY_IDX_CHUNK_ZONE, v->type, v->len);
    if (!idx || RAY_IS_ERR(idx)) return idx;
    ray_index_t* ix = ray_index_payload(idx);
    ix->u.chunk_zone.n_chunks   = n_chunks;
    ix->u.chunk_zone.chunk_log2 = chunk_log2;
    ix->u.chunk_zone.is_f64     = (v->type == RAY_F64 || v->type == RAY_F32) ? 1 : 0;

    int8_t arr_type = ix->u.chunk_zone.is_f64 ? RAY_F64 : RAY_I64;
    ray_t* mins = ray_vec_new(arr_type, (int64_t)n_chunks);
    ray_t* maxs = ray_vec_new(arr_type, (int64_t)n_chunks);
    int64_t nb_len = (int64_t)((n_chunks + 7) / 8);
    ray_t* nbits = ray_vec_new(RAY_BYTE_ONLY, nb_len);
    if (!mins || RAY_IS_ERR(mins) || !maxs || RAY_IS_ERR(maxs) ||
        !nbits || RAY_IS_ERR(nbits))
    {
        if (mins && !RAY_IS_ERR(mins)) ray_release(mins);
        if (maxs && !RAY_IS_ERR(maxs)) ray_release(maxs);
        if (nbits && !RAY_IS_ERR(nbits)) ray_release(nbits);
        ray_release(idx);
        return ray_error("oom", "chunk_zone: arrays alloc");
    }
    mins->len  = (int64_t)n_chunks;
    maxs->len  = (int64_t)n_chunks;
    nbits->len = nb_len;
    memset(ray_data(nbits), 0, (size_t)nb_len);
    ix->u.chunk_zone.mins      = mins;
    ix->u.chunk_zone.maxs      = maxs;
    ix->u.chunk_zone.null_bits = nbits;

    ray_err_t err = chunk_zone_scan(v, ix);
    if (err != RAY_OK) {
        ray_release(idx);   /* releases mins/maxs/nbits via release_payload */
        return ray_error(ray_err_code_str(err),
                         "chunk_zone scan failed for type %d", (int)v->type);
    }
    return attach_finalize(v, idx);
}

ray_t* ray_index_chunk_zone_compute(ray_t* v, uint8_t chunk_log2) {
    if (!v || RAY_IS_ERR(v) || !ray_is_vec(v))
        return ray_error("type", "chunk_zone: compute needs a vector");
    if (chunk_log2 == 0) chunk_log2 = 16;
    if (chunk_log2 < 8 || chunk_log2 > 22)
        return ray_error("domain", "chunk_zone: chunk_log2 out of range [8, 22]");
    if (numeric_elem_size(v->type) == 0)
        return ray_error("nyi", "chunk_zone: only numeric vectors supported");
    int64_t csz = 1LL << chunk_log2;
    if (v->len < csz)
        return ray_error("domain", "chunk_zone: column has fewer rows than one chunk");

    uint32_t n_chunks = (uint32_t)((v->len + csz - 1) / csz);
    ray_t* idx = ray_index_alloc(RAY_IDX_CHUNK_ZONE, v->type, v->len);
    if (!idx || RAY_IS_ERR(idx)) return idx;
    ray_index_t* ix = ray_index_payload(idx);
    ix->u.chunk_zone.n_chunks   = n_chunks;
    ix->u.chunk_zone.chunk_log2 = chunk_log2;
    ix->u.chunk_zone.is_f64     = (v->type == RAY_F64 || v->type == RAY_F32) ? 1 : 0;

    int8_t arr_type = ix->u.chunk_zone.is_f64 ? RAY_F64 : RAY_I64;
    ray_t* mins = ray_vec_new(arr_type, (int64_t)n_chunks);
    ray_t* maxs = ray_vec_new(arr_type, (int64_t)n_chunks);
    int64_t nb_len = (int64_t)((n_chunks + 7) / 8);
    ray_t* nbits = ray_vec_new(RAY_BYTE_ONLY, nb_len);
    if (!mins || RAY_IS_ERR(mins) || !maxs || RAY_IS_ERR(maxs) ||
        !nbits || RAY_IS_ERR(nbits)) {
        if (mins && !RAY_IS_ERR(mins)) ray_release(mins);
        if (maxs && !RAY_IS_ERR(maxs)) ray_release(maxs);
        if (nbits && !RAY_IS_ERR(nbits)) ray_release(nbits);
        ray_release(idx);
        return ray_error("oom", "chunk_zone: arrays alloc");
    }
    mins->len = (int64_t)n_chunks;
    maxs->len = (int64_t)n_chunks;
    nbits->len = nb_len;
    memset(ray_data(nbits), 0, (size_t)nb_len);
    ix->u.chunk_zone.mins      = mins;
    ix->u.chunk_zone.maxs      = maxs;
    ix->u.chunk_zone.null_bits = nbits;

    ray_err_t err = chunk_zone_scan(v, ix);
    if (err != RAY_OK) {
        ray_release(idx);
        return ray_error(ray_err_code_str(err),
                         "chunk_zone scan failed for type %d", (int)v->type);
    }
    return idx;   /* standalone RAY_INDEX object — caller releases */
}

/* ── RAY_IDX_DICT: per-column string dictionary (codes + first-occ rows) ──
 * Deduplicates `v`'s strings into dense int32 codes; first_occ[c] is the row of
 * code c's first occurrence (so code -> string resolves through `v` itself).
 * Standalone RAY_INDEX object (caller releases / attaches).  STR only. */
ray_t* ray_index_dict_compute(ray_t* v) {
    if (!v || RAY_IS_ERR(v) || !ray_is_vec(v))
        return ray_error("type", "dict: compute needs a vector");
    if (v->type != RAY_STR)
        return ray_error("nyi", "dict: only RAY_STR vectors supported");
    int64_t n = v->len;
    if (n <= 0 || n > INT32_MAX)
        return ray_error("domain", "dict: row count out of int32 code range");

    ray_t* owner = (v->attrs & RAY_ATTR_SLICE) ? v->slice_parent : v;
    const ray_str_t* desc = (const ray_str_t*)ray_data(v);
    const char* pool = (owner && owner->str_pool && !RAY_IS_ERR(owner->str_pool))
                       ? (const char*)ray_data(owner->str_pool) : NULL;

    ray_t* codes = ray_vec_new(RAY_I32, n);
    if (!codes || RAY_IS_ERR(codes)) return codes ? codes : ray_error("oom", NULL);
    codes->len = n;
    int32_t* cd = (int32_t*)ray_data(codes);

    uint64_t cap = 32; while (cap < (uint64_t)n * 2) cap <<= 1;
    uint64_t mask = cap - 1;
    int32_t* slot = (int32_t*)ray_calloc_raw((size_t)((size_t)cap) * (sizeof(int32_t)));   /* code+1 */
    int32_t* focc = (int32_t*)ray_alloc_raw((size_t)n * sizeof(int32_t));    /* first-occ row */
    if (!slot || !focc) { ray_free_raw(slot); ray_free_raw(focc); ray_release(codes); return ray_error("oom", NULL); }

    int64_t ndist = 0;
    for (int64_t i = 0; i < n; i++) {
        const ray_str_t* d = &desc[i];
        uint64_t s = ray_str_t_hash(d, pool) & mask;
        for (;;) {
            int32_t cp1 = slot[s];
            if (cp1 == 0) {
                int32_t code = (int32_t)ndist++;
                focc[code] = (int32_t)i; slot[s] = code + 1; cd[i] = code; break;
            }
            int32_t code = cp1 - 1;
            if (ray_str_t_eq(&desc[focc[code]], pool, d, pool)) { cd[i] = code; break; }
            s = (s + 1) & mask;
        }
    }
    ray_free_raw(slot);

    ray_t* first_occ = ray_vec_new(RAY_I32, ndist > 0 ? ndist : 1);
    if (!first_occ || RAY_IS_ERR(first_occ)) { ray_free_raw(focc); ray_release(codes); return ray_error("oom", NULL); }
    first_occ->len = ndist;
    memcpy(ray_data(first_occ), focc, (size_t)ndist * sizeof(int32_t));
    ray_free_raw(focc);

    ray_t* idx = ray_index_alloc(RAY_IDX_DICT, v->type, n);
    if (!idx || RAY_IS_ERR(idx)) { ray_release(codes); ray_release(first_occ); return idx; }
    ray_index_t* ix = ray_index_payload(idx);
    ix->u.dict.codes      = codes;
    ix->u.dict.first_occ  = first_occ;
    ix->u.dict.n_distinct = ndist;
    return idx;
}

/* Attach an already-built standalone RAY_INDEX object to a column.  Takes
 * ownership of idx on success.  Zero-copy on a fresh rc=1 column. */
ray_t* ray_index_attach_built(ray_t** vp, ray_t* idx) {
    if (!idx || RAY_IS_ERR(idx) || idx->type != RAY_INDEX)
        return ray_error("type", "attach_built: not an index object");
    uint8_t kind = ray_index_payload(idx)->kind;
    int8_t extra = kind == RAY_IDX_DICT ? RAY_STR : kind == RAY_IDX_CODES ? RAY_SYM : kind == RAY_IDX_HASH ? RAY_GUID
                 : kind == RAY_IDX_ITEMS ? RAY_LIST : ATTACH_NUMERIC_ONLY;
    ray_t* v = prepare_attach_ex(vp, "index", extra);   /* rc=1 → ray_cow no-op */
    if (!v || RAY_IS_ERR(v)) return v;
    return attach_finalize(v, idx);
}

ray_t* ray_index_attach_dict(ray_t** vp) {
    ray_t* v = prepare_attach_ex(vp, "dict", RAY_STR);
    if (RAY_IS_ERR(v)) return v;
    ray_t* idx = ray_index_dict_compute(v);
    if (!idx || RAY_IS_ERR(idx)) return idx ? idx : ray_error("oom", NULL);
    return attach_finalize(v, idx);
}

/* --------------------------------------------------------------------------
 * Hash index — chained open addressing
 *
 * table[capacity]: each slot is rid+1 of the most recent row that hashed
 *   into the bucket (0 = empty bucket).
 * chain[parent->len]: each slot is rid+1 of the next-older row in the same
 *   bucket's chain (0 = end of chain).
 *
 * Lookup `k`: rid = table[hash(k) & mask] - 1; while rid >= 0 compare
 * parent->data[rid] == k, on miss step rid = chain[rid] - 1.
 * -------------------------------------------------------------------------- */

/* The table + chain over rows [0, upto) of v, sized for `sized_for` rows, written into ix's hash arm: the attach
 * builds over everything; an extension past HASH_LOAD_MAX_PCT rebuilds over what it has indexed so far, then
 * continues. A grouped build probes each row for its first list. A unique
 * build can use that same probe to reject duplicates without a scratch hash.
 * NULL on success, else an owned error. */
static ray_t* hash_build(ray_t* v, int64_t upto, int64_t sized_for, ray_index_t* ix, bool keyset,
                         bool verify_unique) {
    /* Capacity: at least 8, at most 2*n.  Power of two for cheap masking. */
    uint64_t cap = next_pow2((uint64_t)(sized_for < 4 ? 8 : 2 * sized_for));
    if (cap < 8) cap = 8;
    ray_t* table = i64_zeroed((int64_t)cap);
    if (!table || RAY_IS_ERR(table)) return table ? table : ray_error("oom", NULL);
    ray_t* chain = i64_zeroed(upto);
    if (!chain || RAY_IS_ERR(chain)) { ray_release(table); return chain ? chain : ray_error("oom", NULL); }
    /* Transient scratch for the first rows (freed before return): a key count is unknown until the pass ends. */
    int64_t* fb = keyset ? (int64_t*)ray_alloc_raw((size_t)(upto > 0 ? upto : 1) * sizeof(int64_t)) : NULL;
    if (keyset && !fb) { ray_release(table); ray_release(chain); return ray_error("oom", NULL); }
    int64_t* tbl = (int64_t*)ray_data(table);
    int64_t* chn = (int64_t*)ray_data(chain);
    const uint8_t* base = (const uint8_t*)ray_data(v);
    int64_t n_keys = 0, nfirst = 0;
    uint64_t mask = cap - 1;
    for (int64_t i = 0; i < upto; i++) {
        if (row_keyless(v, i)) continue;
        uint64_t kw = row_key_word(v, base, i);
        uint64_t slot = mix64(kw) & mask;
        if (keyset || verify_unique) {
            int64_t r = tbl[slot] - 1;
            while (r >= 0 && !rows_match(ix, v, base, r, i, kw)) r = chn[r] - 1;
            if (verify_unique && r >= 0) {
                ray_release(table);
                ray_release(chain);
                return ray_error("domain", "unique: duplicate value");
            }
            if (keyset && r < 0) fb[nfirst++] = i;
        }
        chn[i] = tbl[slot];     /* link previous head into chain */
        tbl[slot] = i + 1;      /* this row becomes new head */
        n_keys++;
    }
    ray_t* first = keyset ? i64_zeroed(nfirst) : NULL;
    if (keyset && (!first || RAY_IS_ERR(first))) {
        ray_free_raw(fb); ray_release(table); ray_release(chain);
        return first ? first : ray_error("oom", NULL);
    }
    if (nfirst) memcpy(ray_data(first), fb, (size_t)nfirst * sizeof(int64_t));
    if (fb) ray_free_raw(fb);
    ix->u.hash.table  = table;
    ix->u.hash.chain  = chain;
    ix->u.hash.first  = first;
    ix->u.hash.n_keys = n_keys;
    return NULL;
}

/* eq names the ITEMS kind: a general list's items under the caller's sameness, where NULL is a lane's HASH. */
static ray_t* attach_hash(ray_t** vp, bool keyset, bool verify_unique, ray_cell_eq_t eq) {
    ray_t* v = vp ? *vp : NULL;
    ray_t* invalid = check_attach_type(v, "hash", eq ? RAY_LIST : RAY_GUID);
    if (invalid) return invalid;
    if (eq && v->type != RAY_LIST) return ray_error("type", "items: a general list");
    bool enums = eq && ray_items_have_enum(v, 0);
    if (enums && !keyset) return ray_error("type", "items: a unique list free of enumerations");

    int64_t n = v->len;
    ray_t* idx = ray_index_alloc(eq ? RAY_IDX_ITEMS : RAY_IDX_HASH, v->type, n);
    if (!idx || RAY_IS_ERR(idx)) return idx ? idx : ray_error("oom", NULL);
    ray_index_payload(idx)->u.hash.eq = eq;
    ray_index_payload(idx)->u.hash.enums = enums;
    ray_t* e = hash_build(v, n, n, ray_index_payload(idx), keyset, verify_unique);
    if (e) { ray_release(idx); return e; }
    /* Verify and allocate before replacing the parent's current index. */
    ray_t* out = ray_index_attach_built(vp, idx);
    if (!out || RAY_IS_ERR(out)) ray_release(idx);
    return out ? out : ray_error("oom", NULL);
}
ray_t* ray_index_attach_hash(ray_t** vp) { return attach_hash(vp, true, false, NULL); }
ray_t* ray_index_attach_hash_unique(ray_t** vp, bool verify) { return attach_hash(vp, false, verify, NULL); }
ray_t* ray_index_attach_items(ray_t** vp, bool keyset, bool verify, ray_cell_eq_t eq) {
    return attach_hash(vp, keyset, verify, eq);
}

/* Chains stay short up to this load; the rebuild sizes for the whole vector, so a run of appends amortises to O(1). */
#define HASH_LOAD_MAX_PCT 70

/* Rows [from, len) of v go into the hash, each probed first: a miss joins the first list, a hit under the UNIQUE
 * marker is the duplicate.  1 extended, 0 a duplicate, -1 OOM. */
static int hash_extend(ray_index_t* ix, ray_t* v, int64_t from) {
    if (!own_child(&ix->u.hash.table)) return -1;
    if (v->type == RAY_LIST && ray_items_have_enum(v, from)) {
        if (ix->markers & RAY_MARK_UNIQUE) return -1;     /* unique under Find's sameness, which this hash misses */
        ix->u.hash.enums = true;
    }
    const uint8_t* base = (const uint8_t*)ray_data(v);
    for (int64_t i = from; i < v->len; i++) {
        if ((uint64_t)(ix->u.hash.n_keys + 1) * 100 > (ray_index_hash_mask(ix) + 1) * HASH_LOAD_MAX_PCT) {
            ray_index_t nb = *ix;
            ray_t* e = hash_build(v, i, v->len, &nb, ix->u.hash.first != NULL, false);
            if (e) { ray_error_free(e); return -1; }
            ray_index_release_payload(ix);
            ix->u.hash = nb.u.hash;
        }
        if (!i64_push(&ix->u.hash.chain, 0)) return -1;
        if (row_keyless(v, i)) continue;
        int64_t* tbl = (int64_t*)ray_data(ix->u.hash.table);
        int64_t* chn = (int64_t*)ray_data(ix->u.hash.chain);
        uint64_t kw = row_key_word(v, base, i);
        uint64_t slot = mix64(kw) & ray_index_hash_mask(ix);
        int64_t r = tbl[slot] - 1;
        while (r >= 0 && !rows_match(ix, v, base, r, i, kw)) r = chn[r] - 1;
        if (r >= 0 && (ix->markers & RAY_MARK_UNIQUE)) return 0;
        if (r < 0 && ix->u.hash.first && !i64_push(&ix->u.hash.first, i)) return -1;
        chn[i] = tbl[slot];
        tbl[slot] = i + 1;
        ix->u.hash.n_keys++;
    }
    return 1;
}

/* --------------------------------------------------------------------------
 * Hash-index point-lookup probe — public entry point for the eq-filter
 * fast path (ray_index_hash_eq_rowsel).
 *
 * Callers present the index with an int64 key; we mix64 it with the
 * same hash the builder used, walk the bucket chain, collect matches,
 * and emit a ray_rowsel sized for O(matches) memory (no intermediate
 * row-wide BOOL pred vec).
 *
 * Type matrix.  An index built on column type T accepts a key only
 * when T's storage width covers it without truncation — i.e. asking
 * for `u8_col == 300` would never match, so we fail eligibility and
 * the caller falls back to the scan (which folds out-of-range via
 * fp_fold_t).  A float-family column's key IS its canonical word
 * (ray_index_atom_key hands it out), so a chain row compares by the
 * builder's numeric_key_word on both sides. */

/* Every probe-side reader derives its width from the builder's one source, numeric_elem_size — a hand-written type
 * list here once stopped at DATE/TIMESTAMP and answered "absent" on `u#` month/minute/second/timespan (#726). */
static int int_elem_size(int8_t t) {
    return float_family(t) ? 0 : numeric_elem_size(t);
}

/* atom_eq's cross-type law (collection.c): a temporal meets only its own type, the plain integers meet each other,
 * real and float meet as doubles (the scan widens the real; so does numeric_key_word). */
static bool plain_int(int8_t t) {
    switch (t) { case RAY_BOOL: RAY_BYTE_CASES: case RAY_I16: case RAY_I32: case RAY_I64: return true; default: return false; }
}
static bool plain_float(int8_t t) { return t == RAY_F32 || t == RAY_F64; }
/* Two enums' positions meet only over one domain, which this layer cannot see. */
static bool types_meet(int8_t a, int8_t b) {
    return (a == b && a != RAY_ENUM) || (plain_int(a) && plain_int(b)) || (plain_float(a) && plain_float(b));
}

static int hash_key_in_range(int8_t t, int64_t k) {
    if (float_family(t) || t == RAY_GUID) return 1;
    switch (int_elem_size(t)) {
    case 1:  return k >= 0 && k <= UINT8_MAX;
    case 2:  return k >= INT16_MIN && k <= INT16_MAX;
    case 4:  return k >= INT32_MIN && k <= INT32_MAX;
    case 8:  return 1;
    default: return 0;
    }
}

static int64_t hash_col_read_i64(const uint8_t* base, int8_t t, int64_t i) {
    switch (int_elem_size(t)) {
    case 1:  return (int64_t)base[i];
    case 2:  { int16_t v; memcpy(&v, base + i*2, 2); return (int64_t)v; }
    case 4:  { int32_t v; memcpy(&v, base + i*4, 4); return (int64_t)v; }
    case 8:  { int64_t v; memcpy(&v, base + i*8, 8); return v;          }
    default: return 0;
    }
}

/* Mirror numeric_key_word for an int64 key probed against a column of
 * element size `es`: the canonical hash input is the raw bit pattern of
 * the storage width.  We zero-extend U8/BOOL and sign-extend others up
 * to int64; mix64 then folds them — the builder did the same per row. */
static uint64_t hash_key_bits(int es, int64_t key) {
    switch (es) {
    case 1:  return (uint64_t)(uint8_t)key;
    case 2:  return (uint64_t)(int64_t)(int16_t)key;
    case 4:  return (uint64_t)(int64_t)(int32_t)key;
    default: return (uint64_t)key;
    }
}

/* A guid column's key is the address of the needle's 16 bytes, as ray_index_atom_key hands it out. */
static const uint8_t* probe_key_guid(int8_t t, int64_t key) {
    return t == RAY_GUID ? (const uint8_t*)(intptr_t)key : NULL;
}

/* An in-range key as the word the builder hashed for the column: a float-family key already is one. */
static uint64_t probe_key_word(int8_t t, int64_t key) {
    if (t == RAY_GUID) return numeric_key_word(probe_key_guid(t, key), t, 0);
    return float_family(t) ? (uint64_t)key : hash_key_bits(numeric_elem_size(t), key);
}

/* A float-family value as its probe word; false for a NaN (the scan's). */
static bool float_key_word(double v, uint64_t* w) {
    v = clear_neg_zero(v);
    if (v != v) return false;
    memcpy(w, &v, 8);
    return true;
}

/* Validate eligibility, return the index payload + computed start row and the key's word.
 * On miss leaves *start = -1 so the caller can short-circuit. */
static ray_index_t* hash_probe_setup(ray_t* col, int64_t key,
                                     int64_t* start_rid, uint64_t* kw) {
    *start_rid = -1;
    if (!col || RAY_IS_ERR(col) || !ray_is_vec(col)) return NULL;
    if (!(col->attrs & RAY_ATTR_HAS_INDEX) || !col->index) return NULL;
    ray_index_t* ix = ray_index_payload(col->index);
    if (ix->kind != RAY_IDX_HASH) return NULL;
    if (ix->built_for_len != col->len) return NULL;
    if (!hash_key_in_range(col->type, key)) return NULL;
    if (hash_elem_size(col->type) == 0) return NULL;
    if (!ix->u.hash.table || !ix->u.hash.chain) return NULL;

    *kw = probe_key_word(col->type, key);
    uint64_t slot = mix64(*kw) & ray_index_hash_mask(ix);
    const int64_t* tbl = (const int64_t*)ray_data(ix->u.hash.table);
    *start_rid = tbl[slot] - 1;
    return ix;
}

/* v1 routing eligibility — structural gate shared by every consult function.
 * Checks that col is a flat (non-parted, non-MAPCOMMON) vector carrying a
 * fresh index of the requested kind.  Does NOT gate on HAS_NULLS: hash and
 * bloom indexes skip null rows during build, so probing a null-bearing column
 * is correct (the chain simply won't surface null-row matches).  Callers that
 * must exclude null-bearing columns for semantic reasons (sort perm, range
 * scan) should add their own HAS_NULLS check. */
static bool idx_fresh(ray_t* col, ray_idx_kind_t kind) {
    if (!col || RAY_IS_ERR(col)) return false;
    if (RAY_IS_PARTED(col->type) || col->type == RAY_MAPCOMMON) return false;
    if (!ray_index_has(col)) return false;
    ray_index_t* ix = ray_index_payload(col->index);
    return ix->kind == (uint8_t)kind && ix->built_for_len == col->len;
}

/* An ITEMS index a consult may trust: fresh, over items free of enumerations. */
static bool items_fresh(ray_t* col) {
    return idx_fresh(col, RAY_IDX_ITEMS) && !ray_index_payload(col->index)->u.hash.enums;
}

/* v1 routing gate for the NEW consult paths: like idx_fresh but also
 * excludes null-bearing columns.  Sort perm orders nulls LAST while
 * sentinel values order FIRST, and comparison semantics on null rows
 * follow null-as-minimum — none of the new consults model that in v1.
 * (The pre-existing hash-eq probe keeps bare idx_fresh: its builder
 * skips null rows, making null-bearing probes structurally correct.) */
static bool idx_fresh_nonull(ray_t* col, ray_idx_kind_t kind) {
    return idx_fresh(col, kind) && !(col->attrs & RAY_ATTR_HAS_NULLS);
}

/* --------------------------------------------------------------------------
 * Zone-index all/none classification
 * -------------------------------------------------------------------------- */

/* Classify (col cmp_op key) using the zone index min/max for O(1) decision.
 * Integer family (BOOL/U8/I16/I32/I64/DATE/TIME/TIMESTAMP) uses key_i and
 * the zone's min_i/max_i; float family (F32/F64) uses key_f and min_f/max_f.
 * NaN key_f → UNKNOWN immediately (NaN comparison is the null-aware kernel's
 * business).  Returns UNKNOWN when not eligible (no zone, stale, null-bearing,
 * or unsupported type). */
ray_zone_class_t ray_index_zone_class(ray_t* col, uint16_t cmp_op,
                                      int64_t key_i, double key_f) {
    if (!idx_fresh_nonull(col, RAY_IDX_ZONE)) return RAY_ZONE_UNKNOWN;
    ray_index_t* ix = ray_index_payload(col->index);

    /* Dispatch to integer or float path based on column type. */
    bool is_float = float_family(col->type);
    bool is_int   = !is_float && (numeric_elem_size(col->type) > 0);
    if (!is_float && !is_int) return RAY_ZONE_UNKNOWN;

    if (is_float && isnan(key_f)) return RAY_ZONE_UNKNOWN;

#define ZONE_CLASSIFY(mn, mx, key) do {                                \
    switch (cmp_op) {                                                  \
    case OP_EQ:                                                        \
        if ((key) < (mn) || (key) > (mx)) return RAY_ZONE_NONE;       \
        if ((mn) == (mx) && (mn) == (key)) return RAY_ZONE_ALL;       \
        break;                                                         \
    case OP_NE:                                                        \
        if ((mn) == (mx) && (mn) == (key)) return RAY_ZONE_NONE;      \
        if ((key) < (mn) || (key) > (mx)) return RAY_ZONE_ALL;        \
        break;                                                         \
    case OP_LT:                                                        \
        if ((mx) <  (key)) return RAY_ZONE_ALL;                        \
        if ((mn) >= (key)) return RAY_ZONE_NONE;                       \
        break;                                                         \
    case OP_LE:                                                        \
        if ((mx) <= (key)) return RAY_ZONE_ALL;                        \
        if ((mn) >  (key)) return RAY_ZONE_NONE;                       \
        break;                                                         \
    case OP_GT:                                                        \
        if ((mn) >  (key)) return RAY_ZONE_ALL;                        \
        if ((mx) <= (key)) return RAY_ZONE_NONE;                       \
        break;                                                         \
    case OP_GE:                                                        \
        if ((mn) >= (key)) return RAY_ZONE_ALL;                        \
        if ((mx) <  (key)) return RAY_ZONE_NONE;                       \
        break;                                                         \
    }                                                                  \
} while (0)

    if (is_int)   { ZONE_CLASSIFY(ix->u.zone.min_i, ix->u.zone.max_i, key_i); }
    else          { ZONE_CLASSIFY(ix->u.zone.min_f, ix->u.zone.max_f, key_f); }

#undef ZONE_CLASSIFY

    return RAY_ZONE_UNKNOWN;
}

/* qsort comparator: ascending int64 row ids, used by the rowsel
 * builder to put matches into per-segment order. */
static int hash_match_cmp_i64(const void* a, const void* b) {
    int64_t x = *(const int64_t*)a;
    int64_t y = *(const int64_t*)b;
    return (x > y) - (x < y);
}

/* Build a rowsel block from a SORTED ascending array of matching row ids
 * over a column of n rows.  Returns fresh rowsel (rc=1) or NULL on OOM.
 * mcnt==0 yields a valid all-NONE rowsel, NOT NULL — NULL means "no fast
 * path" to every consumer (idxop.h contract). */
static ray_t* rowsel_from_sorted_ids(int64_t n, const int64_t* ids, int64_t mcnt) {
    ray_t* block = ray_rowsel_new(n, mcnt, mcnt);
    if (!block) return NULL;

    uint32_t n_segs = ray_rowsel_meta(block)->n_segs;
    uint8_t*  seg_flags   = ray_rowsel_flags(block);
    uint32_t* seg_offsets = ray_rowsel_offsets(block);
    uint16_t* idx_arr     = ray_rowsel_idx(block);

    /* All segments default to NONE; the loop below flips MIX where
     * a match lands.  ray_alloc does NOT zero the data area
     * (only the 32-byte header), so explicit init is required. */
    memset(seg_flags, RAY_SEL_NONE, (size_t)n_segs);
    /* seg_offsets is built by linear sweep below — initialize to a
     * sentinel that the sweep will overwrite. */
    /* (no memset needed; the sweep writes every entry [0..n_segs]) */

    /* Classify-then-emit sweep over the sorted matches.  For each
     * segment, first COUNT its matches by advancing mi without writing
     * anything, then classify and emit:
     *   - NONE: no matches — nothing stored.
     *   - ALL:  whole segment matched — no idx[] entries, cum unchanged,
     *           so seg_offsets[s+1] == seg_offsets[s] (rowsel.h contract;
     *           consumers iterate ALL segments densely and never read
     *           idx[] for them).
     *   - MIX:  re-walk [mi0, mi) and write morsel-local indices at
     *           idx_arr[cum..], then advance cum.
     * The previous sweep wrote idx entries while counting and tried to
     * "roll back" ALL segments with `cum -= pc` — but cum had never been
     * advanced for the segment, so the uint32 cursor wrapped and every
     * subsequent idx_arr write landed out of bounds. */
    int64_t mi = 0;
    uint32_t cum = 0;
    for (uint32_t s = 0; s < n_segs; s++) {
        seg_offsets[s] = cum;
        int64_t seg_start = (int64_t)s * RAY_MORSEL_ELEMS;
        int64_t seg_end   = seg_start + RAY_MORSEL_ELEMS;
        if (seg_end > n) seg_end = n;
        int64_t mi0 = mi;
        while (mi < mcnt && ids[mi] < seg_end) mi++;
        int64_t pc = mi - mi0;
        if (pc == 0) continue;                 /* NONE — preset by memset */
        if (pc == seg_end - seg_start) {
            seg_flags[s] = RAY_SEL_ALL;        /* zero idx[] entries */
        } else {
            seg_flags[s] = RAY_SEL_MIX;
            for (int64_t i = mi0; i < mi; i++)
                idx_arr[cum + (uint32_t)(i - mi0)] =
                    (uint16_t)(ids[i] - seg_start);
            cum += (uint32_t)pc;
        }
    }
    seg_offsets[n_segs] = cum;
    /* meta->total_pass is already mcnt (set by ray_rowsel_new): ALL-segment
     * rows still count as passing.  idx space was sized for mcnt entries,
     * so when ALL segments exist the tail [cum, mcnt) is unused slack —
     * harmless; ray_rowsel_new only uses idx_count for allocation sizing. */

    return block;
}

/* Public wrapper: build an all-NONE rowsel for n rows.  Returns NULL on OOM. */
ray_t* ray_index_empty_rowsel(int64_t n) {
    return rowsel_from_sorted_ids(n, NULL, 0);
}

/* --------------------------------------------------------------------------
 * Part lookups — value -> run, by binary search over the ascending keys
 *
 * Integer lanes only (a float key is a canonical word, which no part key is).  The parts cover every row, so a null
 * is a key like any other and HAS_NULLS does not decline.
 * -------------------------------------------------------------------------- */

static void (*g_index_maker)(ray_t*) = NULL;
static int g_index_torn = 0;
static int g_index_making = 0;

void ray_index_set_maker(void (*fn)(ray_t* col)) { g_index_maker = fn; }

int ray_index_torn(void) {
    int t = ray_atomic_load(&g_index_torn);
    if (t) ray_atomic_store(&g_index_torn, 0);
    return t;
}

/* One maker at a time, and the block re-read under the gate: a second thread's first consult (peach over the
 * column) waits for the fill instead of building its own and clearing the marker the first one answered. */
ray_idx_kind_t ray_index_wake(ray_t* col) {
    if (!ray_index_has(col)) return RAY_IDX_NONE;
    ray_index_t* ix = ray_index_payload(col->index);
    if (ray_atomic_load(&ix->kind) == RAY_IDX_NONE && (ix->markers & RAY_MARK_PARTED) && g_index_maker) {
        for (int open = 0; !ray_atomic_cas(&g_index_making, &open, 1); open = 0) { }
        if (ix->kind == RAY_IDX_NONE && (ix->markers & RAY_MARK_PARTED)) g_index_maker(col);
        ray_atomic_store(&g_index_making, 0);
    }
    return (ray_idx_kind_t)ray_atomic_load(&ix->kind);
}

static int part_run_cmp(const void* a, const void* b) {
    int64_t x = ((const ray_part_run_t*)a)->key;
    int64_t y = ((const ray_part_run_t*)b)->key;
    return (x > y) - (x < y);
}

/* Resident and decoded runs have the same directory. Build into unshared
 * storage, leaving the parent's existing index untouched on failure. */
static ray_t* part_fill_runs(ray_index_t* ix, int8_t kt, ray_part_run_t* runs, int64_t nr) {
    bool ascending = true, descending = true;
    for (int64_t i = 1; i < nr; i++) {
        ascending &= runs[i - 1].key < runs[i].key;
        descending &= runs[i - 1].key > runs[i].key;
    }
    if (!ascending && !descending) {
        qsort(runs, (size_t)nr, sizeof(*runs), part_run_cmp);
        for (int64_t i = 1; i < nr; i++)
            if (runs[i - 1].key == runs[i].key)
                return ray_error("domain", "parted: key occurs in separate runs");
    }

    ray_t* keys = ray_vec_new(kt, nr > 0 ? nr : 1);
    ray_t* starts = ray_vec_new(RAY_I64, nr > 0 ? nr : 1);
    ray_t* lens = ray_vec_new(RAY_I64, nr > 0 ? nr : 1);
    if (!keys || !starts || !lens || RAY_IS_ERR(keys) || RAY_IS_ERR(starts) || RAY_IS_ERR(lens)) {
        ray_t* children[] = {keys, starts, lens};
        for (size_t i = 0; i < sizeof(children) / sizeof(children[0]); i++) {
            if (children[i] && RAY_IS_ERR(children[i])) ray_error_free(children[i]);
            else ray_release(children[i]);
        }
        return ray_error("oom", NULL);
    }

    keys->len = starts->len = lens->len = nr;
    uint8_t* kb = (uint8_t*)ray_data(keys);
    int64_t* st = (int64_t*)ray_data(starts);
    int64_t* ln = (int64_t*)ray_data(lens);
    int es = ray_type_sizes[(uint8_t)kt];
    for (int64_t i = 0; i < nr; i++) {
        const ray_part_run_t* part = &runs[descending ? nr - 1 - i : i];
        st[i] = part->start;
        ln[i] = part->len;
        switch (es) {
        case 1: { uint8_t k = (uint8_t)part->key; memcpy(kb + i, &k, 1); break; }
        case 2: { int16_t k = (int16_t)part->key; memcpy(kb + 2 * i, &k, 2); break; }
        case 4: { int32_t k = (int32_t)part->key; memcpy(kb + 4 * i, &k, 4); break; }
        case 8: memcpy(kb + 8 * i, &part->key, 8); break;
        }
    }
    ix->u.part.keys = keys;
    ix->u.part.starts = starts;
    ix->u.part.lens = lens;
    ix->u.part.n_parts = nr;
    return NULL;
}

bool ray_index_part_fill(ray_t* col, ray_part_run_t* runs, int64_t nr) {
    if (!ray_index_has(col)) return false;
    ray_index_t* ix = ray_index_payload(col->index);
    if (ix->kind != RAY_IDX_NONE) return false;
    ray_t* e = part_fill_runs(ix, col->type == RAY_ENUM ? RAY_I64 : col->type, runs, nr);
    if (e) { ray_error_free(e); return false; }
    ix->built_for_len = col->len;
    ray_atomic_store(&ix->kind, RAY_IDX_PART);        /* published last: a reader that sees PART sees its parts */
    return true;
}

static ray_index_t* part_block(ray_t* col) {
    if (!col || RAY_IS_ERR(col) || ray_index_wake(col) != RAY_IDX_PART) return NULL;
    return idx_fresh(col, RAY_IDX_PART) && int_elem_size(col->type) ? ray_index_payload(col->index) : NULL;
}

/* key's run [*lo, *hi): 1 found, 0 no part holds it, -1 when the column's cells at the run's edges deny it — the
 * four cells sit on the pages the answer's rows are read from, so the check costs no page of its own. */
static int part_run(ray_t* col, const ray_index_t* ix, int64_t key, int64_t* lo, int64_t* hi) {
    const uint8_t* kb = (const uint8_t*)ray_data(ix->u.part.keys);
    int8_t kt = ix->u.part.keys->type, t = col->type;
    int64_t a = 0, b = ix->u.part.n_parts;
    while (a < b) {
        int64_t m = a + (b - a) / 2;
        if (hash_col_read_i64(kb, kt, m) < key) a = m + 1; else b = m;
    }
    if (a == ix->u.part.n_parts || hash_col_read_i64(kb, kt, a) != key) return 0;
    int64_t s = ((const int64_t*)ray_data(ix->u.part.starts))[a];
    int64_t e = s + ((const int64_t*)ray_data(ix->u.part.lens))[a];
    const uint8_t* base = (const uint8_t*)ray_data(col);
    if (!ix->part_verified &&
        (s < 0 || e <= s || e > col->len ||
         hash_col_read_i64(base, t, s) != key || hash_col_read_i64(base, t, e - 1) != key ||
         (s > 0 && hash_col_read_i64(base, t, s - 1) == key) ||
         (e < col->len && hash_col_read_i64(base, t, e) == key))) {
        ray_atomic_store(&g_index_torn, 1);
        return -1;
    }
    *lo = s; *hi = e;
    return 1;
}

/* The ascending rows of m disjoint runs (lo/hi pairs, sorted by lo) as a rowsel; NULL past limit rows. */
static ray_t* part_rowsel(int64_t n, const int64_t* runs, int64_t m, int64_t limit) {
    int64_t total = 0;
    for (int64_t j = 0; j < m; j++) total += runs[2 * j + 1] - runs[2 * j];
    if (total > limit) return NULL;
    if (total == 0) return rowsel_from_sorted_ids(n, NULL, 0);
    ray_t* buf = ray_alloc(total * (int64_t)sizeof(int64_t));
    if (!buf) return NULL;
    int64_t* ids = (int64_t*)ray_data(buf);
    for (int64_t j = 0, k = 0; j < m; j++)
        for (int64_t r = runs[2 * j]; r < runs[2 * j + 1]; r++) ids[k++] = r;
    ray_t* block = rowsel_from_sorted_ids(n, ids, total);
    ray_release(buf);
    return block;
}

static ray_t* part_eq_rowsel(ray_t* col, const ray_index_t* ix, int64_t key, int64_t limit) {
    int64_t run[2];
    int r = part_run(col, ix, key, &run[0], &run[1]);
    return r < 0 ? NULL : part_rowsel(col->len, run, r, limit);
}

/* The set is of the column's own type — a narrower one's null is another bit pattern, the scan's to widen — or an
 * enum's positions as the plain longs its caller resolved (this layer cannot see a domain). */
static ray_t* part_in_rowsel(ray_t* col, const ray_index_t* ix, ray_t* set_vec, int64_t limit) {
    if (!set_vec || RAY_IS_ERR(set_vec) || ray_is_atom(set_vec)) return NULL;
    if (set_vec->type != col->type && !(col->type == RAY_ENUM && set_vec->type == RAY_I64)) return NULL;
    ray_t* buf = ray_alloc((set_vec->len > 0 ? set_vec->len : 1) * 2 * (int64_t)sizeof(int64_t));
    if (!buf) return NULL;
    int64_t* runs = (int64_t*)ray_data(buf);
    const uint8_t* sb = (const uint8_t*)ray_data(set_vec);
    int64_t m = 0;
    for (int64_t i = 0; i < set_vec->len; i++) {
        int r = part_run(col, ix, hash_col_read_i64(sb, set_vec->type, i), &runs[2 * m], &runs[2 * m + 1]);
        if (r < 0) { ray_release(buf); return NULL; }
        m += r;
    }
    qsort(runs, (size_t)m, 2 * sizeof(int64_t), hash_match_cmp_i64);   /* by lo, the pair's first word */
    int64_t u = 0;
    for (int64_t j = 0; j < m; j++)                   /* a key the set repeats names its run once */
        if (u == 0 || runs[2 * j] != runs[2 * u - 2]) { runs[2 * u] = runs[2 * j]; runs[2 * u + 1] = runs[2 * j + 1]; u++; }
    ray_t* block = part_rowsel(col->len, runs, u, limit);
    ray_release(buf);
    return block;
}

/* The rows equal to `key`, the column's word (ray_index_atom_key's output; an integer VALUE on the int lanes); NULL
 * once the chain passes limit matches. */
static ray_t* hash_eq_rowsel(ray_t* col, int64_t key, int64_t limit) {
    /* Sanity precheck — idx_fresh validates parted/nulls/kind/staleness;
     * hash_probe_setup also validates key-range, elem-size, and
     * payload pointers, so these checks are complementary. */
    if (!idx_fresh(col, RAY_IDX_HASH)) return NULL;
    int64_t rid = -1;
    uint64_t kw = 0;
    ray_index_t* ix = hash_probe_setup(col, key, &rid, &kw);
    if (!ix) return NULL;

    int64_t n = col->len;
    /* Collect matching row ids.  The chain length is bounded by the
     * bucket fill factor; for keys appearing rarely the bound is tight
     * (~1 row).  For highly-duplicated keys it can degenerate to O(n)
     * — but only if the value really occurs that many times, in which
     * case the existing scan path also reads the same number of rows.
     * We size the collect buffer dynamically; cap at n to bound memory
     * in the pathological case. */
    const int64_t* chn  = (const int64_t*)ray_data(ix->u.hash.chain);
    const uint8_t* base = (const uint8_t*)ray_data(col);
    int8_t t = col->type;
    const uint8_t* g = probe_key_guid(t, key);

    int64_t mcap = 16;
    int64_t mcnt = 0;
    ray_t* match_hdr = ray_alloc(mcap * (int64_t)sizeof(int64_t));
    if (!match_hdr) return NULL;
    int64_t* matches = (int64_t*)ray_data(match_hdr);

    while (rid >= 0) {
        if (key_match(base, t, rid, kw, g)) {
            if (mcnt == mcap) {
                int64_t new_cap = mcap * 2;
                if (new_cap > n) new_cap = n + 1;  /* defensive bound */
                ray_t* new_hdr = ray_alloc(new_cap * (int64_t)sizeof(int64_t));
                if (!new_hdr) { ray_release(match_hdr); return NULL; }
                memcpy(ray_data(new_hdr), matches,
                       (size_t)mcnt * sizeof(int64_t));
                ray_release(match_hdr);
                match_hdr = new_hdr;
                matches = (int64_t*)ray_data(match_hdr);
                mcap = new_cap;
            }
            matches[mcnt++] = rid;
            if (mcnt > limit) { ray_release(match_hdr); return NULL; }
        }
        rid = chn[rid] - 1;
    }

    /* Sort ascending so we can fill seg_flags / seg_offsets / idx[]
     * in a single linear pass.  qsort dominates only when matches are
     * many — in that case the hash probe itself is the larger cost
     * and this is still O(matches log matches). */
    if (mcnt > 1)
        qsort(matches, (size_t)mcnt, sizeof(int64_t), hash_match_cmp_i64);

    ray_t* block = rowsel_from_sorted_ids(n, matches, mcnt);
    ray_release(match_hdr);
    return block;
}

/* --------------------------------------------------------------------------
 * Hash-index IN probe
 *
 * For each unique in-range element of set_vec, walk the hash chain and
 * collect matching row ids into a single shared buffer, then build a
 * rowsel in one pass.
 * -------------------------------------------------------------------------- */

static int cmp_u64_plain(const void* a, const void* b) {
    uint64_t x = *(const uint64_t*)a;
    uint64_t y = *(const uint64_t*)b;
    return (x > y) - (x < y);
}

static int cmp_guid16(const void* a, const void* b) { return memcmp(a, b, 16); }

static ray_t* codes_in_rowsel(ray_t* col, ray_t* set_vec, int64_t limit);

/* Element i of a probe set as the column's word; false when it can meet no row. */
static bool set_elem_word(const uint8_t* sb, int8_t st, int64_t i, int8_t col_t, uint64_t* w) {
    if (st == RAY_GUID || col_t == RAY_GUID) {
        *w = numeric_key_word(sb, st, i);
        return st == col_t;
    }
    if (float_family(st)) {
        double v;
        if (st == RAY_F32) { float f; memcpy(&f, sb + i*4, 4); v = (double)f; }
        else               {          memcpy(&v, sb + i*8, 8);                }
        return float_key_word(v, w);
    }
    int64_t v = hash_col_read_i64(sb, st, i);
    if (!hash_key_in_range(col_t, v)) return false;
    *w = hash_key_bits(numeric_elem_size(col_t), v);
    return true;
}

ray_t* ray_index_in_rowsel(ray_t* col, ray_t* set_vec, int64_t limit) {
    ray_index_t* px = part_block(col);
    if (px) return part_in_rowsel(col, px, set_vec, limit);
    if (idx_fresh(col, RAY_IDX_CODES)) return codes_in_rowsel(col, set_vec, limit);
    /* Gate: numeric column with fresh hash index, no nulls; a numeric non-atom set that meets its type. */
    if (!idx_fresh_nonull(col, RAY_IDX_HASH)) return NULL;
    if (!set_vec || RAY_IS_ERR(set_vec) || ray_is_atom(set_vec)) return NULL;
    int8_t st = set_vec->type;
    if (hash_elem_size(st) == 0) return NULL;
    if (!types_meet(st, col->type)) return NULL;   /* a month set on a date column shares raw ints, never a value */

    int64_t set_len = set_vec->len;
    int64_t n       = col->len;
    bool guid = col->type == RAY_GUID;   /* its keys stay whole: two guids may share a word */
    size_t kwid = guid ? 16 : sizeof(uint64_t);

    /* Canonicalize set: its elements as the column's words (a guid's 16 bytes), sorted, unique, the unmeetable
     * dropped. */
    uint64_t* set_scratch = NULL;
    ray_t*    set_hdr     = NULL;
    if (set_len > 0) {
        set_hdr = ray_alloc(set_len * (int64_t)kwid);
        if (!set_hdr) return NULL;
        set_scratch = (uint64_t*)ray_data(set_hdr);
        const uint8_t* sb = (const uint8_t*)ray_data(set_vec);
        int64_t ulen = 0;
        if (guid) {
            memcpy(set_scratch, sb, (size_t)set_len * kwid);
            ulen = set_len;
        } else {
            for (int64_t i = 0; i < set_len; i++)
                if (set_elem_word(sb, st, i, col->type, &set_scratch[ulen])) ulen++;
        }
        if (ulen == 0) {
            /* All elements out of range — no possible matches. */
            ray_release(set_hdr);
            return rowsel_from_sorted_ids(n, NULL, 0);
        }
        /* Sort and deduplicate. */
        qsort(set_scratch, (size_t)ulen, kwid, guid ? cmp_guid16 : cmp_u64_plain);
        uint8_t* sk = (uint8_t*)set_scratch;
        int64_t wlen = 1;
        for (int64_t i = 1; i < ulen; i++)
            if (memcmp(sk + (size_t)i * kwid, sk + (size_t)(i - 1) * kwid, kwid) != 0)
                memmove(sk + (size_t)wlen++ * kwid, sk + (size_t)i * kwid, kwid);
        set_len = wlen;
    } else {
        /* Empty set → all-NONE rowsel. */
        return rowsel_from_sorted_ids(n, NULL, 0);
    }

    /* Fetch the hash payload ONCE; per-key probing below only needs the
     * bucket-head lookup (every key already passed hash_key_in_range, and
     * the column-level gates were validated by idx_fresh_nonull above). */
    ray_index_t* ix = ray_index_payload(col->index);
    if (!ix->u.hash.table || !ix->u.hash.chain) {
        ray_release(set_hdr);
        return NULL;
    }
    const int64_t* tbl  = (const int64_t*)ray_data(ix->u.hash.table);
    const int64_t* chn  = (const int64_t*)ray_data(ix->u.hash.chain);
    const uint8_t* base = (const uint8_t*)ray_data(col);
    uint64_t mask = ray_index_hash_mask(ix);
    int8_t t  = col->type;

    /* Shared match buffer: starts at 16, grows by doubling, capped at n. */
    int64_t mcap = 16;
    int64_t mcnt = 0;
    ray_t*   match_hdr  = ray_alloc(mcap * (int64_t)sizeof(int64_t));
    if (!match_hdr) { ray_release(set_hdr); return NULL; }
    int64_t* matches = (int64_t*)ray_data(match_hdr);

    for (int64_t si = 0; si < set_len; si++) {
        const uint8_t* g = guid ? (const uint8_t*)set_scratch + si * 16 : NULL;
        uint64_t kw = guid ? numeric_key_word(g, t, 0) : set_scratch[si];
        int64_t rid = tbl[mix64(kw) & mask] - 1;

        while (rid >= 0) {
            if (key_match(base, t, rid, kw, g)) {
                /* Grow match buffer if needed. */
                if (mcnt == mcap) {
                    int64_t new_cap = mcap * 2;
                    if (new_cap > n) new_cap = n + 1;
                    ray_t* new_hdr = ray_alloc(new_cap * (int64_t)sizeof(int64_t));
                    if (!new_hdr) {
                        ray_release(match_hdr);
                        ray_release(set_hdr);
                        return NULL;
                    }
                    memcpy(ray_data(new_hdr), matches,
                           (size_t)mcnt * sizeof(int64_t));
                    ray_release(match_hdr);
                    match_hdr = new_hdr;
                    matches   = (int64_t*)ray_data(match_hdr);
                    mcap      = new_cap;
                }
                matches[mcnt++] = rid;
                if (mcnt > limit) {
                    ray_release(match_hdr);
                    ray_release(set_hdr);
                    return NULL;
                }
            }
            rid = chn[rid] - 1;
        }
    }

    ray_release(set_hdr);

    /* Sort collected ids (distinct keys → no duplicate row ids across different
     * probes; a row holds exactly one value so different keys can't hit the
     * same row). */
    if (mcnt > 1)
        qsort(matches, (size_t)mcnt, sizeof(int64_t), hash_match_cmp_i64);

    ray_t* block = rowsel_from_sorted_ids(n, matches, mcnt);
    ray_release(match_hdr);
    return block;
}

/* --------------------------------------------------------------------------
 * Sort-index range probe
 *
 * Binary search over the sort permutation.  Two typed helpers — one for
 * integer-family columns, one for float-family — avoid branching inside the
 * hot search loop.
 *
 * Guard: O(m log m) row-id sort + rowsel build must stay under O(n).
 * Measured break-even on shuffled data is ~0.5-1% selectivity (loses +1.9ms
 * at 1%, wins -7.8ms at 0.1% on 10M rows).  1/128 (~0.78%) keeps the 0.1%
 * win region and rejects the loss region.  Sorted-layout 1% wins are forfeited
 * because the guard is layout-blind (no RAY_ATTR_SORTED signal yet).
 * See bench/bottleneck/idx_route_compare.md ROUND 2 Q1 for the curve.
 * -------------------------------------------------------------------------- */

/* Bail when the qualifying span exceeds len/IDX_RANGE_MAX_FRAC — the
 * O(m log m) row-id sort below must stay under the scan's O(n) cost.
 * 128 (~0.78%) sits just below the ~0.5-1% shuffled-data break-even measured
 * in bench/bottleneck/idx_route_compare.md ROUND 2 Q1. */
#define IDX_RANGE_MAX_FRAC 128

/* Read row rid of an integer-family column as int64. */
static int64_t sort_read_i64(const uint8_t* base, int8_t t, int64_t rid) {
    return hash_col_read_i64(base, t, rid);
}

/* Read row rid of a float-family column as double. */
static double sort_read_f64(const uint8_t* base, int8_t t, int64_t rid) {
    if (t == RAY_F32) {
        float v; memcpy(&v, base + rid * 4, 4); return (double)v;
    }
    double v; memcpy(&v, base + rid * 8, 8); return v;
}

/* lower_bound_i: first sorted position pos where value_at(perm[pos]) >= key.
 * Positions in [0, n) are searched; perm is the sort permutation. */
static int64_t sort_lower_i(const int64_t* perm, int64_t n,
                            const uint8_t* base, int8_t t, int64_t key) {
    int64_t lo = 0, hi = n;
    while (lo < hi) {
        int64_t mid = lo + (hi - lo) / 2;
        if (sort_read_i64(base, t, perm[mid]) < key) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

/* upper_bound_i: first sorted position pos where value_at(perm[pos]) > key. */
static int64_t sort_upper_i(const int64_t* perm, int64_t n,
                            const uint8_t* base, int8_t t, int64_t key) {
    int64_t lo = 0, hi = n;
    while (lo < hi) {
        int64_t mid = lo + (hi - lo) / 2;
        if (sort_read_i64(base, t, perm[mid]) <= key) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

/* lower_bound_f: first position where value >= key (NaN-safe: NaN is > any). */
static int64_t sort_lower_f(const int64_t* perm, int64_t n,
                            const uint8_t* base, int8_t t, double key) {
    int64_t lo = 0, hi = n;
    while (lo < hi) {
        int64_t mid = lo + (hi - lo) / 2;
        double v = sort_read_f64(base, t, perm[mid]);
        if (!isnan(v) && v < key) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

/* upper_bound_f: first position where value > key. */
static int64_t sort_upper_f(const int64_t* perm, int64_t n,
                            const uint8_t* base, int8_t t, double key) {
    int64_t lo = 0, hi = n;
    while (lo < hi) {
        int64_t mid = lo + (hi - lo) / 2;
        double v = sort_read_f64(base, t, perm[mid]);
        if (!isnan(v) && v <= key) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

ray_t* ray_index_range_rowsel(ray_t* col, uint16_t cmp_op,
                              int64_t key_i, double key_f, bool is_float) {
    /* NE = two spans — unsupported. */
    if (cmp_op == OP_NE) return NULL;

    /* Freshness + no-null gate. */
    if (!idx_fresh_nonull(col, RAY_IDX_SORT)) return NULL;

    /* Consistency check: is_float must agree with the column's type family. */
    bool col_is_float = float_family(col->type);
    if ((bool)is_float != col_is_float) return NULL;

    ray_index_t* ix = ray_index_payload(col->index);
    if (!ix->u.sort.perm) return NULL;

    int64_t n = col->len;
    const int64_t* perm = (const int64_t*)ray_data(ix->u.sort.perm);
    const uint8_t* base = (const uint8_t*)ray_data(col);
    int8_t t = col->type;

    /* Compute [lo, hi) span in sorted order. */
    int64_t lo, hi;
    if (!is_float) {
        int64_t lower = sort_lower_i(perm, n, base, t, key_i);
        int64_t upper = sort_upper_i(perm, n, base, t, key_i);
        switch (cmp_op) {
        case OP_LT: lo = 0;     hi = lower; break;
        case OP_LE: lo = 0;     hi = upper; break;
        case OP_GT: lo = upper; hi = n;     break;
        case OP_GE: lo = lower; hi = n;     break;
        case OP_EQ: lo = lower; hi = upper; break;
        default:    return NULL;
        }
    } else {
        int64_t lower = sort_lower_f(perm, n, base, t, key_f);
        int64_t upper = sort_upper_f(perm, n, base, t, key_f);
        switch (cmp_op) {
        case OP_LT: lo = 0;     hi = lower; break;
        case OP_LE: lo = 0;     hi = upper; break;
        case OP_GT: lo = upper; hi = n;     break;
        case OP_GE: lo = lower; hi = n;     break;
        case OP_EQ: lo = lower; hi = upper; break;
        default:    return NULL;
        }
    }

    int64_t span = hi - lo;
    if (span <= 0) return ray_index_empty_rowsel(n);
    /* Selectivity guard: only worth paying the O(m log m) sort when the
     * span is small relative to the column AND the column is large enough
     * that a scan would be expensive.  Below 64 rows the scan is trivial
     * regardless of selectivity, so skip the guard. */
    if (n >= 64 && span > n / IDX_RANGE_MAX_FRAC) return NULL;

    /* Copy perm[lo..hi) into a scratch buffer, sort ascending, build rowsel. */
    ray_t* scratch = ray_alloc(span * (int64_t)sizeof(int64_t));
    if (!scratch) return NULL;
    int64_t* ids = (int64_t*)ray_data(scratch);
    for (int64_t i = 0; i < span; i++) ids[i] = perm[lo + i];

    if (span > 1)
        qsort(ids, (size_t)span, sizeof(int64_t), hash_match_cmp_i64);

    ray_t* block = rowsel_from_sorted_ids(n, ids, span);
    ray_release(scratch);
    return block;
}

/* --------------------------------------------------------------------------
 * Bloom-index definite-absent probe
 *
 * Builder formula (ray_index_attach_bloom above):
 *   h  = mix64(numeric_key_word(base, type, row))
 *   h1 = h
 *   h2 = mix64(h ^ 0xc6a4a7935bd1e995ULL) | 1ULL   -- ensure odd (double-hashing)
 *   for kk in 0..k-1:
 *       pos = (h1 + kk * h2) & m_mask
 *       bits[pos >> 3] |= 1 << (pos & 7)
 *
 * For an integer key the raw bit representation used by numeric_key_word is:
 *   zero-extend  for U8/BOOL (1-byte storage)
 *   sign-extend  for I16 (2-byte storage)
 *   sign-extend  for I32/DATE/TIME (4-byte storage)
 *   identity     for I64/TIMESTAMP (8-byte storage)
 * which is exactly (uint64_t)(int64_t)key after the appropriate truncation.
 *
 * We derive kbits the same way hash_probe_setup does for the HASH index,
 * then run the same double-hash probe.
 * -------------------------------------------------------------------------- */

bool ray_index_bloom_absent(ray_t* col, int64_t key) {
    /* idx_fresh_nonull: freshness + kind + no-null gate. */
    if (!idx_fresh_nonull(col, RAY_IDX_BLOOM)) return false;

    /* Integer-family only in v1: the exec.c caller hands an integer VALUE, never a float word. */
    int8_t t = col->type;
    if (float_family(t)) return false;

    /* Derive kbits: mirror numeric_key_word for an integer scalar key.
     * numeric_key_word uses the raw bit pattern of the storage width; for
     * integer types that means zero-extension (U8/BOOL) or sign-extension
     * (I16/I32/I64 family) to uint64.  No range check needed: an out-of-
     * range key hashes to some bit positions; if all happen to be set we
     * fall through harmlessly — the absent proof is still sound. */
    int es = numeric_elem_size(t);
    uint64_t kbits;
    switch (es) {
    case 1:  kbits = (uint64_t)(uint8_t)key;                break;
    case 2:  kbits = (uint64_t)(int64_t)(int16_t)key;       break;
    case 4:  kbits = (uint64_t)(int64_t)(int32_t)key;       break;
    default: kbits = (uint64_t)key;                         break;
    }

    ray_index_t* ix    = ray_index_payload(col->index);
    uint64_t     mask  = ix->u.bloom.m_mask;
    uint32_t     k     = ix->u.bloom.k;
    const uint8_t* bbuf = (const uint8_t*)ray_data(ix->u.bloom.bits);

    /* Double-hashing probe — exact mirror of the builder loop. */
    uint64_t h  = mix64(kbits);
    uint64_t h1 = h;
    uint64_t h2 = mix64(h ^ 0xc6a4a7935bd1e995ULL) | 1ULL;

    for (uint32_t kk = 0; kk < k; kk++) {
        uint64_t pos = (h1 + (uint64_t)kk * h2) & mask;
        if (!(bbuf[pos >> 3] & (uint8_t)(1u << (pos & 7))))
            return true;   /* bit clear → key provably absent */
    }
    return false;  /* all bits set → maybe present, fall through */
}

/* --------------------------------------------------------------------------
 * Sort index — ascending permutation of row ids
 *
 * Delegates to the existing parallel sort builder.  Result is an I64 vec of
 * length parent->len with default null-handling (nulls last for asc).
 * -------------------------------------------------------------------------- */

ray_t* ray_index_attach_sort(ray_t** vp) {
    ray_t* v = prepare_attach(vp, "sort");
    if (RAY_IS_ERR(v)) return v;

    ray_t* col = v;
    ray_t* perm = ray_sort_indices(&col, NULL, NULL, 1, v->len);
    if (!perm || RAY_IS_ERR(perm)) return perm ? perm : ray_error("oom", NULL);

    ray_t* idx = ray_index_alloc(RAY_IDX_SORT, v->type, v->len);
    if (!idx || RAY_IS_ERR(idx)) {
        ray_release(perm);
        return idx ? idx : ray_error("oom", NULL);
    }
    ray_index_t* ix = ray_index_payload(idx);
    ix->u.sort.perm = perm;

    return attach_finalize(v, idx);
}

/* --------------------------------------------------------------------------
 * Sort-index ORDER BY permutation probe
 * -------------------------------------------------------------------------- */

ray_t* ray_index_sort_perm_fresh(ray_t* col) {
    if (!idx_fresh_nonull(col, RAY_IDX_SORT)) return NULL;
    ray_index_t* ix = ray_index_payload(col->index);
    return ix->u.sort.perm;
}

/* --------------------------------------------------------------------------
 * Sort-index distinct fast path
 *
 * Walk the sort permutation once.  The perm is a stable ascending sort with
 * iota tie-breaking, so within each equal-value run the row ids appear in
 * ascending order; the FIRST element of each run is already the minimum row
 * id (= first occurrence) for that value.
 *
 * After collecting the first-in-run ids we sort them by VALUE (not by row)
 * to match distinct_vec_eager's distinct_sort_indices contract: output is
 * numerically sorted, not first-occurrence ordered.  Because the perm
 * already provides one representative per value in ascending value order, we
 * can emit them directly without a second sort — the perm walk order is
 * already value-ascending, which is exactly the required output order.
 * -------------------------------------------------------------------------- */

ray_t* ray_index_distinct_ids(ray_t* col, int64_t* out_count) {
    *out_count = 0;
    if (!idx_fresh_nonull(col, RAY_IDX_SORT)) return NULL;

    ray_index_t* ix  = ray_index_payload(col->index);
    ray_t*       perm = ix->u.sort.perm;
    int64_t      n    = perm->len;
    if (n == 0) {
        ray_t* empty = ray_vec_new(RAY_I64, 0);
        return empty;
    }

    /* Allocate output array (worst case: all values distinct). */
    ray_t* out = ray_vec_new(RAY_I64, n);
    if (!out || RAY_IS_ERR(out)) return NULL;

    const int64_t* p    = (const int64_t*)ray_data(perm);
    const uint8_t* base = (const uint8_t*)ray_data(col);
    int64_t* ids        = (int64_t*)ray_data(out);
    int64_t  count      = 0;

    /* First element of the perm always starts the first run. */
    ids[count++] = p[0];
    for (int64_t i = 1; i < n; i++) {
        /* Compare value at current perm position to previous one.
         * The perm is sorted ascending, so equal values form contiguous runs;
         * we emit one id per run (the first element, which is the min row id
         * because the sort is stable with iota tie-breaking). */
        if (numeric_key_word(base, col->type, p[i]) !=
            numeric_key_word(base, col->type, p[i-1])) {
            ids[count++] = p[i];
        }
    }

    /* The perm walk produces ids in VALUE-ascending order (perm is sorted
     * ascending).  distinct_vec_eager's contract (from distinct_sort_indices)
     * is also value-ascending, so no second sort is needed. */
    out->len   = count;
    *out_count = count;
    return out;
}

/* --------------------------------------------------------------------------
 * Bloom filter — m bits, k=3 hashes via double-hashing
 *
 * Layout: m is rounded to the next power of two >= max(64, 8*n_non_null).
 * Each row sets bits at positions (h1 + i*h2) mod m for i in [0..k).
 * h1, h2 are derived from a single 64-bit mix of the key word.
 * -------------------------------------------------------------------------- */

ray_t* ray_index_attach_bloom(ray_t** vp) {
    ray_t* v = prepare_attach(vp, "bloom");
    if (RAY_IS_ERR(v)) return v;

    int64_t n = v->len;
    /* Count non-null rows for sizing. */
    int64_t n_set = 0;
    for (int64_t i = 0; i < n; i++) {
        if (!ray_vec_is_null(v, i)) n_set++;
    }
    uint64_t target_bits = (uint64_t)(n_set < 8 ? 64 : 8 * n_set);
    uint64_t m = next_pow2(target_bits);
    if (m < 64) m = 64;
    uint64_t mbytes = m / 8;
    uint32_t k = 3;

    ray_t* bits = ray_vec_new(RAY_BYTE_ONLY, (int64_t)mbytes);
    if (!bits || RAY_IS_ERR(bits)) return bits ? bits : ray_error("oom", NULL);
    bits->len = (int64_t)mbytes;
    memset(ray_data(bits), 0, (size_t)mbytes);

    uint8_t* bbuf = (uint8_t*)ray_data(bits);
    uint64_t mask = m - 1;
    const uint8_t* base = (const uint8_t*)ray_data(v);

    for (int64_t i = 0; i < n; i++) {
        if (ray_vec_is_null(v, i)) continue;
        uint64_t h = mix64(numeric_key_word(base, v->type, i));
        uint64_t h1 = h;
        uint64_t h2 = mix64(h ^ 0xc6a4a7935bd1e995ULL) | 1ULL;  /* ensure odd */
        for (uint32_t kk = 0; kk < k; kk++) {
            uint64_t pos = (h1 + (uint64_t)kk * h2) & mask;
            bbuf[pos >> 3] |= (uint8_t)(1u << (pos & 7));
        }
    }

    ray_t* idx = ray_index_alloc(RAY_IDX_BLOOM, v->type, n);
    if (!idx || RAY_IS_ERR(idx)) {
        ray_release(bits);
        return idx ? idx : ray_error("oom", NULL);
    }
    ray_index_t* ix = ray_index_payload(idx);
    ix->u.bloom.bits   = bits;
    ix->u.bloom.m_mask = mask;
    ix->u.bloom.k      = k;
    ix->u.bloom.n_keys = n_set;

    return attach_finalize(v, idx);
}

/* --------------------------------------------------------------------------
 * Part index — contiguous ascending value-blocks
 *
 * Build a RAY_IDX_PART index, verifying the column is laid out as contiguous,
 * ascending value-blocks.  Non-descending order is necessary AND sufficient:
 * it guarantees each distinct value occupies exactly one contiguous run.
 * v1: numeric vectors only (enforced by prepare_attach).
 * -------------------------------------------------------------------------- */

static ray_t* ray_index_attach_part(ray_t** vp) {
    ray_t* v = prepare_attach(vp, "part");
    if (RAY_IS_ERR(v)) return v;
    int64_t n = v->len;

    /* numeric_key_word buckets a NaN per ROW, so two adjacent nulls would read as
     * two value-blocks — this index needs the null-free column vec_is_ascending
     * no longer insists on. */
    if ((n >= 2 && vec_has_null(v)) || !vec_is_ascending(v))
        return ray_error("domain", "parted: column is not laid out as ascending value-blocks");

    const uint8_t* base = (const uint8_t*)ray_data(v);
    int es = numeric_elem_size(v->type);

    /* Row i starts a new value-block iff it differs from i-1.  The gate above
     * rejected any null/NaN, so numeric_key_word's NaN branch is unreachable
     * here and its equality is exact for every accepted type.  Used by both the
     * count and the fill loop so they cannot drift out of sync. */
    #define PART_NEW_BLOCK(i) \
        (numeric_key_word(base, v->type, (i)) != numeric_key_word(base, v->type, (i)-1))

    /* Count runs of equal values. */
    int64_t nparts = (n > 0) ? 1 : 0;
    for (int64_t i = 1; i < n; i++)
        if (PART_NEW_BLOCK(i))
            nparts++;

    int64_t cap = nparts > 0 ? nparts : 1;
    ray_t* starts = ray_vec_new(RAY_I64, cap);
    ray_t* lens   = ray_vec_new(RAY_I64, cap);
    ray_t* keys   = ray_vec_new(v->type, cap);
    if (RAY_IS_ERR(starts) || RAY_IS_ERR(lens) || RAY_IS_ERR(keys)) {
        if (!RAY_IS_ERR(starts)) ray_release(starts);
        if (!RAY_IS_ERR(lens))   ray_release(lens);
        if (!RAY_IS_ERR(keys))   ray_release(keys);
        return ray_error("oom", NULL);
    }
    starts->len = lens->len = keys->len = nparts;
    int64_t* st = (int64_t*)ray_data(starts);
    int64_t* ln = (int64_t*)ray_data(lens);
    uint8_t* kb = (uint8_t*)ray_data(keys);

    int64_t p = 0, run_start = 0;
    for (int64_t i = 1; i <= n; i++) {
        bool boundary = (i == n) || PART_NEW_BLOCK(i);
        if (boundary && n > 0) {
            st[p] = run_start;
            ln[p] = i - run_start;
            memcpy(kb + (size_t)p*es, base + (size_t)run_start*es, (size_t)es);
            p++;
            run_start = i;
        }
    }
    #undef PART_NEW_BLOCK

    ray_t* idx = ray_index_alloc(RAY_IDX_PART, v->type, n);
    if (!idx || RAY_IS_ERR(idx)) {
        ray_release(starts); ray_release(lens); ray_release(keys);
        return idx ? idx : ray_error("oom", NULL);
    }
    ray_index_t* ix = ray_index_payload(idx);
    ix->u.part.keys    = keys;
    ix->u.part.starts  = starts;
    ix->u.part.lens    = lens;
    ix->u.part.n_parts = nparts;
    return attach_finalize(v, idx);
}

/* A q parted column holds one contiguous run per key, in any order. When
 * runs are sparse, verify the run starts and retain only the run directory.
 * Dense and unsupported inputs decline to q's regular verification and hash. */
ray_t* ray_index_try_part_runs(ray_t** vp) {
    ray_t* v = *vp;
    int8_t t = v->type;
    int64_t n = v->len;
    if (!int_elem_size(t) || t == RAY_ENUM || n < 256 || v->mmod == 3 ||
        (v->attrs & (RAY_ATTR_SLICE | RAY_ATTR_ARENA))) return NULL;

    const uint8_t* base = (const uint8_t*)ray_data(v);
    int64_t key = hash_col_read_i64(base, t, 0);
    int64_t nr = 1;
    for (int64_t i = 1; i < n; i++) {
        int64_t next = hash_col_read_i64(base, t, i);
        if (next != key && ++nr > n / 64) return NULL;
        key = next;
    }

    ray_part_run_t* parts = (ray_part_run_t*)ray_alloc_raw((size_t)nr * sizeof(*parts));
    if (!parts) return ray_error("oom", NULL);
    key = hash_col_read_i64(base, t, 0);
    int64_t start = 0, run = 0;
    for (int64_t i = 1; i < n; i++) {
        int64_t next = hash_col_read_i64(base, t, i);
        if (next == key) continue;
        parts[run++] = (ray_part_run_t){key, start, i - start};
        key = next;
        start = i;
    }
    parts[run] = (ray_part_run_t){key, start, n - start};
    ray_t* idx = ray_index_alloc(RAY_IDX_PART, t, n);
    if (!idx || RAY_IS_ERR(idx)) {
        ray_free_raw(parts);
        return idx ? idx : ray_error("oom", NULL);
    }
    ray_index_t* ix = ray_index_payload(idx);
    ray_t* e = part_fill_runs(ix, t, parts, nr);
    ray_free_raw(parts);
    if (e) { ray_release(idx); return e; }
    ix->markers = RAY_MARK_PARTED;
    ix->part_verified = true;
    ray_t* out = ray_index_attach_built(vp, idx);
    if (!out || RAY_IS_ERR(out)) ray_release(idx);
    return out ? out : ray_error("oom", NULL);
}

/* --------------------------------------------------------------------------
 * Codes index — row lists direct-addressed by the parent's own ids
 *
 * Layout in idxop.h (the codes arm).  The build is one pass per stage over
 * the ids, read at the vector's width, and doubles as the layout's verify:
 * UNIQUE fails on a second row for an id, PARTED on an id whose run resumes.
 * -------------------------------------------------------------------------- */

ray_t* ray_index_attach_codes(ray_t** vp, ray_codes_layout_t layout) {
    int per_id = (int)layout;
    if (per_id < RAY_CODES_UNIQUE || per_id > RAY_CODES_GROUPED) return ray_error("domain", "codes: invalid layout");
    ray_t* v = prepare_attach_ex(vp, "codes", RAY_SYM);
    if (RAY_IS_ERR(v)) return v;
    if (v->type != RAY_SYM)
        return ray_error("nyi", "codes: symbol vectors only (got type %d)", (int)v->type);

    int64_t n = v->len;
    const void* data = ray_data(v);
    uint8_t at = v->attrs;
    int64_t max_id = -1, dc = ray_sym_domain_count(ray_sym_vec_domain(v));
    for (int64_t i = 0; i < n; i++) {
        int64_t id = ray_read_sym(data, i, RAY_SYM, at);
        if (id < 0 || id >= dc)               /* bounds the directory: no id, no page */
            return ray_error("domain", "codes: id %lld at row %lld outside the domain", (long long)id, (long long)i);
        if (id > max_id) max_id = id;
    }
    int64_t n_dir = max_id < 0 ? 0 : (max_id >> RAY_CODES_PAGE_LOG2) + 1;
    ray_t* dir = i64_zeroed(n_dir);
    if (!dir || RAY_IS_ERR(dir)) return dir ? dir : ray_error("oom", NULL);
    int64_t* d = (int64_t*)ray_data(dir);
    for (int64_t i = 0; i < n; i++)
        d[ray_read_sym(data, i, RAY_SYM, at) >> RAY_CODES_PAGE_LOG2] = 1;
    int64_t n_slots = 0;
    for (int64_t p = 0; p < n_dir; p++)
        if (d[p]) { d[p] = 1 + n_slots; n_slots += RAY_CODES_PAGE * per_id; }
    ray_t* slots = i64_zeroed(n_slots);
    ray_t* next  = layout == RAY_CODES_GROUPED ? i64_zeroed(n) : NULL;
    if (!slots || RAY_IS_ERR(slots) || (layout == RAY_CODES_GROUPED && (!next || RAY_IS_ERR(next)))) {
        ray_release(dir);
        if (slots && !RAY_IS_ERR(slots)) ray_release(slots);
        if (next && !RAY_IS_ERR(next)) ray_release(next);
        return ray_error("oom", NULL);
    }
    int64_t* sl = (int64_t*)ray_data(slots);
    int64_t* nx = next ? (int64_t*)ray_data(next) : NULL;
    for (int64_t i = 0; i < n; i++) {
        int64_t id = ray_read_sym(data, i, RAY_SYM, at);
        int64_t* s = sl + (d[id >> RAY_CODES_PAGE_LOG2] - 1) + (id & (RAY_CODES_PAGE - 1)) * per_id;
        bool ok = true;
        if (layout == RAY_CODES_UNIQUE) { ok = s[0] == 0; s[0] = i + 1; }
        else if (layout == RAY_CODES_PARTED) {
            if (s[0] == 0) { s[0] = i + 1; s[1] = 1; }
            else if (s[0] - 1 + s[1] == i) s[1]++;
            else ok = false;
        } else {
            if (s[0] == 0) { s[0] = s[1] = i + 1; s[2] = 1; }
            else { nx[s[1] - 1] = i + 1; s[1] = i + 1; s[2]++; }
        }
        if (!ok) {
            ray_release(dir); ray_release(slots);
            return ray_error("domain", "codes: layout %d violated at row %lld", per_id, (long long)i);
        }
    }
    ray_t* idx = ray_index_alloc(RAY_IDX_CODES, v->type, n);
    if (!idx || RAY_IS_ERR(idx)) {
        ray_release(dir); ray_release(slots);
        if (next) ray_release(next);
        return idx ? idx : ray_error("oom", NULL);
    }
    ray_index_t* ix = ray_index_payload(idx);
    ix->u.codes.dir    = dir;
    ix->u.codes.slots  = slots;
    ix->u.codes.next   = next;
    ix->u.codes.layout = (uint8_t)layout;
    return attach_finalize(v, idx);
}

int64_t ray_index_sym_key(ray_t* col, int64_t runtime_id) {
    struct ray_sym_domain_s* dom = ray_sym_vec_domain(col);
    if (dom == ray_sym_runtime_domain()) return runtime_id;
    ray_t* s = ray_sym_str(runtime_id);                    /* borrowed */
    return s ? ray_sym_domain_find(dom, ray_str_ptr(s), ray_str_len(s)) : -1;
}

/* The slots of `id`, or NULL when no row carries it. */
static const int64_t* codes_slots(const ray_index_t* ix, int64_t id) {
    if (id < 0) return NULL;
    int64_t p = id >> RAY_CODES_PAGE_LOG2;
    if (p >= ix->u.codes.dir->len) return NULL;
    int64_t base = ((const int64_t*)ray_data(ix->u.codes.dir))[p];
    if (!base) return NULL;
    const int64_t* s = (const int64_t*)ray_data(ix->u.codes.slots) + (base - 1)
                     + (id & (RAY_CODES_PAGE - 1)) * ix->u.codes.layout;
    return s[0] ? s : NULL;
}

/* Returns the row count of `id`; when `out` is given, also copies that many row ids into it, ascending. */
static int64_t codes_copy_rows(const ray_index_t* ix, int64_t id, int64_t* out) {
    const int64_t* s = codes_slots(ix, id);
    if (!s) return 0;
    switch (ix->u.codes.layout) {
    case RAY_CODES_UNIQUE: if (out) out[0] = s[0] - 1; return 1;
    case RAY_CODES_PARTED: if (out) for (int64_t k = 0; k < s[1]; k++) out[k] = s[0] - 1 + k; return s[1];
    default: {
        const int64_t* nx = (const int64_t*)ray_data(ix->u.codes.next);
        if (out) for (int64_t r = s[0] - 1, k = 0; r >= 0; r = nx[r] - 1) out[k++] = r;
        return s[2];
    }
    }
}

static ray_t* codes_eq_rowsel(ray_t* col, int64_t key, int64_t limit) {
    if (!idx_fresh(col, RAY_IDX_CODES)) return NULL;
    ray_index_t* ix = ray_index_payload(col->index);
    int64_t m = codes_copy_rows(ix, key, NULL);
    if (m > limit) return NULL;
    if (m == 0) return rowsel_from_sorted_ids(col->len, NULL, 0);
    ray_t* buf = ray_alloc(m * (int64_t)sizeof(int64_t));
    if (!buf) return NULL;
    codes_copy_rows(ix, key, (int64_t*)ray_data(buf));
    ray_t* block = rowsel_from_sorted_ids(col->len, (const int64_t*)ray_data(buf), m);
    ray_release(buf);
    return block;
}

/* Cell i of a SYM set vector as an id in `col`'s domain (-1 = absent): a cell is a
 * position in the SET's own domain, which need not be the column's or the runtime's. */
static int64_t codes_set_key(ray_t* col, ray_t* set_vec, int64_t i) {
    int64_t pos = ray_read_sym(ray_data(set_vec), i, RAY_SYM, set_vec->attrs);
    struct ray_sym_domain_s* sd = ray_sym_vec_domain(set_vec);
    if (sd == ray_sym_runtime_domain()) return ray_index_sym_key(col, pos);
    if (sd == ray_sym_vec_domain(col)) return pos;
    ray_t* str = ray_sym_domain_str(sd, pos);                             /* borrowed */
    return str ? ray_sym_domain_find(ray_sym_vec_domain(col), ray_str_ptr(str), ray_str_len(str)) : -1;
}

/* Sift entry i down a min-heap of n (next row, cursor) pairs, ordered by next row. */
static void codes_heap_sift_down(int64_t* head, int64_t* cur, int64_t n, int64_t i) {
    for (;;) {
        int64_t m = i, l = 2 * i + 1, r = l + 1;
        if (l < n && head[l] < head[m]) m = l;
        if (r < n && head[r] < head[m]) m = r;
        if (m == i) return;
        int64_t h = head[i], c = cur[i];
        head[i] = head[m]; cur[i] = cur[m];
        head[m] = h; cur[m] = c;
        i = m;
    }
}

/* IN over a CODES column: the set's symbols resolve to ids, each id's rows are already ascending, so the union is a
 * k-way merge through a min-heap of the k cursors, O(matches * log k) — no hashing, no sort.  Each id's count is
 * known before a row is copied, and the merge costs each row about one sift step per bit of k, so a lookup whose
 * rows times that bit width pass limit declines.  The per-key arrays sit on the stack, so k is capped; 64 is an
 * unbenchmarked cap (six stack arrays, 3 KiB), sets past it take the scan. */
#define CODES_IN_STACK_KEYS 64
static ray_t* codes_in_rowsel(ray_t* col, ray_t* set_vec, int64_t limit) {
    if (!set_vec || RAY_IS_ERR(set_vec) || set_vec->type != RAY_SYM) return NULL;
    if (set_vec->len > CODES_IN_STACK_KEYS) return NULL;
    ray_index_t* ix = ray_index_payload(col->index);
    int64_t n = col->len, ids[CODES_IN_STACK_KEYS], cnt[CODES_IN_STACK_KEYS], ku = 0, total = 0;
    for (int64_t i = 0; i < set_vec->len; i++) {
        int64_t id = codes_set_key(col, set_vec, i);
        int64_t j = 0;
        while (j < ku && ids[j] != id) j++;
        if (j < ku) continue;
        int64_t c = codes_copy_rows(ix, id, NULL);
        if (c == 0) continue;
        ids[ku] = id; cnt[ku] = c; ku++; total += c;
    }
    if (total > 0 && total * (64 - __builtin_clzll((uint64_t)ku)) > limit) return NULL;
    if (total == 0) return rowsel_from_sorted_ids(n, NULL, 0);
    ray_t* runs = ray_alloc(total * (int64_t)sizeof(int64_t));
    ray_t* out  = ku > 1 ? ray_alloc(total * (int64_t)sizeof(int64_t)) : NULL;
    if (!runs || (ku > 1 && !out)) { if (runs) ray_release(runs); return NULL; }
    int64_t* rb = (int64_t*)ray_data(runs);
    int64_t off[CODES_IN_STACK_KEYS], end[CODES_IN_STACK_KEYS], head[CODES_IN_STACK_KEYS], cur[CODES_IN_STACK_KEYS];
    for (int64_t j = 0, o = 0; j < ku; j++) {
        off[j] = o; end[j] = o + cnt[j];
        codes_copy_rows(ix, ids[j], rb + o);
        head[j] = rb[o]; cur[j] = j;
        o = end[j];
    }
    const int64_t* rows = rb;
    if (ku > 1) {
        int64_t* ob = (int64_t*)ray_data(out);
        int64_t hn = ku;
        for (int64_t i = hn / 2 - 1; i >= 0; i--) codes_heap_sift_down(head, cur, hn, i);
        for (int64_t k = 0; k < total; k++) {
            int64_t j = cur[0];
            ob[k] = head[0];
            if (++off[j] < end[j]) head[0] = rb[off[j]];
            else { hn--; head[0] = head[hn]; cur[0] = cur[hn]; }
            codes_heap_sift_down(head, cur, hn, 0);
        }
        rows = ob;
    }
    ray_t* block = rowsel_from_sorted_ids(n, rows, total);
    ray_release(runs);
    if (out) ray_release(out);
    return block;
}

/* The children a CODES write touches, copied first where a clone still shares them. */
static bool codes_own(ray_index_t* ix) {
    return own_child(&ix->u.codes.dir) && own_child(&ix->u.codes.slots) &&
           (!ix->u.codes.next || own_child(&ix->u.codes.next));
}

/* The writable slots of row i's id in v, its page allocated as the build would have; NULL for an id outside v's
 * domain, or OOM. */
static int64_t* codes_slots_at(ray_index_t* ix, ray_t* v, int64_t i, int64_t limit) {
    int64_t id = ray_read_sym(ray_data(v), i, RAY_SYM, v->attrs);
    if (id < 0 || id >= limit) return NULL;
    int64_t p = id >> RAY_CODES_PAGE_LOG2;
    while (ix->u.codes.dir->len <= p)
        if (!i64_push(&ix->u.codes.dir, 0)) return NULL;
    int64_t* d = (int64_t*)ray_data(ix->u.codes.dir);
    if (!d[p]) {
        d[p] = 1 + ix->u.codes.slots->len;
        for (int64_t k = 0; k < RAY_CODES_PAGE * ix->u.codes.layout; k++)
            if (!i64_push(&ix->u.codes.slots, 0)) return NULL;
    }
    return (int64_t*)ray_data(ix->u.codes.slots) + (d[p] - 1) + (id & (RAY_CODES_PAGE - 1)) * ix->u.codes.layout;
}

/* Rows [from, len) of v into the CODES index: UNIQUE sets the first-row slot (taken -> 0, a duplicate), GROUPED
 * links onto the tail.  PARTED is not extendable (-1). */
static int codes_extend(ray_index_t* ix, ray_t* v, int64_t from) {
    int per_id = ix->u.codes.layout;
    if (per_id == RAY_CODES_PARTED || !codes_own(ix)) return -1;
    /* codes_own made the links private. When the run fits, start all new
     * chains empty together. Otherwise let i64_push grow them as usual. */
    bool padded = per_id == RAY_CODES_GROUPED && ray_vec_try_pad_i64(ix->u.codes.next, v->len - from);
    /* The input already holds all its ids. Snapshot the bound once instead
     * of locking the symbol table for every row. */
    int64_t limit = ray_sym_domain_count(ray_sym_vec_domain(v));
    for (int64_t i = from; i < v->len; i++) {
        int64_t* s = codes_slots_at(ix, v, i, limit);
        if (!s) return -1;
        if (per_id == RAY_CODES_UNIQUE) {
            if (s[0]) return 0;
            s[0] = i + 1;
            continue;
        }
        if (!padded && !i64_push(&ix->u.codes.next, 0)) return -1;
        int64_t* nx = (int64_t*)ray_data(ix->u.codes.next);
        if (s[0] == 0) { s[0] = s[1] = i + 1; s[2] = 1; }
        else { nx[s[1] - 1] = i + 1; s[1] = i + 1; s[2]++; }
    }
    return 1;
}

/* idx, a block already detached from vec, when it was built for old_len rows of vec's type and is a kind a write
 * can follow (HASH, ITEMS, CODES over vec's domain); else NULL. */
static ray_index_t* detached_for(ray_t* idx, ray_t* vec, int64_t old_len) {
    if (!idx || RAY_IS_ERR(idx) || idx->type != RAY_INDEX || !vec || RAY_IS_ERR(vec) ||
        (!ray_is_vec(vec) && vec->type != RAY_LIST))
        return NULL;
    ray_index_t* ix = ray_index_payload(idx);
    if (ix->parent_type != vec->type || ix->built_for_len != old_len || old_len > vec->len) return NULL;
    if (ix->kind == RAY_IDX_HASH || ix->kind == RAY_IDX_ITEMS) return ix;
    return ix->kind == RAY_IDX_CODES && saved_sym_domain(ix) == ray_sym_vec_domain(vec) ? ix : NULL;
}

/* The snapshot was the parent the block came off; the attach takes a fresh one. */
static void detached_ready(ray_index_t* ix) {
    ray_index_release_saved(ix);
    memset(ix->saved_aux, 0, 16);
    ix->saved_attrs = 0;
}

int ray_index_extend(ray_t* idx, ray_t* vec, int64_t old_len) {
    ray_index_t* ix = detached_for(idx, vec, old_len);
    if (!ix) return -1;
    int r = ix->kind == RAY_IDX_CODES ? codes_extend(ix, vec, old_len) : hash_extend(ix, vec, old_len);
    if (r != 1) return r;
    ix->built_for_len = vec->len;
    detached_ready(ix);
    return 1;
}

/* --------------------------------------------------------------------------
 * Rewrite: one row's key changed in place.  Each step keeps the orders every consult reads: a bucket chain
 * descends, a CODES chain ascends under its head, tail and count, and the first list ascends, holding each key's
 * lowest row.  What a build would not leave stays harmless: an emptied CODES page, an `enums` mark outliving its
 * enumeration.
 * -------------------------------------------------------------------------- */

/* Where row r sits in the ascending first list f, or where it would go. */
static int64_t first_pos(ray_t* f, int64_t r) {
    const int64_t* d = (const int64_t*)ray_data(f);
    int64_t lo = 0, hi = f->len;
    while (lo < hi) {
        int64_t m = lo + (hi - lo) / 2;
        if (d[m] < r) lo = m + 1; else hi = m;
    }
    return lo;
}

/* A key's first row moves from `out` to `in`; -1 is a key that leaves, or arrives. */
static bool first_move(ray_t** pf, int64_t out, int64_t in) {
    if (!*pf || out == in) return true;
    if (!own_child(pf)) return false;
    if (out >= 0) {
        int64_t* d = (int64_t*)ray_data(*pf);
        int64_t k = first_pos(*pf, out);
        memmove(d + k, d + k + 1, (size_t)((*pf)->len - k - 1) * sizeof(int64_t));
        (*pf)->len--;
    }
    if (in < 0) return true;
    int64_t k = first_pos(*pf, in);
    if (!i64_push(pf, in)) return false;
    int64_t* d = (int64_t*)ray_data(*pf);
    memmove(d + k + 1, d + k, (size_t)((*pf)->len - k - 1) * sizeof(int64_t));
    d[k] = in;
    return true;
}

/* Does a row of the chain from r down hold row i's key? */
static bool chain_holds(const ray_index_t* ix, ray_t* v, int64_t r, int64_t i, uint64_t kw) {
    const int64_t* chn = (const int64_t*)ray_data(ix->u.hash.chain);
    const uint8_t* base = (const uint8_t*)ray_data(v);
    for (; r >= 0; r = chn[r] - 1)
        if (rows_match(ix, v, base, r, i, kw)) return true;
    return false;
}

/* Row i out of its bucket under the key it holds now; when no lower row holds that key, its lowest row above i
 * (`above`) takes over as the key's first. */
static bool hash_unlink(ray_index_t* ix, ray_t* v, int64_t i) {
    if (row_keyless(v, i)) return true;
    if (!own_child(&ix->u.hash.table) || !own_child(&ix->u.hash.chain)) return false;
    const uint8_t* base = (const uint8_t*)ray_data(v);
    int64_t* chn = (int64_t*)ray_data(ix->u.hash.chain);
    uint64_t kw = row_key_word(v, base, i);
    int64_t* at = (int64_t*)ray_data(ix->u.hash.table) + (mix64(kw) & ray_index_hash_mask(ix));
    int64_t above = -1;
    for (; *at && *at - 1 != i; at = &chn[*at - 1])
        if (rows_match(ix, v, base, *at - 1, i, kw)) above = *at - 1;
    if (!*at) return false;
    *at = chn[i];
    chn[i] = 0;
    ix->u.hash.n_keys--;
    return chain_holds(ix, v, *at - 1, i, kw) || first_move(&ix->u.hash.first, i, above);
}

/* Row i into its bucket under the key it holds now, below every higher row; it is the key's first row unless a
 * lower one holds the key. */
static bool hash_link(ray_index_t* ix, ray_t* v, int64_t i) {
    if (row_keyless(v, i)) return true;
    if ((uint64_t)(ix->u.hash.n_keys + 1) * 100 > (ray_index_hash_mask(ix) + 1) * HASH_LOAD_MAX_PCT) return false;
    if (!own_child(&ix->u.hash.table) || !own_child(&ix->u.hash.chain)) return false;
    const uint8_t* base = (const uint8_t*)ray_data(v);
    int64_t* chn = (int64_t*)ray_data(ix->u.hash.chain);
    uint64_t kw = row_key_word(v, base, i);
    if (v->type == RAY_LIST && ray_item_has_enum(((ray_t* const*)base)[i])) ix->u.hash.enums = true;
    int64_t* at = (int64_t*)ray_data(ix->u.hash.table) + (mix64(kw) & ray_index_hash_mask(ix));
    int64_t above = -1;
    for (; *at && *at - 1 > i; at = &chn[*at - 1])
        if (rows_match(ix, v, base, *at - 1, i, kw)) above = *at - 1;
    chn[i] = *at;
    *at = i + 1;
    ix->u.hash.n_keys++;
    return chain_holds(ix, v, chn[i] - 1, i, kw) || first_move(&ix->u.hash.first, above, i);
}

/* Row i out of its id's chain, mending head, tail and count. */
static bool codes_unlink(ray_index_t* ix, ray_t* v, int64_t i) {
    int64_t* s = codes_own(ix) ? codes_slots_at(ix, v, i, ray_sym_domain_count(ray_sym_vec_domain(v))) : NULL;
    if (!s) return false;
    int64_t* nx = (int64_t*)ray_data(ix->u.codes.next);
    int64_t prev = -1, r = s[0] - 1;
    for (; r >= 0 && r != i; r = nx[r] - 1) prev = r;
    if (r < 0) return false;
    if (prev < 0) s[0] = nx[i]; else nx[prev] = nx[i];
    if (s[1] == i + 1) s[1] = prev + 1;
    s[2]--;
    nx[i] = 0;
    return true;
}

/* Row i into its id's chain, after every lower row. */
static bool codes_link(ray_index_t* ix, ray_t* v, int64_t i) {
    int64_t* s = codes_own(ix) ? codes_slots_at(ix, v, i, ray_sym_domain_count(ray_sym_vec_domain(v))) : NULL;
    if (!s) return false;
    int64_t* nx = (int64_t*)ray_data(ix->u.codes.next);
    int64_t prev = -1, r = s[0] - 1;
    for (; r >= 0 && r < i; r = nx[r] - 1) prev = r;
    nx[i] = r + 1;
    if (prev < 0) s[0] = i + 1; else nx[prev] = i + 1;
    if (r < 0) s[1] = i + 1;
    s[2]++;
    return true;
}

/* The block a rewrite can follow: a grouped one, built for vec, with row inside it. */
static ray_index_t* rewrite_block(ray_t* idx, ray_t* vec, int64_t row) {
    ray_index_t* ix = vec && row >= 0 && row < vec->len ? detached_for(idx, vec, vec->len) : NULL;
    if (!ix || (ix->markers & RAY_MARK_UNIQUE)) return NULL;
    return ix->kind != RAY_IDX_CODES || ix->u.codes.layout == RAY_CODES_GROUPED ? ix : NULL;
}

int ray_index_unlink(ray_t* idx, ray_t* vec, int64_t row) {
    ray_index_t* ix = rewrite_block(idx, vec, row);
    if (!ix) return -1;
    return (ix->kind == RAY_IDX_CODES ? codes_unlink(ix, vec, row) : hash_unlink(ix, vec, row)) ? 1 : -1;
}

int ray_index_link(ray_t* idx, ray_t* vec, int64_t row) {
    ray_index_t* ix = rewrite_block(idx, vec, row);
    if (!ix || !(ix->kind == RAY_IDX_CODES ? codes_link(ix, vec, row) : hash_link(ix, vec, row))) return -1;
    detached_ready(ix);
    return 1;
}

/* --------------------------------------------------------------------------
 * Detach (drop)
 *
 * Restore the parent's 16-byte aux union from the saved snapshot, then
 * release the index ray_t.  The release path of RAY_INDEX would otherwise
 * also try to release the saved-aux pointers, so we clear the saved
 * snapshot and saved_attrs first to neutralize that — ownership is moving
 * back to the parent.
 * -------------------------------------------------------------------------- */

ray_t* ray_index_drop(ray_t** vp) {
    if (!vp || !*vp || RAY_IS_ERR(*vp)) return *vp;
    ray_t* v = *vp;
    if (!(v->attrs & RAY_ATTR_HAS_INDEX)) return v;

    /* Detach mutates the parent in place; require sole ownership. */
    v = ray_cow(v);
    if (!v || RAY_IS_ERR(v)) { *vp = v; return v; }
    *vp = v;

    /* After ray_cow, *vp may be a freshly copied block.  In ray_alloc_copy,
     * the index pointer was retained by ray_retain_owned_refs (via the
     * RAY_ATTR_HAS_INDEX branch we add in heap.c), so v->index here is
     * still the live, owned index ray_t. */
    ray_t* idx = v->index;
    ray_index_t* ix = ray_index_payload(idx);

    /* Shared-index case: another vec may share this RAY_INDEX block via
     * ray_alloc_copy (rc>1).  Don't clobber the snapshot in that case —
     * the other holder still reads it.  See vec_drop_index_inplace for
     * the same pattern. */
    bool shared = ray_atomic_load(&idx->rc) > 1;
    if (shared) {
        ray_index_retain_saved(ix);
    }
    memcpy(v->aux, ix->saved_aux, 16);
    if (!shared) {
        memset(ix->saved_aux, 0, 16);
        ix->saved_attrs = 0;
    }

    /* Restore parent attrs.  HAS_NULLS was preserved through the
     * attachment so it needs no restoration. */
    v->attrs &= (uint8_t)~RAY_ATTR_HAS_INDEX;

    /* Release the index.  Per-kind children are released by the RAY_INDEX
     * branch of ray_release_owned_refs (added in heap.c). */
    ray_release(idx);
    return v;
}

/* --------------------------------------------------------------------------
 * Info
 * -------------------------------------------------------------------------- */

static const char* kind_name(ray_idx_kind_t k) {
    switch (k) {
    case RAY_IDX_HASH:       return "hash";
    case RAY_IDX_SORT:       return "sort";
    case RAY_IDX_ZONE:       return "zone";
    case RAY_IDX_BLOOM:      return "bloom";
    case RAY_IDX_CHUNK_ZONE: return "chunk_zone";
    case RAY_IDX_PART:       return "part";
    case RAY_IDX_DICT:       return "dict";
    case RAY_IDX_CODES:      return "codes";
    case RAY_IDX_ITEMS:      return "items";
    default:                 return "none";
    }
}

static ray_t* dict_append_sym_i64(ray_t** keys, ray_t** vals, const char* k, int64_t n) {
    int64_t kid = ray_sym_intern(k, strlen(k));
    *keys = ray_vec_append(*keys, &kid);
    if (RAY_IS_ERR(*keys)) return *keys;
    ray_t* nv = ray_i64(n);
    *vals = ray_list_append(*vals, nv);
    ray_release(nv);
    return *vals;
}

static ray_t* dict_append_sym_sym(ray_t** keys, ray_t** vals, const char* k, const char* s) {
    int64_t kid = ray_sym_intern(k, strlen(k));
    *keys = ray_vec_append(*keys, &kid);
    if (RAY_IS_ERR(*keys)) return *keys;
    int64_t sid = ray_sym_intern(s, strlen(s));
    ray_t* sv = ray_sym(sid);
    *vals = ray_list_append(*vals, sv);
    ray_release(sv);
    return *vals;
}

ray_t* ray_index_info(ray_t* v) {
    if (!ray_index_has(v)) return RAY_NULL_OBJ;
    ray_index_t* ix = ray_index_payload(v->index);

    ray_t* keys = ray_sym_vec_new(RAY_SYM_W64, 8);
    if (RAY_IS_ERR(keys)) return keys;
    ray_t* vals = ray_list_new(8);
    if (RAY_IS_ERR(vals)) { ray_release(keys); return vals; }

    ray_t* r;
    r = dict_append_sym_sym(&keys, &vals, "kind", kind_name((ray_idx_kind_t)ix->kind));
    if (RAY_IS_ERR(r)) goto fail;
    r = dict_append_sym_i64(&keys, &vals, "length", ix->built_for_len);
    if (RAY_IS_ERR(r)) goto fail;
    r = dict_append_sym_i64(&keys, &vals, "parent_type", (int64_t)ix->parent_type);
    if (RAY_IS_ERR(r)) goto fail;
    r = dict_append_sym_i64(&keys, &vals, "saved_attrs", (int64_t)ix->saved_attrs);
    if (RAY_IS_ERR(r)) goto fail;

    switch ((ray_idx_kind_t)ix->kind) {
    case RAY_IDX_ZONE:
        if (ix->parent_type == RAY_F32 || ix->parent_type == RAY_F64) {
            int64_t kmin = ray_sym_intern("min", 3);
            keys = ray_vec_append(keys, &kmin);
            ray_t* mn = ray_f64(ix->u.zone.min_f);
            vals = ray_list_append(vals, mn); ray_release(mn);
            int64_t kmax = ray_sym_intern("max", 3);
            keys = ray_vec_append(keys, &kmax);
            ray_t* mx = ray_f64(ix->u.zone.max_f);
            vals = ray_list_append(vals, mx); ray_release(mx);
        } else {
            r = dict_append_sym_i64(&keys, &vals, "min", ix->u.zone.min_i);
            if (RAY_IS_ERR(r)) goto fail;
            r = dict_append_sym_i64(&keys, &vals, "max", ix->u.zone.max_i);
            if (RAY_IS_ERR(r)) goto fail;
        }
        r = dict_append_sym_i64(&keys, &vals, "n_nulls", ix->u.zone.n_nulls);
        if (RAY_IS_ERR(r)) goto fail;
        break;
    case RAY_IDX_HASH: case RAY_IDX_ITEMS:
        r = dict_append_sym_i64(&keys, &vals, "capacity", (int64_t)(ray_index_hash_mask(ix) + 1));
        if (RAY_IS_ERR(r)) goto fail;
        r = dict_append_sym_i64(&keys, &vals, "n_keys",   ix->u.hash.n_keys);
        if (RAY_IS_ERR(r)) goto fail;
        break;
    case RAY_IDX_SORT:
        r = dict_append_sym_i64(&keys, &vals, "perm_len",
                                ix->u.sort.perm ? ix->u.sort.perm->len : 0);
        if (RAY_IS_ERR(r)) goto fail;
        break;
    case RAY_IDX_BLOOM:
        r = dict_append_sym_i64(&keys, &vals, "m_bits", (int64_t)(ix->u.bloom.m_mask + 1));
        if (RAY_IS_ERR(r)) goto fail;
        r = dict_append_sym_i64(&keys, &vals, "k", (int64_t)ix->u.bloom.k);
        if (RAY_IS_ERR(r)) goto fail;
        r = dict_append_sym_i64(&keys, &vals, "n_keys", ix->u.bloom.n_keys);
        if (RAY_IS_ERR(r)) goto fail;
        break;
    case RAY_IDX_CHUNK_ZONE:
        r = dict_append_sym_i64(&keys, &vals, "n_chunks",
                                (int64_t)ix->u.chunk_zone.n_chunks);
        if (RAY_IS_ERR(r)) goto fail;
        r = dict_append_sym_i64(&keys, &vals, "chunk_log2",
                                (int64_t)ix->u.chunk_zone.chunk_log2);
        if (RAY_IS_ERR(r)) goto fail;
        break;
    case RAY_IDX_PART:
        r = dict_append_sym_i64(&keys, &vals, "n_parts", ix->u.part.n_parts);
        if (RAY_IS_ERR(r)) goto fail;
        break;
    case RAY_IDX_DICT:
        r = dict_append_sym_i64(&keys, &vals, "n_distinct", ix->u.dict.n_distinct);
        if (RAY_IS_ERR(r)) goto fail;
        break;
    case RAY_IDX_CODES:
        r = dict_append_sym_i64(&keys, &vals, "layout", (int64_t)ix->u.codes.layout);
        if (RAY_IS_ERR(r)) goto fail;
        r = dict_append_sym_i64(&keys, &vals, "n_pages",
                                ix->u.codes.slots->len / (RAY_CODES_PAGE * ix->u.codes.layout));
        if (RAY_IS_ERR(r)) goto fail;
        break;
    case RAY_IDX_NONE:
        break;
    }

    return ray_dict_new(keys, vals);

fail:
    if (!RAY_IS_ERR(keys)) ray_release(keys);
    if (!RAY_IS_ERR(vals)) ray_release(vals);
    return r;
}

/* --------------------------------------------------------------------------
 * Rayfall builtins (registered from src/lang/eval.c)
 * -------------------------------------------------------------------------- */

/* Common entry shape: take a borrowed ref, return an owning ref of the
 * (possibly COW-copied) parent.  See heap.c:ray_release on rc transfer. */
static ray_t* attach_via(ray_t* v, ray_t* (*fn)(ray_t**)) {
    if (!v || RAY_IS_ERR(v)) return v;
    ray_t* w = v;
    ray_retain(w);
    ray_t* r = fn(&w);
    if (RAY_IS_ERR(r)) { ray_release(w); return r; }
    return w;
}

ray_t* ray_idx_zone_fn (ray_t* v) { return attach_via(v, ray_index_attach_zone);  }
ray_t* ray_idx_hash_fn (ray_t* v) { return attach_via(v, ray_index_attach_hash);  }
ray_t* ray_idx_sort_fn (ray_t* v) { return attach_via(v, ray_index_attach_sort);  }
ray_t* ray_idx_bloom_fn(ray_t* v) { return attach_via(v, ray_index_attach_bloom); }

ray_t* ray_idx_drop_fn(ray_t* v) {
    if (!v || RAY_IS_ERR(v)) return v;
    ray_t* w = v;
    ray_retain(w);
    ray_t* r = ray_index_drop(&w);
    if (RAY_IS_ERR(r)) { ray_release(w); return r; }
    return w;
}

ray_t* ray_idx_has_fn(ray_t* v) {
    return ray_bool(ray_index_has(v) ? 1 : 0);
}

ray_t* ray_idx_info_fn(ray_t* v) {
    return ray_index_info(v);
}

/* --------------------------------------------------------------------------
 * Semantic attributes — (.attr.*) family.  See docs spec
 * 2026-06-01-column-attributes-design.md.
 * -------------------------------------------------------------------------- */

/* Neutral marker-stamp primitive.  Attach a marker-only index block (kind NONE)
 * carrying `mark`, or fold `mark` into an already-attached (shared, post-cow)
 * block by cloning it first.  Carries NO attribute-name / verification policy —
 * pure mechanism; the q layer composes kdb `u#`/`p#` semantics on top of it (and
 * the rayfall-native float attr paths, which set the assertion without a
 * find-hash, use it too).  Borrows v (retains internally); returns an owning ref
 * of the COW'd parent. */
ray_t* ray_attr_stamp_marker(ray_t* v, uint8_t mark) {
    ray_retain(v);
    ray_t* w = ray_cow(v);
    if (!w || RAY_IS_ERR(w)) return w ? w : ray_error("oom", NULL);

    if (w->attrs & RAY_ATTR_HAS_INDEX) {
        /* Post-cow w->index is SHARED with the original (ray_cow retains the
         * block, it does not deep-copy it).  Clone it before mutating markers
         * so the original's block is untouched.  Then the clone is sole-owned. */
        ray_t* nb = ray_index_clone(w->index);
        if (!nb || RAY_IS_ERR(nb)) { ray_release(w); return nb ? nb : ray_error("oom", NULL); }
        ray_release(w->index);
        w->index = nb;
        ray_index_payload(nb)->markers |= mark;
        return w;
    }
    /* No backing index: attach a marker-only block (kind NONE). */
    ray_t* idx = ray_index_alloc(RAY_IDX_NONE, w->type, w->len);
    if (!idx || RAY_IS_ERR(idx)) { ray_release(w); return idx ? idx : ray_error("oom", NULL); }
    ray_index_payload(idx)->markers = mark;
    return attach_finalize(w, idx);
}

/* In-place twin of ray_attr_stamp_marker: no cow, so an mmap-lane column is
 * never copied off its map.  The caller either holds v exclusively (a fresh
 * append result, a just-born mapped header) or has VERIFIED the assertion, in
 * which case sharers seeing the marker is correct — it is true for them too.
 * Consumers never treat the block as a live accelerator (kind NONE). */
ray_t* ray_attr_mark_attach(ray_t* v, uint8_t mark) {
    if (!v || RAY_IS_ERR(v)) return v ? v : ray_error("type", "attr: null");
    if (v->attrs & RAY_ATTR_HAS_INDEX) {
        ray_t* nb = ray_index_clone(v->index);
        if (!nb || RAY_IS_ERR(nb)) { ray_release(v); return nb ? nb : ray_error("oom", NULL); }
        ray_release(v->index);
        v->index = nb;
        ray_index_payload(nb)->markers |= mark;
        return v;
    }
    ray_t* idx = ray_index_alloc(RAY_IDX_NONE, v->type, v->len);
    if (!idx || RAY_IS_ERR(idx)) { ray_release(v); return idx ? idx : ray_error("oom", NULL); }
    ray_index_payload(idx)->markers = mark;
    return attach_finalize(v, idx);
}

/* Neutral verification/classification wrappers exposed for the q layer to
 * compose kdb attribute policy without baking attribute-name or error-text
 * choices into the engine.  They carry NO policy — pure mechanism. */
bool ray_attr_verify_contiguous(const ray_t* v) { return vec_is_parted_contiguous(v); }
bool ray_attr_verify_ascending(const ray_t* v) { return vec_is_ascending(v); }
bool ray_attr_keyable(int8_t t) { return hash_elem_size(t) > 0; }

/* unique: verify distinctness, then set a block-resident marker bit.  If the
 * column already carries an index block, clone it (it is shared post-cow) and
 * mark the clone; otherwise attach a marker-only block (kind NONE). */
static ray_t* attr_set_unique(ray_t* v) {
    if (!v || RAY_IS_ERR(v)) return v ? v : ray_error("type", "attr: null");
    if (!ray_is_vec(v))
        return ray_error("type", "unique: attribute applies to vectors only");
    if (numeric_elem_size(v->type) == 0)
        return ray_error("nyi", "unique: only numeric vectors supported in v1 (type %d)", (int)v->type);
    if (v->attrs & RAY_ATTR_SLICE)
        return ray_error("type", "unique: cannot attribute a slice; materialize first");
    if (!vec_all_distinct(v))
        return ray_error("domain", "unique: column contains duplicate values");

    ray_retain(v);
    ray_t* w = ray_cow(v);
    if (!w || RAY_IS_ERR(w)) return w ? w : ray_error("oom", NULL);

    if (w->attrs & RAY_ATTR_HAS_INDEX) {
        /* Post-cow w->index is SHARED with the original (ray_cow retains the
         * block, it does not deep-copy it).  Clone it before mutating markers
         * so the original's block is untouched.  Then the clone is sole-owned. */
        ray_t* nb = ray_index_clone(w->index);
        if (!nb || RAY_IS_ERR(nb)) { ray_release(w); return nb ? nb : ray_error("oom", NULL); }
        ray_release(w->index);
        w->index = nb;
        ray_index_payload(nb)->markers |= RAY_MARK_UNIQUE;
        return w;
    }
    /* No backing index: attach a marker-only block (kind NONE). */
    ray_t* idx = ray_index_alloc(RAY_IDX_NONE, w->type, w->len);
    if (!idx || RAY_IS_ERR(idx)) { ray_release(w); return idx ? idx : ray_error("oom", NULL); }
    ray_index_payload(idx)->markers = RAY_MARK_UNIQUE;
    return attach_finalize(w, idx);
}

/* Build a backing index via `fn` (drop-and-rebuild through prepare_attach),
 * carrying any block-resident markers across the rebuild.  Used by grouped and
 * parted, which replace the backing index but must preserve markers such as
 * unique.  Only RAY_MARK_UNIQUE exists today; revisit the blanket carry if a
 * marker is ever added that should NOT survive replacing the backing index.
 * The sorted marker lives in attrs (not the block) and survives attach. */
static ray_t* attach_backing_index_carry_markers(ray_t* v, ray_t* (*fn)(ray_t**)) {
    uint8_t carry = (v && !RAY_IS_ERR(v) && ray_index_has(v))
                    ? ray_index_payload(v->index)->markers : 0;
    ray_t* w = attach_via(v, fn);
    if (w && !RAY_IS_ERR(w) && carry && (w->attrs & RAY_ATTR_HAS_INDEX))
        ray_index_payload(w->index)->markers |= carry;
    return w;
}

/* grouped == hash index. */
static ray_t* attr_set_grouped(ray_t* v) {
    return attach_backing_index_carry_markers(v, ray_index_attach_hash);
}

/* parted == contiguous ascending value-block index. */
static ray_t* attr_set_parted(ray_t* v) {
    return attach_backing_index_carry_markers(v, ray_index_attach_part);
}

/* Set the sorted marker after verifying.  Borrowed v in, owning ref out. */
static ray_t* attr_set_sorted(ray_t* v) {
    if (!v || RAY_IS_ERR(v)) return v ? v : ray_error("type", "attr: null");
    if (!ray_is_vec(v))
        return ray_error("type", "sorted: attribute applies to vectors only");
    if (numeric_elem_size(v->type) == 0 && v->type != RAY_GUID)
        return ray_error("nyi", "sorted: only numeric and guid vectors supported (type %d)",
                         (int)v->type);
    if (!vec_is_ascending(v))
        return ray_error("domain", "sorted: column is not in non-descending order");
    ray_retain(v);
    ray_t* w = ray_cow(v);
    if (!w || RAY_IS_ERR(w)) return w ? w : ray_error("oom", NULL);
    w->attrs |= RAY_ATTR_SORTED;
    return w;
}

/* (.attr.get v) -> symbol vector of attributes held (sorted, unique, grouped,
 * parted), or the empty symbol vector. */
ray_t* ray_attr_get_fn(ray_t* v) {
    if (!v || RAY_IS_ERR(v)) return v;
    ray_t* syms = ray_vec_new(RAY_SYM, 4);
    if (!syms || RAY_IS_ERR(syms)) return syms ? syms : ray_error("oom", NULL);
    syms->len = 0;
    int64_t* out = (int64_t*)ray_data(syms);
    if (ray_attr_is_sorted(v))
        out[syms->len++] = ray_sym_intern_runtime("sorted", 6);
    if (ray_index_has(v)) {
        ray_index_t* ix = ray_index_payload(v->index);
        if (ix->markers & RAY_MARK_UNIQUE)
            out[syms->len++] = ray_sym_intern_runtime("unique", 6);
        if (ix->kind == RAY_IDX_HASH)
            out[syms->len++] = ray_sym_intern_runtime("grouped", 7);
        else if (ix->kind == RAY_IDX_PART)
            out[syms->len++] = ray_sym_intern_runtime("parted", 6);
    }
    return syms;
}

/* (.attr.drop v) -> v with all attributes and any backing index removed. */
ray_t* ray_attr_drop_fn(ray_t* v) {
    if (!v || RAY_IS_ERR(v)) return v;
    ray_t* w = v;
    ray_retain(w);
    if (w->attrs & RAY_ATTR_HAS_INDEX) {
        ray_t* r = ray_index_drop(&w);
        if (RAY_IS_ERR(r)) { ray_release(v); return r; }   /* a failed copy left v with our ref */
    }
    if (w->attrs & RAY_ATTR_SORTED) {
        ray_t* c = ray_cow(w);
        if (!c || RAY_IS_ERR(c)) { ray_release(w); return c ? c : ray_error("oom", NULL); }
        c->attrs &= ~RAY_ATTR_SORTED;
        w = c;
    }
    return w;
}

/* (.attr.set 'name v) — dispatch on the symbol name. */
ray_t* ray_attr_set_fn(ray_t* name, ray_t* v) {
    if (RAY_IS_ERR(name)) return name;
    if (!name || name->type != -RAY_SYM)
        return ray_error("type", "attr.set: first arg must be a symbol");
    int64_t id = name->i64;
    if (id == ray_sym_intern_runtime("sorted", 6))  return attr_set_sorted(v);
    if (id == ray_sym_intern_runtime("unique", 6))   return attr_set_unique(v);
    if (id == ray_sym_intern_runtime("grouped", 7))  return attr_set_grouped(v);
    if (id == ray_sym_intern_runtime("parted", 6))   return attr_set_parted(v);
    return ray_error("domain", "attr.set: unknown attribute (want sorted/unique/grouped/parted)");
}

/* --------------------------------------------------------------------------
 * Hash-index find — minimum row id whose value equals key, or -1 / -2.
 * -------------------------------------------------------------------------- */

/* A short key set already holds the first rows. For a high-duplication
 * column, walking those representatives caps work independently of run size. */
static bool hash_small_keyset(const ray_index_t* ix) {
    return ix->u.hash.first && ix->u.hash.first->len <= 64 &&
           ix->u.hash.first->len <= ix->built_for_len / 64;
}

static int64_t hash_keyset_find(const ray_index_t* ix, const uint8_t* base, int8_t t, uint64_t key,
                                const uint8_t* g) {
    const int64_t* first = (const int64_t*)ray_data(ix->u.hash.first);
    for (int64_t i = 0; i < ix->u.hash.first->len; i++)
        if (key_match(base, t, first[i], key, g)) return first[i];
    return -1;
}

#define HASH_ATOM_WALK_SHARE 32   /* join.c's ASOF_IDX_SHARE: a key the asof index route asks for stays answered */
int64_t ray_index_find_row(ray_t* col, int64_t key) {
    if (!col || RAY_IS_ERR(col)) return -2;
    ray_index_t* px = part_block(col);
    if (px) {
        int64_t lo, hi;
        int r = part_run(col, px, key, &lo, &hi);
        return r > 0 ? lo : r == 0 ? -1 : -2;
    }
    if (idx_fresh(col, RAY_IDX_CODES)) {
        const int64_t* s = codes_slots(ray_index_payload(col->index), key);
        return s ? s[0] - 1 : -1;   /* first / start / head: the minimum row either way */
    }
    int8_t t = col->type;

    /* idx_fresh_nonull: freshness + kind check + null-bearing gate. */
    if (!idx_fresh_nonull(col, RAY_IDX_HASH)) return -2;

    /* Out-of-range key cannot equal any stored value of this type. */
    if (!hash_key_in_range(t, key)) return -1;

    int64_t start_rid = -1;
    uint64_t kw = 0;
    ray_index_t* ix = hash_probe_setup(col, key, &start_rid, &kw);
    if (!ix) return -2;   /* unexpected failure after eligibility passed */

    const int64_t* chn  = (const int64_t*)ray_data(ix->u.hash.chain);
    const uint8_t* base = (const uint8_t*)ray_data(col);
    const uint8_t* g = probe_key_guid(t, key);
    if (start_rid >= 0 && hash_small_keyset(ix)) return hash_keyset_find(ix, base, t, kw, g);

    /* A chain this long holds a key of that share of the rows, whose first row the caller's scan meets within as
     * many items: 30 finds of a key filling 1M rows took 2 ms each down the chain. */
    int64_t min_rid = -1, left = col->len / HASH_ATOM_WALK_SHARE + 64;
    int64_t rid = start_rid;
    while (rid >= 0) {
        if (--left < 0) return -2;
        if (key_match(base, t, rid, kw, g)) {
            if (min_rid < 0 || rid < min_rid)
                min_rid = rid;
        }
        rid = chn[rid] - 1;
    }
    return min_rid;  /* -1 when nothing matched = key provably absent */
}

int64_t ray_index_item_row(ray_t* col, ray_t* item) {
    if (!item || !items_fresh(col) || ray_item_has_enum(item)) return -2;
    const ray_index_t* ix = ray_index_payload(col->index);
    ray_t* const* e = (ray_t* const*)ray_data(col);
    const int64_t* tbl = (const int64_t*)ray_data(ix->u.hash.table);
    const int64_t* chn = (const int64_t*)ray_data(ix->u.hash.chain);
    int64_t row = -1;                                 /* the chain descends: the last match is the first row */
    for (int64_t r = tbl[mix64(ray_row_item_hash(item)) & ray_index_hash_mask(ix)] - 1; r >= 0; r = chn[r] - 1)
        if (items_same(ix, e[r], item)) row = r;
    return row;
}

/* Kind-neutral fronts: the kind the column carries answers or declines, so a new kind lights up here alone. */

bool ray_index_atom_key(const ray_t* col, const ray_t* atom, int64_t* key) {
    if (!col || !atom || !ray_is_atom(atom) || !ray_is_vec((ray_t*)col)) return false;
    if (!types_meet(-atom->type, col->type)) return false;
    if (atom->type == -RAY_SYM) { *key = ray_index_sym_key((ray_t*)col, atom->i64); return true; }
    if (atom->type == -RAY_GUID) { *key = (int64_t)(intptr_t)ray_guid_bytes((ray_t*)atom); return true; }
    if (float_family(-atom->type)) {                 /* real atoms carry f64 too; the key is the word's bits */
        uint64_t w;
        if (!float_key_word(atom->f64, &w)) return false;
        memcpy(key, &w, 8);
        return true;
    }
    switch (int_elem_size(-atom->type)) {
    case 1:  *key = (int64_t)atom->b8;  return true;
    case 2:  *key = (int64_t)atom->i16; return true;
    case 4:  *key = (int64_t)atom->i32; return true;
    case 8:  *key = atom->i64;          return true;
    default: return false;
    }
}

/* The rayfall DAG's door hands an integer VALUE, which is no float-family or guid column's key: it declines there. */
ray_t* ray_index_hash_eq_rowsel(ray_t* col, int64_t key) {
    if (!col || RAY_IS_ERR(col) || float_family(col->type) || col->type == RAY_GUID) return NULL;
    return hash_eq_rowsel(col, key, col->len);
}

ray_t* ray_index_eq_rowsel(ray_t* col, int64_t key, int64_t limit) {
    ray_index_t* px = part_block(col);
    if (px) return part_eq_rowsel(col, px, key, limit);
    if (ray_index_kind(col) == RAY_IDX_HASH)  return hash_eq_rowsel(col, key, limit);
    if (ray_index_kind(col) == RAY_IDX_CODES) return codes_eq_rowsel(col, key, limit);
    return NULL;
}

int ray_index_has_key(ray_t* col, int64_t key) {
    if (!col || RAY_IS_ERR(col)) return -2;
    ray_index_t* px = part_block(col);
    if (px) {
        int64_t lo, hi;
        int r = part_run(col, px, key, &lo, &hi);
        return r < 0 ? -2 : r;
    }
    if (idx_fresh(col, RAY_IDX_CODES)) return codes_slots(ray_index_payload(col->index), key) != NULL;
    if (!idx_fresh_nonull(col, RAY_IDX_HASH)) return -2;
    if (!hash_key_in_range(col->type, key)) return -2;
    int64_t rid = -1;
    uint64_t kw = 0;
    ray_index_t* ix = hash_probe_setup(col, key, &rid, &kw);
    if (!ix) return -2;
    const int64_t* chn  = (const int64_t*)ray_data(ix->u.hash.chain);
    const uint8_t* base = (const uint8_t*)ray_data(col);
    const uint8_t* g = probe_key_guid(col->type, key);
    for (; rid >= 0; rid = chn[rid] - 1)
        if (key_match(base, col->type, rid, kw, g)) return 1;
    return 0;
}

int64_t ray_index_key_count(ray_t* col, int64_t key) {
    ray_index_t* px = part_block(col);
    if (px) {
        int64_t lo, hi;
        int r = part_run(col, px, key, &lo, &hi);
        return r < 0 ? -2 : r ? hi - lo : 0;
    }
    return idx_fresh_nonull(col, RAY_IDX_CODES) ? codes_copy_rows(ray_index_payload(col->index), key, NULL) : -2;
}

/* Find walks a key's whole chain to its first row, n/k rows a probe beyond the one a temporary hash reads, or the
 * key set where that is short; the hash costs one pass over the list.  The index answers while that walk, over all
 * the probes, stays under a share of the list.  A twelfth: on 1M longs of 10k keys the index wins to 900 random
 * probes; of 100k keys to 40k; of 630k keys to 330k (10M: past 1M); 60 keys to n/8, 8 keys to 0.4n. */
#define HASH_WALK_SHARE 12
static bool hash_walk_pays(const ray_index_t* ix, int64_t n, int64_t m) {
    int64_t k = ix->u.hash.first ? ix->u.hash.first->len : n;
    double walk = hash_small_keyset(ix) ? (double)(k + 8) / 64 : k ? (double)(n - k) / (double)k : 0;
    return walk * (double)m * HASH_WALK_SHARE <= (double)n;
}

/* Typed batch probes share the attached index. Cap collision/duplicate work
 * so a grouped column with a hot key can fall back to a single build. */
bool ray_index_probe_vec(ray_t* col, ray_t* keys, ray_t* result) {
    if (keys->type != col->type) return false;
    ray_index_t* ix = part_block(col);
    if (!ix) {
        if (keys->attrs & (RAY_ATTR_HAS_NULLS | RAY_ATTR_SLICE)) return false;
        /* A hash omits null rows; a non-null probe can still use it. */
        if (!idx_fresh_nonull(col, RAY_IDX_CODES) && !idx_fresh(col, RAY_IDX_HASH))
            return false;
        ix = ray_index_payload(col->index);
    }
    if (ix->kind == RAY_IDX_HASH) {
        if (!ix->u.hash.table || !ix->u.hash.chain) return false;
        /* On a tiny domain the temporary hash set wins when loosely
         * distributed probes outnumber rows. Keep membership's index lane. */
        if (result->type == RAY_I64 && col->len <= 512 &&
            keys->len > FIND_SCAN_NEEDLES && keys->len > col->len)
            return false;
        if (result->type == RAY_I64 && !hash_walk_pays(ix, col->len, keys->len)) return false;
    }

    int64_t* out = result->type == RAY_I64 ? (int64_t*)ray_data(result) : NULL;
    bool* members = out ? NULL : (bool*)ray_data(result);
    const uint8_t* kb = (const uint8_t*)ray_data(keys);
    int8_t t = col->type;
    int64_t budget = 2 * keys->len + col->len / HASH_WALK_SHARE;
    bool small_keyset = out && ix->kind == RAY_IDX_HASH && hash_small_keyset(ix);
    bool missing = false;
    for (int64_t i = 0; i < keys->len; i++) {
        int64_t first = -1;
        if (ix->kind == RAY_IDX_PART) {
            int64_t lo, hi;
            int r = part_run(col, ix, hash_col_read_i64(kb, t, i), &lo, &hi);
            if (r < 0) return false;
            if (r) first = lo;
        } else if (ix->kind == RAY_IDX_CODES) {
            const int64_t* slot = codes_slots(ix, codes_set_key(col, keys, i));
            if (slot) first = slot[0] - 1;
        } else {
            uint64_t word;
            if (!set_elem_word(kb, t, i, t, &word)) return false;
            const int64_t* table = (const int64_t*)ray_data(ix->u.hash.table);
            const int64_t* chain = (const int64_t*)ray_data(ix->u.hash.chain);
            const uint8_t* data = (const uint8_t*)ray_data(col);
            const uint8_t* g = guid_at(kb, t, i);
            int64_t row = table[mix64(word) & ray_index_hash_mask(ix)] - 1;
            if (row >= 0 && small_keyset) {
                first = hash_keyset_find(ix, data, t, word, g);
            } else {
                for (; row >= 0; row = chain[row] - 1) {
                    if (--budget < 0) return false;
                    if (!key_match(data, t, row, word, g)) continue;
                    first = row;
                    if (members) break;
                }
            }
        }
        if (out) {
            out[i] = first < 0 ? NULL_I64 : first;
            missing |= first < 0;
        } else {
            members[i] = first >= 0;
        }
    }
    if (missing) result->attrs |= RAY_ATTR_HAS_NULLS;
    return true;
}

/* The block behind col when a key-set read may trust it: fresh HASH or CODES, no nulls, at least one row — or a
 * PART, whose parts cover the nulls too. */
static ray_index_t* keyset_block(ray_t* col) {
    if (!col || RAY_IS_ERR(col) || col->len == 0) return NULL;
    ray_index_t* px = part_block(col);
    if (px) return px;
    if (!idx_fresh_nonull(col, RAY_IDX_HASH) && !idx_fresh_nonull(col, RAY_IDX_CODES) && !items_fresh(col))
        return NULL;
    return ray_index_payload(col->index);
}

/* i64_zeroed for the fronts: NULL on any failure (an error value freed), so the caller declines to the scan. */
static ray_t* i64_or_null(int64_t n) {
    ray_t* v = i64_zeroed(n);
    if (v && RAY_IS_ERR(v)) { ray_error_free(v); v = NULL; }
    return v;
}

static ray_t* i64_til(int64_t n) {
    ray_t* v = i64_or_null(n);
    if (!v) return NULL;
    int64_t* d = (int64_t*)ray_data(v);
    for (int64_t i = 0; i < n; i++) d[i] = i;
    return v;
}

/* Every present id's head row, ascending — a page walk (O(pages * PAGE)) then a sort of the k heads. */
static ray_t* codes_keys_rows(const ray_index_t* ix) {
    const int64_t* d = (const int64_t*)ray_data(ix->u.codes.dir);
    const int64_t* sl = (const int64_t*)ray_data(ix->u.codes.slots);
    int per = ix->u.codes.layout;
    int64_t k = 0;
    for (int64_t p = 0; p < ix->u.codes.dir->len; p++)
        if (d[p]) for (int64_t j = 0; j < RAY_CODES_PAGE; j++) k += sl[d[p] - 1 + j * per] != 0;
    ray_t* out = i64_or_null(k);
    if (!out) return NULL;
    int64_t* o = (int64_t*)ray_data(out);
    for (int64_t p = 0, w = 0; p < ix->u.codes.dir->len; p++)
        if (d[p]) for (int64_t j = 0; j < RAY_CODES_PAGE; j++) {
            int64_t head = sl[d[p] - 1 + j * per];
            if (head) o[w++] = head - 1;
        }
    qsort(o, (size_t)k, sizeof(int64_t), hash_match_cmp_i64);
    return out;
}

ray_t* ray_index_keys_rows(ray_t* col) {
    ray_index_t* ix = keyset_block(col);
    if (!ix) return NULL;
    if (ix->kind == RAY_IDX_PART) {                   /* first occurrences are the starts, in row order */
        ray_t* out = i64_or_null(ix->u.part.n_parts);
        if (!out) return NULL;
        memcpy(ray_data(out), ray_data(ix->u.part.starts), (size_t)out->len * sizeof(int64_t));
        const int64_t* st = (const int64_t*)ray_data(out);
        for (int64_t j = 0, lo, hi; j < out->len; j++) {   /* each start holds its key: the cells the caller gathers */
            int64_t key = hash_col_read_i64((const uint8_t*)ray_data(ix->u.part.keys), ix->u.part.keys->type, j);
            if (part_run(col, ix, key, &lo, &hi) != 1 || lo != st[j]) { ray_release(out); return NULL; }
        }
        qsort(ray_data(out), (size_t)out->len, sizeof(int64_t), hash_match_cmp_i64);
        return out;
    }
    if (ix->markers & RAY_MARK_UNIQUE) return i64_til(col->len);
    if (ix->kind == RAY_IDX_CODES) return codes_keys_rows(ix);
    if (!ix->u.hash.first) return NULL;
    ray_retain(ix->u.hash.first);
    return ix->u.hash.first;
}

/* Row r of an integer-lane column equals the word iff its raw bytes do (the word is those bytes extended), so the
 * chain walk compares in place; the float family (canonical word) and guid (word, then bytes) go through key_match. */
static bool hash_row_eq(const uint8_t* base, int8_t t, int es, int64_t r, uint64_t kw, const uint8_t* g) {
    if (float_family(t) || t == RAY_GUID) return key_match(base, t, r, kw, g);
    return hash_key_bits(es, hash_col_read_i64(base, t, r)) == kw;
}

/* The bucket chain descends and every row of the key is >= first_row (the walk stops there); one pass collects the
 * matches — a short chain on the stack, a long one in a doubling scratch — and the vector is written from the back. */
#define HASH_GROUP_STACK 64
static ray_t* hash_group_rows(ray_t* col, const ray_index_t* ix, int64_t first_row) {
    const uint8_t* base = (const uint8_t*)ray_data(col);
    const int64_t* tbl = (const int64_t*)ray_data(ix->u.hash.table);
    const int64_t* chn = (const int64_t*)ray_data(ix->u.hash.chain);
    int8_t t = col->type;
    int es = numeric_elem_size(t);
    uint64_t kw = row_key_word(col, base, first_row);
    const uint8_t* g = guid_at(base, t, first_row);
    int64_t m = 0, cap = HASH_GROUP_STACK, sbuf[HASH_GROUP_STACK], *buf = sbuf;
    for (int64_t r = tbl[mix64(kw) & ray_index_hash_mask(ix)] - 1; r >= first_row; r = chn[r] - 1) {
        if (!(t == RAY_LIST ? rows_match(ix, col, base, r, first_row, kw) : hash_row_eq(base, t, es, r, kw, g)))
            continue;
        if (m == cap) {
            int64_t* nb = (int64_t*)ray_alloc_raw((size_t)cap * 2 * sizeof(int64_t));
            if (!nb) { if (buf != sbuf) ray_free_raw(buf); return NULL; }
            memcpy(nb, buf, (size_t)m * sizeof(int64_t));
            if (buf != sbuf) ray_free_raw(buf);
            buf = nb; cap *= 2;
        }
        buf[m++] = r;
    }
    ray_t* out = i64_or_null(m);
    if (out) {
        int64_t* o = (int64_t*)ray_data(out);
        for (int64_t j = 0; j < m; j++) o[m - 1 - j] = buf[j];
    }
    if (buf != sbuf) ray_free_raw(buf);
    return out;
}

ray_t* ray_index_group_rows(ray_t* col, int64_t first_row) {
    ray_index_t* ix = keyset_block(col);
    if (!ix || first_row < 0 || first_row >= col->len) return NULL;
    if (ix->kind == RAY_IDX_PART) {
        int64_t lo, hi;
        int64_t key = hash_col_read_i64((const uint8_t*)ray_data(col), col->type, first_row);
        if (part_run(col, ix, key, &lo, &hi) <= 0 || lo != first_row) return NULL;
        ray_t* out = i64_or_null(hi - lo);
        if (out) for (int64_t r = lo; r < hi; r++) ((int64_t*)ray_data(out))[r - lo] = r;
        return out;
    }
    if (ix->markers & RAY_MARK_UNIQUE) {
        ray_t* out = i64_or_null(1);
        if (out) ((int64_t*)ray_data(out))[0] = first_row;
        return out;
    }
    if (ix->kind == RAY_IDX_HASH || ix->kind == RAY_IDX_ITEMS) return hash_group_rows(col, ix, first_row);
    int64_t id = ray_read_sym(ray_data(col), first_row, RAY_SYM, col->attrs);
    ray_t* out = i64_or_null(codes_copy_rows(ix, id, NULL));
    if (out) codes_copy_rows(ix, id, (int64_t*)ray_data(out));
    return out;
}
