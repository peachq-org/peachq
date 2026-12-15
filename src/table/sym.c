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

#include "sym.h"
#include "mem/sys.h"
#include "mem/arena.h"
#include <assert.h>
#include <string.h>
#include <stdlib.h>
#include <stdatomic.h>
#include "ops/hash.h"

/* ID generations adapted from Rayforce v3.6.0, src/table/sym.c. Writers serialize
 * the hash and arena. Each generation is installed once, its atoms and sidecars
 * live until quiescent teardown. The writer publishes the fully initialized ID
 * prefix with a single release store, so readers need no lock or per-atom fence. */
#define SYM_GEN0_LOG2 8u
#define SYM_INIT_CAP (1u << SYM_GEN0_LOG2)
enum { SYM_DOTTED, SYM_HAS_DOT, SYM_FACTS };
typedef struct {
    ray_t** strings;
    _Atomic(ray_t*)* segments;       /* immutable arena block with len and IDs */
    _Atomic(uint64_t) (*facts)[SYM_FACTS];
} sym_gen_t;

typedef struct {
    uint64_t* buckets;               /* (hash32 << 32) | (id + 1), 0 = empty */
    uint32_t bucket_cap;
    uint32_t str_count;              /* writer's cursor, includes pending IDs */
    uint32_t str_cap;
    ray_arena_t* arena;
    /* Keep read-mostly directory entries away from the writer's cursor. */
    _Alignas(64) sym_gen_t gen[32 - SYM_GEN0_LOG2];
} sym_table_t;

static sym_table_t g_sym;
static _Alignas(64) _Atomic(uint32_t) g_visible;  /* zero until ID 0, the empty symbol, is ready */

uint32_t ray_sym_count(void) {
    return atomic_load_explicit(&g_visible, memory_order_acquire);
}

/* Generation zero owns [0,256), then [256,512), [512,1024), ... */
static inline uint32_t sym_gen_of(uint32_t id) {
    return 31u - (uint32_t)__builtin_clz((id >> (SYM_GEN0_LOG2 - 1)) | 1u);
}

static inline uint32_t sym_start(uint32_t k) {
    return k ? (SYM_INIT_CAP / 2) << k : 0;
}

static inline ray_t* sym_atom(uint32_t id) {
    uint32_t k = sym_gen_of(id);
    return g_sym.gen[k].strings[id - sym_start(k)];
}

static inline _Atomic(ray_t*)* sym_seg_slot(uint32_t id) {
    uint32_t k = sym_gen_of(id);
    return &g_sym.gen[k].segments[id - sym_start(k)];
}

static inline _Atomic(uint64_t)* sym_fact(uint32_t id, int fact) {
    uint32_t k = sym_gen_of(id);
    return &g_sym.gen[k].facts[(id - sym_start(k)) >> 6][fact];
}

static void meta_set(uint32_t id, int fact) {
    atomic_fetch_or_explicit(sym_fact(id, fact), (uint64_t)1 << (id & 63), memory_order_release);
}

static bool meta_get(uint32_t id, int fact) {
    return (atomic_load_explicit(sym_fact(id, fact), memory_order_acquire) >> (id & 63)) & 1;
}

/* Keep writer lock traffic off the readers' count cache line. */
static _Alignas(64) _Atomic(int) g_sym_lock = 0;
static inline void sym_lock(void) {
    while (atomic_exchange_explicit(&g_sym_lock, 1, memory_order_acquire)) {
#if defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#endif
    }
}
static inline void sym_unlock(void) {
    atomic_store_explicit(&g_sym_lock, 0, memory_order_release);
}

/* Under sym_lock. Reserve each generation once. A partially successful
 * reservation leaves reusable capacity, but no newly published IDs. */
static bool sym_grow_str_cap(uint32_t needed) {
    while (g_sym.str_cap < needed) {
        uint32_t base = g_sym.str_cap, k = sym_gen_of(base);
        if (k >= sizeof g_sym.gen / sizeof g_sym.gen[0]) return false;
        uint32_t end = SYM_INIT_CAP << k;
        size_t n = end - base;
        sym_gen_t* g = &g_sym.gen[k];
        uint64_t bytes = (uint64_t)n * sizeof *g->strings + (uint64_t)n * sizeof *g->segments
                       + (uint64_t)(n / 64) * sizeof *g->facts;
        if (bytes > SIZE_MAX) return false;
        g->strings = ray_sys_alloc((size_t)bytes);
        if (!g->strings) return false;
        g->segments = (void*)(g->strings + n);
        g->facts = (void*)(g->segments + n);
        for (size_t i = 0; i < n / 64; i++)
            for (int f = 0; f < SYM_FACTS; f++) atomic_init(&g->facts[i][f], 0);
        g_sym.str_cap = end;
    }
    return true;
}

static int64_t sym_intern_nolock(uint32_t hash, const char* str, size_t len);

static void sym_clear(void) {
    if (g_sym.arena) ray_arena_destroy(g_sym.arena);
    for (size_t i = 0; i < sizeof g_sym.gen / sizeof g_sym.gen[0]; i++)
        ray_sys_free(g_sym.gen[i].strings);
    ray_sys_free(g_sym.buckets);
    memset(&g_sym, 0, sizeof g_sym);
}

ray_err_t ray_sym_init(void) {
    sym_lock();
    if (g_sym.str_count) {
        sym_unlock();
        return RAY_OK;
    }
    ray_g_sym_audit = getenv("RAY_SYM_AUDIT") != NULL;
    g_sym.bucket_cap = SYM_INIT_CAP;
    g_sym.buckets = ray_sys_alloc(g_sym.bucket_cap * sizeof(uint64_t));
    g_sym.arena = ray_arena_new(1024 * 1024);
    if (!g_sym.buckets || !g_sym.arena || sym_intern_nolock((uint32_t)ray_hash_bytes("", 0), "", 0) != 0) {
        sym_clear();
        sym_unlock();
        return RAY_ERR_OOM;
    }
    atomic_store_explicit(&g_visible, g_sym.str_count, memory_order_release);
    sym_unlock();
    return RAY_OK;
}

/* Runtime shutdown has joined all workers and released borrowed pointers. */
void ray_sym_destroy(void) {
    atomic_store_explicit(&g_visible, 0, memory_order_release);
    sym_clear();
}

static void ht_insert(uint64_t* buckets, uint32_t cap, uint32_t hash, uint32_t id) {
    uint32_t mask = cap - 1;
    uint32_t slot = hash & mask;
    uint64_t entry = ((uint64_t)hash << 32) | ((uint64_t)(id + 1));

    for (;;) {
        if (buckets[slot] == 0) {
            buckets[slot] = entry;
            return;
        }
        slot = (slot + 1) & mask;
    }
}

/* Grow hash table to new_cap (must be power of 2 and > current cap). */
static bool ht_grow_to(uint32_t new_cap) {
    uint64_t bytes = (uint64_t)new_cap * sizeof(uint64_t);
    if (bytes > SIZE_MAX) return false;
    uint64_t* new_buckets = ray_sys_alloc((size_t)bytes);
    if (!new_buckets) return false;

    /* Re-insert all existing entries */
    for (uint32_t i = 0; i < g_sym.bucket_cap; i++) {
        uint64_t e = g_sym.buckets[i];
        if (e == 0) continue;
        uint32_t h = (uint32_t)(e >> 32);
        uint32_t id = (uint32_t)(e & 0xFFFFFFFF) - 1;
        ht_insert(new_buckets, new_cap, h, id);
    }

    ray_sys_free(g_sym.buckets);
    g_sym.buckets = new_buckets;
    g_sym.bucket_cap = new_cap;
    return true;
}

/* --------------------------------------------------------------------------
 * sym_probe — hash-table lookup only.  Returns sym_id for an existing
 * entry or -1 if not present.  No side effects.
 * -------------------------------------------------------------------------- */
static int64_t sym_probe(uint32_t hash, const char* str, size_t len) {
    uint32_t mask = g_sym.bucket_cap - 1;
    uint32_t slot = hash & mask;
    for (;;) {
        uint64_t e = g_sym.buckets[slot];
        if (e == 0) return -1;
        uint32_t e_hash = (uint32_t)(e >> 32);
        if (e_hash == hash) {
            uint32_t e_id = (uint32_t)(e & 0xFFFFFFFF) - 1;
            ray_t* existing = sym_atom(e_id);
            if (ray_str_len(existing) == len &&
                memcmp(ray_str_ptr(existing), str, len) == 0) {
                return (int64_t)e_id;
            }
        }
        slot = (slot + 1) & mask;
    }
}

/* The first component keeps a leading dot (.sys.gc starts with .sys).
 * The shape is permanent, even if a later segment allocation fails. */
static bool sym_dotted_shape(const char* str, size_t len) {
    if (str[len - 1] == '.') return false;
    unsigned parts = 1;
    for (size_t i = 1; i < len; i++) {
        if (str[i] != '.') continue;
        if (str[i + 1] == '.' || ++parts > 255) return false;
    }
    return parts > 1;
}

/* All capacity was reserved before committing the first component. */
static int64_t sym_commit_new(uint32_t hash, const char* str, size_t len, bool has_dot) {
    uint32_t new_id = g_sym.str_count;
    assert(new_id < g_sym.str_cap);
    ray_t* s = ray_arena_str(g_sym.arena, str, len);
    if (!s) return -1;
    uint32_t k = sym_gen_of(new_id);
    g_sym.gen[k].strings[new_id - sym_start(k)] = s;
    atomic_init(sym_seg_slot(new_id), NULL);
    if (has_dot) {
        meta_set(new_id, SYM_HAS_DOT);
        if (sym_dotted_shape(str, len)) meta_set(new_id, SYM_DOTTED);
    }
    g_sym.str_count++;

    ht_insert(g_sym.buckets, g_sym.bucket_cap, hash, new_id);

    return (int64_t)new_id;
}

/* Reserve hash-table, strings-array, and arena capacity for `new_sym_count`
 * new syms plus `arena_bytes` of additional arena usage (for the segs array
 * if we're interning a dotted name).  Returns true on success; on failure
 * returns false with no commits made. */
static bool sym_reserve_capacity(uint32_t new_sym_count, size_t arena_bytes) {
    /* Hash table — grow if adding new_sym_count entries would exceed 70%. */
    uint64_t new_count = (uint64_t)g_sym.str_count + new_sym_count;
    uint32_t target = g_sym.bucket_cap;
    while (new_count * 100 >= (uint64_t)target * 70) {
        if (target >= (UINT32_MAX / 2 + 1)) return false;
        target *= 2;
    }
    if (target > g_sym.bucket_cap) {
        if (!ht_grow_to(target)) return false;
    }

    if (!sym_grow_str_cap((uint32_t)new_count)) return false;

    /* Arena — reserve one chunk large enough for every forthcoming alloc. */
    if (arena_bytes && !ray_arena_reserve(g_sym.arena, arena_bytes)) return false;

    return true;
}

/* An existing ID may become a name without another intern. Record shape
 * here and let ray_sym_segs materialize its components on first use. */
static int64_t sym_intern_nolock(uint32_t hash, const char* str, size_t len) {
    int64_t existing = sym_probe(hash, str, len);
    if (existing >= 0) return existing;
    if (!sym_reserve_capacity(1, ray_sym_bytes_upper(len))) return -1;
    return sym_commit_new(hash, str, len, len && memchr(str, '.', len));
}

/* The first byte belongs to the component even for a leading dot. */
static size_t sym_part_len(const char* p, size_t len) {
    const char* dot = memchr(p + 1, '.', len - 1);
    return dot ? (size_t)(dot - p) : len;
}

static size_t sym_split_bytes(size_t payload) {
    return (32 + payload + 31) & ~(size_t)31;
}

/* Writer lock held. Shape validation bounds the split to 2..255 nonempty
 * components. Reserve the entire split before committing any new spelling,
 * so failure leaves the slot empty for retry and no orphan components. */
static ray_t* sym_cache_segments(uint32_t id) {
    ray_t* name = sym_atom(id);
    const char* p = ray_str_ptr(name);
    const char* end = p + ray_str_len(name);
    typedef struct { const char* p; size_t len; uint32_t hash; int64_t id; } part_t;
    part_t parts[255];
    uint32_t n = 0, missing = 0;
    size_t bytes = 0;
    for (;;) {
        size_t len = sym_part_len(p, (size_t)(end - p));
        uint32_t hash = (uint32_t)ray_hash_bytes(p, len);
        int64_t seen = sym_probe(hash, p, len);
        parts[n++] = (part_t){ p, len, hash, seen };
        if (seen < 0) {
            missing++;
            bytes += ray_sym_bytes_upper(len);
        }
        if (p + len == end) break;
        p += len + 1;
    }

    size_t payload = n * sizeof(int64_t);
    if (!sym_reserve_capacity(missing, bytes + sym_split_bytes(payload))) return NULL;
    ray_t* block = ray_arena_alloc(g_sym.arena, payload);
    if (!block) return NULL;
    block->len = n;
    int64_t* ids = ray_data(block);
    for (uint32_t i = 0; i < n; i++) {
        /* A repeated component may have just been inserted (a.a). */
        part_t* part = &parts[i];
        if (part->id < 0 && i) part->id = sym_probe(part->hash, part->p, part->len);
        if (part->id < 0) part->id = sym_commit_new(part->hash, part->p, part->len, part->p[0] == '.');
        ids[i] = part->id;
    }
    atomic_store_explicit(&g_visible, g_sym.str_count, memory_order_release);
    atomic_store_explicit(sym_seg_slot(id), block, memory_order_release);
    return block;
}

/* A name is a C string: bytes past the first NUL are not part of it. */
static size_t sym_name_len(const char* str, size_t len) {
    const char* nul = len ? memchr(str, 0, len) : NULL;
    return nul ? (size_t)(nul - str) : len;
}

int64_t ray_sym_intern(const char* str, size_t len) {
    len = sym_name_len(str, len);
    return ray_sym_intern_prehashed((uint32_t)ray_hash_bytes(str, len), str, len);
}

int64_t ray_sym_intern_prehashed(uint32_t hash, const char* str, size_t len) {
    sym_lock();
    uint32_t before = g_sym.str_count;
    int64_t id = before ? sym_intern_nolock(hash, str, len) : -1;
    if (before != g_sym.str_count) atomic_store_explicit(&g_visible, g_sym.str_count, memory_order_release);
    sym_unlock();
    return id;
}

int64_t ray_sym_intern_runtime(const char* str, size_t len) {
    return ray_sym_intern(str, len);
}

bool ray_sym_is_dotted(int64_t id) {
    return (uint64_t)id < ray_sym_count() && meta_get((uint32_t)id, SYM_DOTTED);
}

bool ray_sym_has_dot(int64_t id) {
    return (uint64_t)id < ray_sym_count() && meta_get((uint32_t)id, SYM_HAS_DOT);
}

int64_t ray_sym_find_head(int64_t id) {
    if (!ray_sym_is_dotted(id)) return -1;
    ray_t* block = atomic_load_explicit(sym_seg_slot((uint32_t)id), memory_order_acquire);
    if (block) return ((const int64_t*)ray_data(block))[0];
    ray_t* name = sym_atom((uint32_t)id);
    const char* p = ray_str_ptr(name);
    return ray_sym_find(p, sym_part_len(p, ray_str_len(name)));
}

int ray_sym_segs(int64_t id, const int64_t** out_segs) {
    if (!ray_sym_is_dotted(id)) return 0;
    _Atomic(ray_t*)* slot = sym_seg_slot((uint32_t)id);
    ray_t* block = atomic_load_explicit(slot, memory_order_acquire);
    if (!block) {
        sym_lock();
        block = atomic_load_explicit(slot, memory_order_relaxed);
        if (!block) block = sym_cache_segments((uint32_t)id);
        sym_unlock();
        if (!block) return 0;
    }
    if (out_segs) *out_segs = ray_data(block);
    return (int)block->len;
}

int64_t ray_sym_find(const char* str, size_t len) {
    if (!ray_sym_count()) return -1;
    len = sym_name_len(str, len);
    uint32_t hash = (uint32_t)ray_hash_bytes(str, len);
    sym_lock();
    int64_t id = sym_probe(hash, str, len);
    sym_unlock();
    return id;
}

ray_t* ray_sym_str(int64_t id) {
    return (uint64_t)id < ray_sym_count() ? sym_atom((uint32_t)id) : NULL;
}

uint32_t ray_sym_stats(size_t* bytes) {
    sym_lock();
    uint32_t count = ray_sym_count();
    *bytes = ray_sys_mapped_bytes(g_sym.buckets) + ray_arena_mapped_bytes(g_sym.arena);
    for (size_t k = 0; k < sizeof g_sym.gen / sizeof g_sym.gen[0]; k++)
        *bytes += ray_sys_mapped_bytes(g_sym.gen[k].strings);
    sym_unlock();
    return count;
}

bool ray_sym_ensure_cap(uint32_t needed) {
    sym_lock();
    uint32_t n = g_sym.str_count;
    bool ok = n && (needed <= n || sym_reserve_capacity(needed - n, 0));
    sym_unlock();
    return ok;
}

/* IPC, casts and loaders may all supply slices that die immediately.
 * A bounded direct-mapped memo copies bytes only on a miss.
 * A hash match always needs a byte comparison. */
enum { SYM_BATCH_MIN = 256, SYM_BATCH_MAX = 16384, SYM_BATCH_BYTES_PER_SLOT = 8 };
typedef struct { int64_t id; uint32_t hash, off, len; } sym_hit_t;
struct ray_sym_batch {
    uint64_t seen, misses;
    uint32_t cap, used;
    sym_hit_t slots[];
};

ray_sym_batch_t* ray_sym_batch_new(uint64_t count) {
    if (count && count < SYM_BATCH_MIN) return NULL;
    uint32_t cap = SYM_BATCH_MIN;
    while (cap < count && cap < SYM_BATCH_MAX) cap *= 2;
    ray_sym_batch_t* b = ray_calloc_raw(sizeof *b + cap * (sizeof(sym_hit_t) + SYM_BATCH_BYTES_PER_SLOT));
    if (b) b->cap = cap;
    return b;
}

void ray_sym_batch_free(ray_sym_batch_t* b) {
    if (b) ray_free_raw(b);
}

int64_t ray_sym_batch_name(ray_sym_batch_t* b, const char* str, size_t len) {
    if (!len) return 0;
    uint32_t h = (uint32_t)ray_hash_bytes(str, len);
    if (!b || !b->cap) return ray_sym_intern_prehashed(h, str, len);
    sym_hit_t* m = &b->slots[h & (b->cap - 1)];
    char* text = (char*)(b->slots + b->cap);
    b->seen++;
    if (m->hash == h && m->len == len && !memcmp(text + m->off, str, len)) return m->id;
    int64_t id = ray_sym_intern_prehashed(h, str, len);
    if (id >= 0 && len <= SYM_BATCH_BYTES_PER_SLOT * b->cap - b->used) {
        memcpy(text + b->used, str, len);
        *m = (sym_hit_t){ id, h, b->used, (uint32_t)len };
        b->used += (uint32_t)len;
    }
    /* Allow the initial cold misses, then bypass when over half miss. */
    if (++b->misses > b->cap && b->misses > b->seen / 2) b->cap = 0;
    return id;
}

int64_t ray_sym_batch_intern(ray_sym_batch_t* b, const char* str, size_t len) {
    if (!b || !b->cap) return ray_sym_intern(str, len);
    return ray_sym_batch_name(b, str, sym_name_len(str, len));
}
