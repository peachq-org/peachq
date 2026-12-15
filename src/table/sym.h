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

#ifndef RAY_SYM_H
#define RAY_SYM_H

/*
 * sym.h -- Global symbol intern table.
 *
 * Serialized hash writes and lock-free ID to atom lookup. 32-bit hashes,
 * open addressing with linear probing. Stores (hash32 << 32) | (id + 1)
 * so that 0 means empty bucket.
 */

#include <rayforce.h>
#include "core/types.h"
#include <stdbool.h>

/* Symbol width encoding (lower 2 bits of attrs when type == RAY_SYM).
 * RAY_SYM_W{8,16,32,64} are now declared in <rayforce.h> for embedders. */
#define RAY_SYM_W_MASK   0x03
#ifndef RAY_SYM_W8
#define RAY_SYM_W8       0x00
#define RAY_SYM_W16      0x01
#define RAY_SYM_W32      0x02
#define RAY_SYM_W64      0x03
#endif

/* Helper macros */
#define RAY_IS_SYM(t)         ((t) == RAY_SYM)
#define RAY_SYM_ELEM(attrs)   (1u << ((attrs) & RAY_SYM_W_MASK))  /* 1,2,4,8 */

/* Determine optimal SYM width for a given dictionary size */
static inline uint8_t ray_sym_dict_width(int64_t dict_size) {
    if (dict_size <= 255)        return RAY_SYM_W8;
    if (dict_size <= 65535)      return RAY_SYM_W16;
    if (dict_size <= 4294967295) return RAY_SYM_W32;
    return RAY_SYM_W64;
}

/* SYM-aware element size: returns adaptive width for RAY_SYM columns */
static inline uint8_t ray_sym_elem_size(int8_t type, uint8_t attrs) {
    if (type == RAY_SYM) return (uint8_t)RAY_SYM_ELEM(attrs);
    return ray_elem_size(type);
}

/* Read a dictionary index from a RAY_SYM column (adaptive width) */
static inline int64_t ray_read_sym(const void* data, int64_t row, int8_t type, uint8_t attrs) {
    (void)type; /* only RAY_SYM now */
    switch (attrs & RAY_SYM_W_MASK) {
        case RAY_SYM_W8:  return ((const uint8_t*)data)[row];
        case RAY_SYM_W16: return ((const uint16_t*)data)[row];
        case RAY_SYM_W32: return ((const uint32_t*)data)[row];
        case RAY_SYM_W64: return ((const int64_t*)data)[row];
    }
    return 0;
}

/* Write a dictionary index into a RAY_SYM column (adaptive width) */
static inline void ray_write_sym(void* data, int64_t row, uint64_t val, int8_t type, uint8_t attrs) {
    (void)type; /* only RAY_SYM now */
    switch (attrs & RAY_SYM_W_MASK) {
        case RAY_SYM_W8:  ((uint8_t*)data)[row]  = (uint8_t)val;  break;
        case RAY_SYM_W16: ((uint16_t*)data)[row] = (uint16_t)val; break;
        case RAY_SYM_W32: ((uint32_t*)data)[row] = (uint32_t)val; break;
        case RAY_SYM_W64: ((int64_t*)data)[row]  = (int64_t)val;  break;
    }
}

/* ---- Domain-aware cell resolution (sym-domain architecture, Phase 2) ----
 * A SYM cell id is a position in the COLUMN'S domain (ray_sym_vec_domain),
 * not necessarily the global intern table — exact no-ops while every
 * domain is the runtime singleton.  Use these for ids read from vector
 * cell data; name-ids / SYM-atom i64s / config lookups stay on the global
 * ray_sym_str / ray_sym_find.  ray_sym_domain_str/find are declared in
 * <rayforce.h> next to ray_sym_vec_domain. */

/* RAY_SYM_AUDIT=1 (cached once at ray_sym_init): cross-check every cell
 * resolution and abort with full context on an invariant violation
 * (unresolvable atom / position outside the domain).  Definitions in
 * src/table/domain.c; OFF by default — one predictable branch. */
extern uint8_t ray_g_sym_audit;
void ray_sym_audit_cell(ray_t* vec, int64_t row, int64_t pos, ray_t* resolved);

/* Resolve one cell of a SYM vector through ITS domain.  Borrowed atom
 * (valid for the domain's lifetime; do not release). */
static inline ray_t* ray_sym_vec_cell(ray_t* vec, int64_t row) {
    int64_t pos = ray_read_sym(ray_data(vec), row, RAY_SYM, vec->attrs);
    ray_t* s = ray_sym_domain_str(ray_sym_vec_domain(vec), pos);
    if (__builtin_expect(ray_g_sym_audit != 0, 0))
        ray_sym_audit_cell(vec, row, pos, s);
    return s;
}

/* Position of `s` in the vector's domain, -1 if absent (literal lookup
 * for filters: absent literal matches nothing — correct). */
static inline int64_t ray_sym_vec_lookup(ray_t* vec, const char* s, size_t n) {
    return ray_sym_domain_find(ray_sym_vec_domain(vec), s, n);
}

/* Serialized like ray_sym_intern. Pass the NUL-free spelling and the low
 * 32 bits of ray_hash_bytes over exactly those bytes. */
int64_t ray_sym_intern_prehashed(uint32_t hash, const char* str, size_t len);

/* Read count and live mapped bytes together under the writer lock. */
uint32_t ray_sym_stats(size_t* bytes);

/* True for a namespace path of 2..255 nonempty components. The first
 * component retains a leading dot. This check never creates symbols. */
bool ray_sym_is_dotted(int64_t sym_id);

/* Whether the spelling holds a '.' anywhere: `.ns`, `a.` and `a..b` too, which is_dotted leaves unsplit.  Lock-free. */
bool ray_sym_has_dot(int64_t sym_id);

/* Existing head ID of a dotted name, or -1. Never interns a component. */
int64_t ray_sym_find_head(int64_t sym_id);

/* Intern components on first use. Return their count, or 0 for a plain
 * symbol, invalid ID or allocation failure (retryable). On success set *out_segs to
 * an interned sym_id array of length `nsegs` (valid for the lifetime of the
 * sym table). */
int ray_sym_segs(int64_t sym_id, const int64_t** out_segs);

/* Upper bound on the arena bytes that ray_arena_str consumes for a name
 * of the given length. Both single names and segment batches reserve
 * arena capacity before committing.
 *
 * Short path (<7 bytes): ray_arena_alloc(_, 0) charges ARENA_ALIGN_UP(32)
 * = 32 bytes.  Long path: ray_arena_str computes chars_block =
 * ALIGN(32 + len + 1) and calls ray_arena_alloc(_, chars_block), which
 * charges ARENA_ALIGN_UP(32 + chars_block) = 32 + chars_block because
 * chars_block is 32-aligned.  The +32 term is the crucial one — omitting
 * it under-reserves by exactly 32 bytes per long sym.
 *
 * Exposed as inline so tests can verify the bound against actual arena
 * consumption for every length in a range. */
static inline size_t ray_sym_bytes_upper(size_t len) {
    if (len < 7) return 32;
    size_t chars_block = ((size_t)32 + len + 1 + 31) & ~(size_t)31;
    return 32 + chars_block;
}

/* A single column's streaming interner. Count is a sizing hint (zero
 * for an open-ended stream with no estimate). NULL is
 * the scalar fallback for short inputs or allocation failure. Each source
 * slice need only survive one call. All IDs have ray_sym_intern semantics. */
typedef struct ray_sym_batch ray_sym_batch_t;
ray_sym_batch_t* ray_sym_batch_new(uint64_t count);
int64_t ray_sym_batch_intern(ray_sym_batch_t* batch, const char* str, size_t len);
/* Same operation with the first NUL already excluded by the decoder. */
int64_t ray_sym_batch_name(ray_sym_batch_t* batch, const char* str, size_t len);
void ray_sym_batch_free(ray_sym_batch_t* batch);

#endif /* RAY_SYM_H */
