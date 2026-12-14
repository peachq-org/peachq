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

#ifndef RAY_IDXOP_H
#define RAY_IDXOP_H

/*
 * idxop.h -- Per-vector accelerator indices.
 *
 * A vector with RAY_ATTR_HAS_INDEX set carries a child ray_t of type
 * RAY_INDEX in its aux[0..7] slot.  The index ray_t holds:
 *   - the kind (hash / sort / zone / bloom)
 *   - kind-specific payload (keys vec, perm vec, min/max, bloom bits)
 *   - a snapshot of the parent's original 16-byte aux union plus
 *     the relevant attrs bits, so detach can restore the vector to its
 *     pre-attach state byte-for-byte.
 *
 * Attach precondition: parent must not be a slice, must not already
 * carry an index, must be COW'd to rc==1 by the caller's path.
 *
 * Mutation invalidates: any in-place write to the parent vector must
 * call ray_index_drop() first AND clear RAY_ATTR_SORTED — a stale index
 * or a stale sorted marker is a wrong-answer bug (e.g. an asof-join that
 * trusts a false ordering claim).  Operators that build a fresh result
 * vector get this for free (fresh vectors start at attrs==0, no index).
 */

#include <rayforce.h>
#include "mem/heap.h"  /* RAY_ATTR_HAS_INDEX */
#include "lang/eval.h" /* ray_cell_eq_t */

/* Index kinds.  Stored in ray_index_t.kind. */
typedef enum {
    RAY_IDX_NONE       = 0,
    RAY_IDX_HASH       = 1,
    RAY_IDX_SORT       = 2,
    RAY_IDX_ZONE       = 3,
    RAY_IDX_BLOOM      = 4,
    /* Per-chunk min/max + null bit, one entry per (1 << chunk_log2) rows.
     * The whole-column zone is derivable as
     *   min(chunk_mins)/max(chunk_maxs) over the entries, so this
     *   subsumes RAY_IDX_ZONE wherever it's used in the reduce path.
     * Built at column ingest (csv.read); read by the min/max reduce
     * and by the predicate planner to skip chunks whose [min,max]
     * provably excludes/includes the constant.  See chunk_zone arm
     * of ray_index_t.u below. */
    RAY_IDX_CHUNK_ZONE = 5,
    RAY_IDX_PART       = 6,
    /* Per-column string dictionary: an int32 code per row + the distinct
     * string values (code -> string).  Lets group-by / distinct run on the
     * cheap integer-code path instead of hashing 16-byte ray_str_t descriptors
     * and chasing the string pool.  The only accelerator index
     * permitted on RAY_STR (it stores codes alongside the descriptors, leaving
     * the column's own representation untouched). */
    RAY_IDX_DICT       = 7,
    /* Direct-addressed by the parent's own ids (a SYM vector is a dictionary-coded
     * column: hashing an id to rediscover the dictionary is wasted work).  A
     * two-level page table — id >> RAY_CODES_PAGE_LOG2 selects a page, pages are
     * allocated on first touch — keeps a sparse id set from paying for the gap.
     * One kind carries all three kdb letters (see the codes arm below); heap-only. */
    RAY_IDX_CODES      = 8,
    /* A general list's items: the HASH arm's table, chain and first list, keyed by each item's rows hash
     * (ray_row_item_hash) and met under the builder's eq.  A separate kind so every lane-reading HASH front
     * declines a boxed parent. */
    RAY_IDX_ITEMS      = 9,
} ray_idx_kind_t;

/* 4096 ids per page: 32 KB of int64 slots, so a dense domain costs one directory
 * entry per 4096 ids and a column over ids {3, 1000000} costs two pages, not 8 MB. */
#define RAY_CODES_PAGE_LOG2 12
#define RAY_CODES_PAGE      (1 << RAY_CODES_PAGE_LOG2)

/* What a CODES index keeps per id; the value is the slot count (see the codes arm). */
typedef enum {
    RAY_CODES_UNIQUE  = 1,      /* [first]              every id on one row */
    RAY_CODES_PARTED  = 2,      /* [start, len]         every id one contiguous run */
    RAY_CODES_GROUPED = 3,      /* [head, tail, count]  + a row-ordered next chain */
} ray_codes_layout_t;

/* Marker bits stored in ray_index_t.markers (block-resident attributes
 * that have no dedicated attrs bit).  sorted lives in attrs (RAY_ATTR_SORTED),
 * not here. */
#define RAY_MARK_UNIQUE  0x01
/* Neutral bit reservation for the kdb `` `p# `` (parted) attribute, STAMPED and
 * READ BACK BY THE q LAYER — not by rayfall-native `.attr.*`.  The q parted path
 * (q_registry.c) attaches a find-hash and stamps this marker via
 * ray_attr_stamp_marker; q_attr_letter reads it back to report `p`.  The engine
 * reserves the bit but ascribes no policy to it (ray_attr_get_fn does NOT read
 * it — rayfall parted comes from RAY_IDX_PART). */
#define RAY_MARK_PARTED  0x04
/* Neutral bit reservation for the kdb `` `g# `` (grouped) attribute IDENTITY,
 * stamped and read back by the q layer exactly like RAY_MARK_PARTED above.
 * Lets `g` survive where the hash does not (an append result, a mapped column
 * read from a kdb attr byte) — a bare RAY_IDX_HASH still reads as `g`. */
#define RAY_MARK_GROUPED 0x08

/* The payload stored inside data[] of a RAY_INDEX ray_t. */
typedef struct {
    uint8_t  kind;            /* ray_idx_kind_t */
    uint8_t  saved_attrs;     /* parent attrs & HAS_NULLS at attach */
    int8_t   parent_type;     /* parent->type (recorded for diagnostics) */
    uint8_t  markers;         /* RAY_MARK_* bits (block-resident attr flags) */
    bool     part_verified;   /* PART built and verified from resident cells */
    int64_t  built_for_len;   /* parent->len at attach (mismatch -> stale) */

    /* Raw 16-byte snapshot of parent->aux union at attach time,
     * restored verbatim on detach.  For the numeric vector types that
     * may attach an index (see prepare_attach) this snapshot holds no
     * owned ray_t* refs: bytes 0-7 are unused and bytes 8-15 carry the
     * link_target int64 when HAS_LINK is set. */
    uint8_t  saved_aux[16];

    /* Kind-specific payload.  All ray_t* fields are owning refs. */
    union {
        struct {                /* RAY_IDX_HASH, RAY_IDX_ITEMS */
            /* Chained open-addressing.  table[cap] holds the head rid+1 for
             * each bucket (0 = empty); cap is a power of two, so the mask is
             * table->len - 1 (ray_index_hash_mask).  chain[parent->len] holds
             * the next rid+1 in the same bucket's chain (0 = end of chain).
             * Lookup: hash key, read table[hash & mask] for head, walk chain
             * until 0 comparing parent->data[rid] for equality.  first[k] is
             * the row where distinct key k first appeared, in row order: the
             * key set a chained hash otherwise lacks, kept in step by build
             * and extend (a probe miss appends). */
            ray_t*   table;     /* RAY_I64 vec, capacity entries */
            ray_t*   chain;     /* RAY_I64 vec, parent->len entries */
            ray_t*   first;     /* RAY_I64 vec, one entry per distinct key; NULL on a UNIQUE build (til n) */
            int64_t  n_keys;    /* number of non-null rows indexed */
            ray_cell_eq_t eq;   /* ITEMS: the builder's sameness for two items; NULL on HASH */
            bool     enums;     /* ITEMS: an item held an enumeration, whose symbols the rows hash cannot see */
        } hash;
        struct {                /* RAY_IDX_SORT */
            ray_t* perm;        /* RAY_I64 vec, perm[i] = row id at sorted pos i */
        } sort;
        struct {                /* RAY_IDX_ZONE */
            /* A column is integer XOR float, so the int and float extrema share
             * storage. */
            union { int64_t min_i; double min_f; }; /* min (int: date/time too) */
            union { int64_t max_i; double max_f; }; /* max */
            int64_t n_nulls;    /* number of null rows (0 if no nulls) */
        } zone;
        struct {                /* RAY_IDX_BLOOM */
            ray_t*   bits;      /* RAY_U8 vec, m/8 bytes */
            uint64_t m_mask;    /* m - 1 (m is power of two, m bits total) */
            uint32_t k;         /* number of hash functions */
            uint32_t _pad;
            int64_t  n_keys;    /* number of non-null rows added */
        } bloom;
        struct {                /* RAY_IDX_CHUNK_ZONE */
            /* mins / maxs hold n_chunks entries.  For integer / temporal
             * column types they are RAY_I64 vecs storing the per-chunk
             * extrema as int64; for RAY_F64 columns they are RAY_F64
             * vecs.  is_f64 disambiguates at read time. */
            ray_t*   mins;
            ray_t*   maxs;
            ray_t*   null_bits;   /* RAY_U8 vec, packed: bit i = chunk i has any null */
            uint32_t n_chunks;
            uint8_t  chunk_log2;  /* chunk size = 1 << chunk_log2 (default 16 → 64 K rows) */
            uint8_t  is_f64;
            uint8_t  _pad[2];
        } chunk_zone;
        struct {                /* RAY_IDX_PART */
            ray_t*  keys;       /* distinct partition values, ascending (an enum's positions as RAY_I64) */
            ray_t*  starts;     /* RAY_I64, row offset where each part begins */
            ray_t*  lens;       /* RAY_I64, row count of each part */
            int64_t n_parts;
        } part;
        struct {                /* RAY_IDX_DICT */
            /* Both children are RAY_I32 (numeric, no nested str_pool).  The distinct STRING values
             * are NOT duplicated: first_occ[c] is the parent-column row index of
             * code c's first occurrence, so code -> string resolves through the
             * parent column itself (ray_str_vec_get(col, first_occ[c])). */
            ray_t*   codes;     /* RAY_I32 vec, parent->len entries: code per row */
            ray_t*   first_occ; /* RAY_I32 vec, n_distinct entries: first-occ row  */
            int64_t  n_distinct;
        } dict;
        struct {                /* RAY_IDX_CODES */
            /* dir[id >> PAGE_LOG2] = 1 + the page's base offset into slots (0 = no
             * row carries an id on that page).  A page holds PAGE * layout int64
             * slots, one group per id, "row+1" encoded (0 = absent) except the
             * PARTED len, a plain count.  GROUPED: next[row] = the next row with the
             * same id (row+1, 0 = end), so rows chain in ascending order and the
             * tail slot makes a later append an O(1) insert. */
            ray_t*   dir;       /* RAY_I64 vec */
            ray_t*   slots;     /* RAY_I64 vec */
            ray_t*   next;      /* RAY_I64 vec, parent->len entries (GROUPED only, else NULL) */
            uint8_t  layout;    /* ray_codes_layout_t = slots per id */
            uint8_t  _pad[7];
        } codes;
    } u;
} ray_index_t;

/* Inline accessor — returns ray_index_t* for a RAY_INDEX block. */
static inline ray_index_t* ray_index_payload(ray_t* idx) {
    return (ray_index_t*)idx->data;
}

/* The hash arm's bucket mask: the table is exactly its power-of-two capacity long. */
static inline uint64_t ray_index_hash_mask(const ray_index_t* ix) {
    return (uint64_t)ix->u.hash.table->len - 1;
}

/* ── Routing observability: per-site consult/hit counters ──
 * Diagnostic, unsynchronized (same caveat as ray_expr_bail_counts). */
typedef enum {
    IDX_SITE_FILTER_ZONE = 0, IDX_SITE_FILTER_BLOOM, IDX_SITE_FILTER_HASH,
    IDX_SITE_FILTER_RANGE, IDX_SITE_IN, IDX_SITE_FIND, IDX_SITE_SORT,
    IDX_SITE_DISTINCT, IDX_SITE_ASOF, IDX_SITE__N
} idx_site_t;
extern uint64_t ray_idx_consults[IDX_SITE__N];
extern uint64_t ray_idx_hits[IDX_SITE__N];
void ray_idx_stats_init(void);   /* atexit dump when RAY_IDX_STATS set */

/* ===== Attach / Detach ===== */

/* Build an accelerator and attach.  Numeric types only for these kinds
 * (every type numeric_elem_size admits: the integer family, F32/F64 and the int-backed temporals); RAY_STR takes only DICT,
 * RAY_SYM only CODES (ray_index_attach_codes), RAY_GUID nothing yet.
 * On success, *vp is the (possibly new) parent vector with HAS_INDEX set.
 * On failure, *vp is unchanged and a RAY_ERROR is returned. */
ray_t* ray_index_attach_zone (ray_t** vp);
ray_t* ray_index_attach_hash (ray_t** vp);
/* Unique hash without a first-row list. Verify rejects duplicate non-null
 * keys during construction. The q caller owns the null policy. */
ray_t* ray_index_attach_hash_unique(ray_t** vp, bool verify);
/* An ITEMS index over a general list.  keyset keeps the first-row list (group, distinct); verify refuses a
 * repeated item with a "domain" error.  A slice is a "type" error.  An enumeration among the items (Find meets it
 * by its symbols, which the rows hash cannot see, and its domain may be rebound) is a "type" error without keyset;
 * with it, every consult declines, so the letter stands and the scan answers.  *vp untouched on any error. */
ray_t* ray_index_attach_items(ray_t** vp, bool keyset, bool verify, ray_cell_eq_t eq);
/* The first row of col that holds item: -1 none, -2 no ITEMS index it can trust (the caller scans). */
int64_t ray_index_item_row(ray_t* col, ray_t* item);
/* Try a verified PART directory for sparse integer runs. NULL declines, an
 * error fails, and a live result is the owned indexed column in *vp. */
ray_t* ray_index_try_part_runs(ray_t** vp);
ray_t* ray_index_attach_sort (ray_t** vp);
ray_t* ray_index_attach_bloom(ray_t** vp);
/* Build per-chunk min/max + null bit at chunk_size = 1 << chunk_log2.
 * Passing 0 picks the default (16 → 64 K rows / chunk).  Only valid on
 * numeric and temporal vectors; SYM/STR/GUID return RAY_ERR_NYI. */
ray_t* ray_index_attach_chunk_zone(ray_t** vp, uint8_t chunk_log2);

/* Build a chunk-zone index WITHOUT attaching it — returns a standalone
 * RAY_INDEX object (caller releases), so a shared column is not COWed. */
ray_t* ray_index_chunk_zone_compute(ray_t* v, uint8_t chunk_log2);

/* Build a RAY_IDX_DICT (codes + distinct values) for STR vector `v` WITHOUT
 * attaching it — standalone RAY_INDEX object (caller releases / attaches).
 * Returns RAY_ERR_NYI for non-STR.  ray_index_attach_dict attaches it. */
ray_t* ray_index_dict_compute(ray_t* v);
ray_t* ray_index_attach_dict(ray_t** vp);

/* Attach an already-built standalone RAY_INDEX object (zero-copy on rc=1). */
ray_t* ray_index_attach_built(ray_t** vp, ray_t* idx);

/* A PARTED marker-only block (kind NONE) is an index not built yet: the first consult (wake: the kind a probe will
 * meet) hands the column to the maker, which fills the block IN PLACE on its own word (no parent verify or COW)
 * or clears the marker. A run whose edges the column's cells deny declines and reports torn. */
typedef struct {
    int64_t key;
    int64_t start;
    int64_t len;
} ray_part_run_t;

/* Install a directory from decoded runs. Geometry is the caller's proof.
 * May reorder runs by key and rejects duplicates. The caller owns runs. */
bool ray_index_part_fill(ray_t* col, ray_part_run_t* runs, int64_t nr);
void ray_index_set_maker(void (*fn)(ray_t* col));
ray_idx_kind_t ray_index_wake(ray_t* col);
int ray_index_torn(void);

/* A standalone copy of a block: children shared by retain, a SYM parent's domain ref taken once more. */
ray_t* ray_index_clone(ray_t* blk);
/* Rows [old_len, len) of vec into a DETACHED block built for old_len: 1 extended (attach-ready), 0 a UNIQUE repeat, -1 declined/OOM.
 * Release the block on failure. Its children can already reflect part or all of the new run. */
int ray_index_extend(ray_t* idx, ray_t* vec, int64_t old_len);
/* Row `row` of vec rewritten in place, on a DETACHED grouped block (HASH, ITEMS or GROUPED CODES) built for vec:
 * unlink, before the write, takes the row out under its old key; link, after it, puts the row in under its new
 * one, leaving the block attach-ready.  1 done, -1 declined (another kind, OOM, a full table): the block is then
 * unusable and the caller's to release. */
int ray_index_unlink(ray_t* idx, ray_t* vec, int64_t row);
int ray_index_link(ray_t* idx, ray_t* vec, int64_t row);

/* Build a RAY_IDX_CODES index of the given layout on a RAY_SYM vector and attach
 * it.  The build IS the verify: a repeated id under UNIQUE, or an id whose run
 * resumes after a gap under PARTED, returns a "domain" error with *vp untouched.
 * Ids are read at the vector's own width; the key is the id VALUE, in the vector's
 * OWN domain (runtime or file — the index never asks which). */
ray_t* ray_index_attach_codes(ray_t** vp, ray_codes_layout_t layout);

/* The id a runtime-domain symbol atom denotes in `col`'s domain, or -1 when the
 * column's file domain has no such string (then no row can equal it).  For a
 * runtime-domain column the id passes through.  ray_index_atom_key's -RAY_SYM
 * arm is this, so a consumer keys a symbol like any other atom. */
int64_t ray_index_sym_key(ray_t* col, int64_t runtime_id);

/* Drop any attached index from *vp.  No-op if none.  Restores the
 * pre-attach aux state byte-for-byte.  Returns *vp. */
ray_t* ray_index_drop(ray_t** vp);

/* ===== Introspection ===== */

static inline bool ray_index_has(const ray_t* v) {
    return v && !RAY_IS_ERR((ray_t*)v) &&
           (v->attrs & RAY_ATTR_HAS_INDEX) &&
           v->index != NULL;
}

/* Returns RAY_IDX_NONE if no index is attached. */
static inline ray_idx_kind_t ray_index_kind(const ray_t* v) {
    if (!ray_index_has(v)) return RAY_IDX_NONE;
    return (ray_idx_kind_t)ray_index_payload(v->index)->kind;
}

/* True where the attached index holds each key's rows as one contiguous run (PART, and CODES but its GROUPED
 * layout), so reading a key's rows is a sequential read. */
static inline bool ray_index_runs(const ray_t* v) {
    if (!ray_index_has(v)) return false;
    const ray_index_t* ix = ray_index_payload(v->index);
    return ix->kind == RAY_IDX_PART || (ix->kind == RAY_IDX_CODES && ix->u.codes.layout != RAY_CODES_GROUPED);
}

/* --- Semantic attribute markers (see mem/heap.h: RAY_ATTR_SORTED) --- */

/* True iff v is a vector flagged sorted (non-descending). */
static inline bool ray_attr_is_sorted(const ray_t* v) {
    return v && !RAY_IS_ERR((ray_t*)v) && ray_is_vec(v)
        && (v->attrs & RAY_ATTR_SORTED);
}

/* Returns a fresh RAY_DICT with {kind, length, ...kind-specific...}
 * or RAY_NULL_OBJ when no index is attached. */
ray_t* ray_index_info(ray_t* v);

/* ===== Zone-index all/none classification =====
 *
 * O(1) pre-check: given the zone index on `col` and a comparison
 * (col cmp_op key), decide whether the predicate is definitely true for
 * ALL rows, definitely false for ALL rows (NONE), or UNKNOWN (need scan).
 *
 * cmp_op is the OP_EQ..OP_GE opcode.  key_i is used for integer/temporal
 * column families; key_f for float families.  NaN key_f → UNKNOWN.
 * Returns UNKNOWN when the column is not eligible (no zone index, stale,
 * null-bearing, unsupported type). */
typedef enum { RAY_ZONE_UNKNOWN = 0, RAY_ZONE_ALL = 1, RAY_ZONE_NONE = 2 } ray_zone_class_t;
ray_zone_class_t ray_index_zone_class(ray_t* col, uint16_t cmp_op,
                                      int64_t key_i, double key_f);

/* Build an all-NONE rowsel of `n` rows.  Wraps rowsel_from_sorted_ids(n, NULL, 0).
 * Returns NULL on OOM; returns a valid zero-match rowsel on success. */
ray_t* ray_index_empty_rowsel(int64_t n);

/* ===== Bloom-index definite-absent probe =====
 *
 * Returns true ONLY when the bloom filter PROVES the key is absent
 * (all k probe bits are clear).  Returns false when the key may be
 * present OR when the column is not eligible — caller proceeds to
 * other consults / the scan either way.
 *
 * Integer-family columns only in v1 (mirrors the hash path's
 * conservatism on float equality: F32/F64 NaN/-0 semantics).
 * No range validation is performed: an out-of-range key hashes to
 * some bit positions; if they are set we fall through — the absent
 * proof is still sound (no false absent is possible). */
bool ray_index_bloom_absent(ray_t* col, int64_t key);

/* ===== Hash-index point-lookup probe =====
 *
 * Build a ray_rowsel directly from a hash probe on `col`'s
 * RAY_IDX_HASH for rows where the payload equals `key`.  Bypasses
 * the intermediate BOOL pred vec entirely — touches O(matches)
 * memory instead of O(rows), which is the whole reason to ship
 * this fast path.
 *
 * Returns:
 *   - A fresh rowsel block (rc=1) on success — install on
 *     g->selection.  The block carries per-segment NONE/MIX/ALL
 *     flags and the morsel-local indices for matching rows.
 *     Pure NONE blocks (no matches) are returned as a valid empty
 *     rowsel rather than NULL — NULL is the "all-pass" sentinel
 *     in the consumer and would let every row through.
 *   - NULL when the column is not eligible: no index, wrong kind,
 *     built_for_len mismatch (stale), type mismatch, or out-of-
 *     range key.  Caller must fall back to the full scan path.
 *
 * Eligibility (and the canonical hashing used) match
 * ray_index_attach_hash: every integer-family width numeric_elem_size admits.
 * A float-family or guid column declines here: its key is a canonical word or a
 * needle's address, which only ray_index_atom_key hands out — probe it through
 * ray_index_eq_rowsel. */
ray_t* ray_index_hash_eq_rowsel(ray_t* col, int64_t key);

/* ===== Hash-index IN probe =====
 *
 * Build a rowsel of all rows whose value is in set_vec via per-element
 * hash-chain probes.  Integer-family columns only (same conservatism as
 * the hash-eq path: F32/F64 NaN/-0 semantics belong to the scan kernel).
 *
 * set_vec must be an integer-family typed vec; other set types → NULL.
 * A CODES column takes a RAY_SYM set instead (each cell resolved into the
 * column's domain); its per-id row lists are merged, under the stack cap on
 * distinct keys (idxop.c).
 *
 * Returns:
 *   - A fresh rowsel block (rc=1) on success — install on g->selection.
 *     An empty set yields a valid all-NONE rowsel (NOT NULL).
 *   - NULL when the column is not eligible (no hash index, stale, float-
 *     family column, unsupported set type, OOM), or past `limit` matching
 *     rows (a CODES merge counts each row once per bit of its key count).
 *     Caller falls back to the scan path. */
ray_t* ray_index_in_rowsel(ray_t* col, ray_t* set_vec, int64_t limit);

/* ===== Hash-index find (point lookup) =====
 *
 * Returns the minimum row id where the column value equals `key`, or
 * -1 when the index proves the key is absent (provably-no-match).
 * Returns -2 when the column is not eligible: no hash index, stale,
 * out-of-eligibility condition, or a chain so long that the scan meets
 * the key sooner — caller must fall back to the linear scan.
 *
 * Contract:
 *   >= 0  → key found; this is the FIRST (minimum) row id match.
 *   -1    → key provably absent; caller returns find's miss value.
 *   -2    → not eligible; caller falls back to the scan.
 *
 * Uses idx_fresh_nonull: null-bearing columns fall back (-2) so the
 * scan correctly surfaces null-equality searches.  A CODES column answers
 * from its first-row slot (key = an id in the column's domain). */
int64_t ray_index_find_row(ray_t* col, int64_t key);

/* Kind-neutral fronts: a consumer asks by value and the column's kind answers or declines (NULL / -2).  atom_key is
 * the key an atom presents to col's index under atom_eq's cross-type law: an int-backed atom by the width
 * numeric_elem_size gives, a float-family atom (real, float, datetime) as the canonical word the builder hashed
 * (-0.0 is 0.0; a NaN declines — its rows are per-row buckets), a symbol as its id in col's domain, a guid as the
 * address of the atom's 16 bytes (valid while the atom lives).  The three probes below (and find_row) take THAT key
 * and no other; has_key stops at the first hit.  eq_rowsel declines past `limit` matching rows. */
bool   ray_index_atom_key(const ray_t* col, const ray_t* atom, int64_t* key);
ray_t* ray_index_eq_rowsel(ray_t* col, int64_t key, int64_t limit);
int    ray_index_has_key(ray_t* col, int64_t key);
/* How many rows carry key (atom_key's), told without listing them: -2 where the kind would have to walk them (HASH),
 * and where group_rows would decline the column. */
int64_t ray_index_key_count(ray_t* col, int64_t key);

/* Probe a same-type vector through an attached index. The caller owns a
 * result vector of keys->len rows, I64 for first match (NULL_I64 on miss)
 * or BOOL for membership. False declines and may leave partial data. */
bool ray_index_probe_vec(ray_t* col, ray_t* keys, ray_t* result);

/* The key-set fronts for distinct / group (set-attribute.md:128-130).  keys_rows: an owned ref to an I64 vector of
 * the first row of every distinct key, in first-occurrence order — READ-ONLY, a HASH hands out its own first list
 * (a UNIQUE marker answers til n; CODES sorts its heads).  group_rows: an OWNED ascending I64 vector of every row
 * of the key whose FIRST occurrence is first_row — a row keys_rows handed out, the precondition: the chain walk
 * stops there (a PARTED run is a til-range, a UNIQUE row alone).  NULL declines — no fresh HASH/CODES block, a
 * null-bearing or empty column, or an allocation that failed — and the caller keeps the scan, which reports its
 * own memory error. */
ray_t* ray_index_keys_rows(ray_t* col);
ray_t* ray_index_group_rows(ray_t* col, int64_t first_row);

/* ===== Sort-index range probe =====
 *
 * Build a rowsel from a binary search over the sort-index permutation for
 * rows satisfying (col cmp_op key).  Supports EQ/LT/LE/GT/GE.  NE returns
 * NULL (two disjoint spans — unsupported).
 *
 * Returns:
 *   - A fresh rowsel block on success — install on g->selection.
 *     span == 0 yields a valid all-NONE rowsel (NOT NULL).
 *   - NULL when not eligible: no sort index, stale, type mismatch,
 *     span > col->len / IDX_RANGE_MAX_FRAC (selectivity guard), OOM,
 *     or NE operator.  Caller falls back to the scan.
 *
 * key_i is used for integer-family columns; key_f for float-family.
 * is_float must match the column family (mirror of idx_filter_decode
 * contract); mismatch returns NULL defensively. */
ray_t* ray_index_range_rowsel(ray_t* col, uint16_t cmp_op,
                              int64_t key_i, double key_f, bool is_float);

/* ===== Sort-index ORDER BY permutation probe =====
 *
 * Returns a BORROWED pointer to the ascending permutation vector stored in
 * the sort index on `col` when the column carries a fresh, null-free sort
 * index; NULL otherwise.  The caller MUST NOT release the returned pointer
 * (it is owned by the index payload).  To use it as an owned reference,
 * call ray_retain() immediately after. */
ray_t* ray_index_sort_perm_fresh(ray_t* col);

/* ===== Sort-index distinct fast path =====
 *
 * Walk the sort permutation once to collect the first-occurrence row id of
 * each distinct value (the first element of each equal-value run, which is
 * the minimum row id of the run because the sort is stable with iota
 * tie-breaking).  Returns an OWNED I64 vector of those row ids, sorted
 * ascending by VALUE (matching distinct_vec_eager's qsort-of-indices
 * contract), and sets *out_count to the number of distinct values.
 *
 * Returns NULL if not eligible (no sort index, stale, null-bearing) or on
 * OOM.  The caller is responsible for releasing the returned vector. */
ray_t* ray_index_distinct_ids(ray_t* col, int64_t* out_count);

/* ===== Internal helpers (used by retain/release/detach in heap.c
 * and by mutation paths in vec.c) ===== */

/* Release the saved-aux pointers carried by a RAY_INDEX ray_t (a SYM parent's
 * domain ref rides here while the index is attached).
 * Invoked from ray_release_owned_refs when the index ray_t is freed. */
void ray_index_release_saved(ray_index_t* ix);

/* Retain the saved-aux pointers carried by a RAY_INDEX ray_t.
 * Invoked from ray_retain_owned_refs after a copy of the index ray_t. */
void ray_index_retain_saved(ray_index_t* ix);

/* Release per-kind payload children (keys/table/perm/bits...). */
void ray_index_release_payload(ray_index_t* ix);

/* Retain per-kind payload children. */
void ray_index_retain_payload(ray_index_t* ix);

/* ===== Rayfall builtin entry points (registered from src/lang/eval.c) ===== */

ray_t* ray_idx_zone_fn (ray_t* v);  /* (.idx.zone  v) -> v with zone  attached */
ray_t* ray_idx_hash_fn (ray_t* v);  /* (.idx.hash  v) -> v with hash  attached */
ray_t* ray_idx_sort_fn (ray_t* v);  /* (.idx.sort  v) -> v with sort  attached */
ray_t* ray_idx_bloom_fn(ray_t* v);  /* (.idx.bloom v) -> v with bloom attached */
ray_t* ray_idx_drop_fn (ray_t* v);  /* (.idx.drop  v) -> v with index removed */
ray_t* ray_idx_has_fn  (ray_t* v);  /* (.idx.has?  v) -> 0b/1b */
ray_t* ray_idx_info_fn (ray_t* v);  /* (.idx.info  v) -> dict of metadata */

ray_t* ray_attr_set_fn (ray_t* name, ray_t* v); /* (.attr.set 'name v) */
ray_t* ray_attr_get_fn (ray_t* v);              /* (.attr.get v) -> sym vec */
ray_t* ray_attr_drop_fn(ray_t* v);              /* (.attr.drop v) -> v cleared */

/* Neutral attribute primitives exposed for the q layer to compose kdb `u#`/`p#`
 * policy without engine-side attribute-name / error-text choices.  Pure
 * mechanism — no policy. */
ray_t* ray_attr_stamp_marker(ray_t* v, uint8_t mark); /* borrow v -> owned; stamp marker bit */
ray_t* ray_attr_mark_attach (ray_t* v, uint8_t mark); /* no cow — mutates v in place (see impl) */
bool   ray_attr_verify_contiguous(const ray_t* v);    /* each value one contiguous run? */
bool   ray_attr_verify_ascending(const ray_t* v);     /* non-descending, nulls first?  A keyable type's lane. */
bool   ray_attr_keyable(int8_t t);                    /* a hash index can key it: numeric families and guid */

#endif /* RAY_IDXOP_H */
