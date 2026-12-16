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
#include "core/platform.h"
#include "mem/sys.h"
#include "mem/arena.h"
#include "ops/hash.h"
#include <string.h>
#include <stdlib.h>
#include <stdatomic.h>
#if defined(RAY_OS_WINDOWS)
#  include <windows.h>
#  define sym_yield() SwitchToThread()
#else
#  include <sched.h>
#  define sym_yield() sched_yield()
#endif

/* Lock-free interning, after Rayforce's src/table/sym.c (MIT).
 *
 * Hash: open addressing over words hash32 << 32 | (ref + 2), ref naming the
 * atom (sym_ref); 0 is an empty slot, 1 a sealed one.  A slot changes once,
 * from empty to a word or to sealed.  An insert CASes its word into the
 * first empty slot of the name's chain.  A table 5/8 full gets a twice
 * larger one linked behind it; inserters then move it 256 slots at a time,
 * sealing empties and copying words, and a search meeting a sealed slot goes
 * on in the next table.  Replaced tables are kept until destroy.
 *
 * Ids: the thread whose CAS put a new name in takes the next id by
 * fetch-add, sets the facts bits, stores the id word in the atom (aux bytes
 * 4-7) with SYM_ID_FINAL and last strings[id].  A thread finding a name whose
 * id is not final waits for it, and a read of the id waits for its slot.  ray_sym_count covers every id
 * taken before the call, each with its string: it waits out a taker still
 * storing one, so takers never wait for one another.
 *
 * Atoms are bumped from a chunk the thread owns (its first few from a
 * shared one).  No path takes a lock. */
#define SYM_LOAD(p)      __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define SYM_STORE(p, v)  __atomic_store_n((p), (v), __ATOMIC_RELEASE)
#define SYM_CAS(p, e, v) __atomic_compare_exchange_n((p), (e), (v), false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)

#define SYM_GEN0_LOG2 8u
#define SYM_INIT_CAP  (1u << SYM_GEN0_LOG2)
#define SYM_NGEN      (32u - SYM_GEN0_LOG2)
#define SYM_SLACK     4096u                 /* generations are made this many ids ahead */
#define SYM_ID_FINAL  0x80000000u
#define SYM_ID_DEAD   0x7FFFFFFFu           /* also the id limit */
#define SYM_W_EMPTY   ((uint64_t)0)
#define SYM_W_SEALED  ((uint64_t)1)
#define SYM_MIG_CHUNK 256u
enum { SYM_DOTTED, SYM_HAS_DOT, SYM_FACTS };

typedef struct sym_tab {
    uint32_t cap, mask, nchunks;
    uint32_t growing;                       /* a thread is making `next` */
    struct sym_tab* next;
    uint8_t* moved;                         /* one byte per chunk copied whole */
    uint32_t claim, done;
    uint64_t slots[];
} sym_tab_t;

/* A chunk is addressed in 1 MiB windows: ref = window << 15 | offset / 32.
 * The last window is left out, so a ref plus the word's tag stays in 32 bits. */
typedef struct sym_chunk {
    _Alignas(32) struct sym_chunk* next;
    size_t bytes, used;
    uint32_t win0;
} sym_chunk_t;
_Static_assert(sizeof(sym_chunk_t) == 32, "atoms stay 32-byte aligned behind the chunk header");
#define SYM_WIN_SHIFT    20
#define SYM_WIN_BYTES    ((size_t)1 << SYM_WIN_SHIFT)
#define SYM_MAX_WIN      ((1u << 17) - 1)
#define SYM_CHUNK_MAX    ((size_t)16 << 20)
#define SYM_SHARED_FIRST 64u
#define SYM_SHARED_MAXSZ 1024u
static char* g_sym_win[SYM_MAX_WIN];

/* Generation k is one block: strings, then segment blocks, then facts. */
static struct {
    sym_tab_t* root;
    sym_tab_t* first;
    ray_t** gen[SYM_NGEN];
    uint32_t gen_cap, gen_growing, nwin;
    sym_chunk_t* chunks;
    sym_chunk_t* shared;
    _Alignas(64) uint32_t count;            /* ids taken */
    _Atomic(uint32_t) visible;
} g_sym;
static uint64_t g_sym_life;                 /* tables made: ties a thread's chunk to one */

static _Thread_local struct {
    sym_chunk_t* c;
    uint64_t life;
    size_t next_bytes;
    uint32_t nshared;
} tl_sym;

static inline void sym_relax(void) {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#endif
}

/* Generation zero owns [0,256), then [256,512), [512,1024), ... */
static inline uint32_t sym_gen_of(uint32_t id) {
    return 31u - (uint32_t)__builtin_clz((id >> (SYM_GEN0_LOG2 - 1)) | 1u);
}
static inline uint32_t sym_start(uint32_t k) { return k ? (SYM_INIT_CAP / 2) << k : 0; }
static inline uint32_t sym_gen_n(uint32_t k) { return k ? sym_start(k) : SYM_INIT_CAP; }
static inline uint64_t sym_gen_bytes(uint32_t k) {
    uint64_t n = sym_gen_n(k);
    return 2 * n * sizeof(ray_t*) + n / 64 * SYM_FACTS * sizeof(uint64_t);
}
static inline ray_t** sym_slot(ray_t** g, uint32_t id) { return g + (id - sym_start(sym_gen_of(id))); }
static inline ray_t** sym_seg_slot(ray_t** g, uint32_t id) { return sym_slot(g, id) + sym_gen_n(sym_gen_of(id)); }
static inline uint64_t* sym_fact(ray_t** g, uint32_t id, int fact) {
    uint32_t k = sym_gen_of(id);
    return (uint64_t*)(void*)(g + 2 * (size_t)sym_gen_n(k)) + ((id - sym_start(k)) >> 6) * SYM_FACTS + fact;
}
static inline uint32_t* sym_idw(ray_t* a) { return (uint32_t*)(void*)&a->aux[4]; }

static void sym_spin(uint32_t spins) {
    if ((spins & 255) == 255) sym_yield(); else sym_relax();
}

/* Every id taken so far, once each has its string: an id any caller holds
 * is below it, and a taker still storing one is waited out here, not by
 * the takers. */
uint32_t ray_sym_count(void) {
    uint32_t v = atomic_load_explicit(&g_sym.visible, memory_order_acquire), p = v;
    uint32_t c = __atomic_load_n(&g_sym.count, __ATOMIC_RELAXED);
    for (uint32_t spins = 0; p < c && p < SYM_ID_DEAD; ) {
        ray_t** g = SYM_LOAD(&g_sym.gen[sym_gen_of(p)]);
        if (g && SYM_LOAD(sym_slot(g, p))) p++;
        else sym_spin(spins++);
    }
    while (v < p && !atomic_compare_exchange_weak_explicit(&g_sym.visible, &v, p, memory_order_acq_rel,
                                                           memory_order_acquire)) {}
    return v > p ? v : p;
}

/* The atom of an id, or NULL for one never taken.  A finder may hold an id
 * whose taker has not stored the slot yet: that is waited out. */
static ray_t* sym_get(int64_t id) {
    if ((uint64_t)id >= SYM_ID_DEAD) return NULL;
    for (uint32_t spins = 0;; sym_spin(spins++)) {
        ray_t** g = SYM_LOAD(&g_sym.gen[sym_gen_of((uint32_t)id)]);
        ray_t* e = g ? SYM_LOAD(sym_slot(g, (uint32_t)id)) : NULL;
        if (e || (uint64_t)id >= __atomic_load_n(&g_sym.count, __ATOMIC_RELAXED)) return e;
    }
}

/* Only for an id sym_get resolved: its generation exists. */
static bool sym_fact_get(int64_t id, int fact) {
    ray_t** g = SYM_LOAD(&g_sym.gen[sym_gen_of((uint32_t)id)]);
    return (SYM_LOAD(sym_fact(g, (uint32_t)id, fact)) >> (id & 63)) & 1;
}

static inline uint32_t sym_ref(const sym_chunk_t* c, const void* atom) {
    size_t off = (size_t)((const char*)atom - (const char*)c);
    return ((c->win0 + (uint32_t)(off >> SYM_WIN_SHIFT)) << 15) |
           (uint32_t)((off & (SYM_WIN_BYTES - 1)) >> 5);
}
static inline uint64_t sym_word(const sym_chunk_t* c, const void* atom, uint32_t hash) {
    return ((uint64_t)hash << 32) | ((uint64_t)sym_ref(c, atom) + 2);
}
static inline ray_t* sym_word_atom(uint64_t w) {
    uint32_t ref = (uint32_t)w - 2;
    return (ray_t*)(void*)(__atomic_load_n(&g_sym_win[ref >> 15], __ATOMIC_RELAXED) +
                           ((size_t)(ref & 0x7FFF) << 5));
}

static sym_chunk_t* sym_chunk_new(size_t bytes) {
    uint32_t nw = (uint32_t)((bytes + SYM_WIN_BYTES - 1) >> SYM_WIN_SHIFT);
    if (nw > SYM_MAX_WIN) return NULL;
    sym_chunk_t* c = ray_sys_alloc(bytes);
    if (!c) return NULL;
    uint32_t w0 = __atomic_fetch_add(&g_sym.nwin, nw, __ATOMIC_SEQ_CST);
    if (w0 > SYM_MAX_WIN - nw) {
        __atomic_fetch_sub(&g_sym.nwin, nw, __ATOMIC_SEQ_CST);
        ray_sys_free(c);
        return NULL;
    }
    c->bytes = bytes;
    c->used = sizeof(sym_chunk_t);
    c->win0 = w0;
    for (uint32_t i = 0; i < nw; i++)
        SYM_STORE(&g_sym_win[w0 + i], (char*)c + ((size_t)i << SYM_WIN_SHIFT));
    sym_chunk_t* head = SYM_LOAD(&g_sym.chunks);
    do { c->next = head; } while (!SYM_CAS(&g_sym.chunks, &head, c));
    return c;
}

static void sym_tl_check(void) {
    uint64_t life = __atomic_load_n(&g_sym_life, __ATOMIC_RELAXED);
    if (RAY_UNLIKELY(tl_sym.life != life)) {
        tl_sym.c = NULL;
        tl_sym.life = life;
        tl_sym.next_bytes = SYM_WIN_BYTES;
        tl_sym.nshared = 0;
    }
}

static void* sym_bump(sym_chunk_t* c, size_t sz, sym_chunk_t** out) {
    void* p = (char*)c + c->used;
    c->used += sz;
    *out = c;
    return p;
}

static void* sym_chunk_take(sym_chunk_t* c, size_t sz, sym_chunk_t** out) {
    tl_sym.c = c;
    if (tl_sym.next_bytes < SYM_CHUNK_MAX) tl_sym.next_bytes *= 2;
    return sym_bump(c, sz, out);
}

/* `sz` bytes, a multiple of 32, and the chunk holding them; NULL when out of
 * memory or windows.  A thread that loses the race to replace the full
 * shared chunk keeps the chunk it made as its own. */
static void* sym_alloc(size_t sz, sym_chunk_t** out) {
    sym_tl_check();
    sym_chunk_t* c = tl_sym.c;
    if (c && c->bytes - c->used >= sz) return sym_bump(c, sz, out);
    while (!c && tl_sym.nshared < SYM_SHARED_FIRST && sz <= SYM_SHARED_MAXSZ) {
        sym_chunk_t* s = SYM_LOAD(&g_sym.shared);
        if (s) {
            size_t off = __atomic_fetch_add(&s->used, sz, __ATOMIC_RELAXED);
            if (off <= s->bytes && s->bytes - off >= sz) {
                tl_sym.nshared++;
                *out = s;
                return (char*)s + off;
            }
        }
        sym_chunk_t* ns = sym_chunk_new(SYM_WIN_BYTES);
        if (!ns) return NULL;
        if (!SYM_CAS(&g_sym.shared, &s, ns)) return sym_chunk_take(ns, sz, out);
    }
    size_t bytes = tl_sym.next_bytes;
    if (sz + sizeof(sym_chunk_t) > bytes / 2) bytes += (sz + sizeof(sym_chunk_t) + 31) & ~(size_t)31;
    c = sym_chunk_new(bytes);
    return c ? sym_chunk_take(c, sz, out) : NULL;
}

/* Give back an allocation no other thread has seen, if it is still last. */
static void sym_alloc_undo(sym_chunk_t* c, void* p, size_t sz) {
    if (c == tl_sym.c && (char*)c + c->used == (char*)p + sz) c->used -= sz;
}

/* The generations cover every id below `upto`; false when out of memory. */
static bool sym_gen_reserve(uint64_t upto) {
    if (upto > SYM_ID_DEAD) upto = SYM_ID_DEAD;
    for (;;) {
        uint32_t cap = SYM_LOAD(&g_sym.gen_cap);
        if (upto <= cap) return true;
        uint32_t k = sym_gen_of(cap);
        ray_t** p = sym_gen_bytes(k) <= SIZE_MAX ? ray_sys_alloc((size_t)sym_gen_bytes(k)) : NULL;
        if (!p) {
            if (SYM_LOAD(&g_sym.gen_cap) > cap) continue;
            return false;
        }
        ray_t** none = NULL;
        if (!SYM_CAS(&g_sym.gen[k], &none, p)) ray_sys_free(p);
        uint32_t end = sym_start(k) + sym_gen_n(k);
        while (cap < end && !SYM_CAS(&g_sym.gen_cap, &cap, end)) {}
    }
}

/* Room for `need` more ids after count `c`, SYM_SLACK ahead.  One thread
 * makes the next generation; the others go on while half the slack is left. */
static bool sym_ids_room(uint32_t c, uint32_t need) {
    uint64_t want = (uint64_t)c + need + SYM_SLACK;
    if (RAY_LIKELY(want <= SYM_LOAD(&g_sym.gen_cap))) return true;
    if ((uint64_t)c + need > SYM_ID_DEAD) return false;
    if (__atomic_exchange_n(&g_sym.gen_growing, 1, __ATOMIC_ACQ_REL) &&
        (uint64_t)c + need + SYM_SLACK / 2 <= SYM_LOAD(&g_sym.gen_cap))
        return true;
    bool ok = sym_gen_reserve(want);
    SYM_STORE(&g_sym.gen_growing, 0);
    return ok;
}

static sym_tab_t* sym_tab_new(uint32_t cap) {
    uint64_t want = sizeof(sym_tab_t) + (uint64_t)cap * sizeof(uint64_t) + (cap + SYM_MIG_CHUNK - 1) / SYM_MIG_CHUNK;
    if (want > SIZE_MAX) return NULL;
    size_t bytes = (size_t)want;
    sym_tab_t* t = ray_sys_alloc(bytes);   /* a fresh mapping reads as zero */
    if (!t) return NULL;
    /* fault it in here, a sys.c page at a time: movers from many threads contend on page-table locks */
    for (size_t off = 0; off < bytes; off += 4096) ((volatile char*)t)[off] = 0;
    t->cap = cap;
    t->mask = cap - 1;
    t->nchunks = (cap + SYM_MIG_CHUNK - 1) / SYM_MIG_CHUNK;
    t->moved = (uint8_t*)(t->slots + cap);
    return t;
}

static sym_tab_t* sym_tab_newest(void) {
    sym_tab_t* t = SYM_LOAD(&g_sym.root);
    for (sym_tab_t* n; (n = SYM_LOAD(&t->next)); ) t = n;
    return t;
}

/* The table after t, made with `cap` slots if there is none; NULL when out
 * of memory and no thread made one. */
static sym_tab_t* sym_tab_link(sym_tab_t* t, uint32_t cap) {
    sym_tab_t* n = SYM_LOAD(&t->next);
    if (n) return n;
    sym_tab_t* nt = sym_tab_new(cap);
    if (!nt) return SYM_LOAD(&t->next);
    if (SYM_CAS(&t->next, &n, nt)) return nt;
    ray_sys_free(nt);
    return n;
}

static sym_tab_t* sym_tab_next_forced(sym_tab_t* t) {
    return t->cap >= 0x80000000u ? SYM_LOAD(&t->next) : sym_tab_link(t, t->cap * 2);
}

/* A place in a name's chain: a lookup that ends at an empty slot leaves the
 * insert there, since the slots it passed never change. */
typedef struct { sym_tab_t* t; uint32_t i, home; } sym_cur_t;

static inline sym_cur_t sym_cur(sym_tab_t* t, uint32_t hash) {
    return (sym_cur_t){ t, hash & t->mask, hash & t->mask };
}

/* The atom of `str` from c on.  When there is none: NULL for a lookup
 * (word 0), else `mine` once `word` is in the first empty slot of the chain
 * (NULL: full table and no next one).  A sealed slot, or a chain that wraps
 * the table, ends the table for this name: the search goes on in the next. */
static ray_t* sym_probe(sym_cur_t* c, uint32_t hash, const char* str, size_t len, ray_t* mine, uint64_t word) {
    for (;;) {
        sym_tab_t* t = c->t;
        for (;;) {
            uint64_t w = SYM_LOAD(&t->slots[c->i]);
            if (w == SYM_W_EMPTY) {
                if (!word) return NULL;
                if (SYM_CAS(&t->slots[c->i], &w, word)) return mine;
            }
            if (w == SYM_W_SEALED) break;
            if ((uint32_t)(w >> 32) == hash) {
                ray_t* e = sym_word_atom(w);
                if (ray_str_len(e) == len && memcmp(ray_str_ptr(e), str, len) == 0) return e;
            }
            c->i = (c->i + 1) & t->mask;
            if (RAY_UNLIKELY(c->i == c->home)) {
                if (word ? !sym_tab_next_forced(t) : !SYM_LOAD(&t->next)) return NULL;
                break;
            }
        }
        *c = sym_cur(SYM_LOAD(&t->next), hash);
    }
}

/* A moved slot's copy: any number of threads may copy the same word. */
static bool sym_insert_word(sym_tab_t* t, uint64_t word) {
    uint32_t hash = (uint32_t)(word >> 32);
    for (;;) {
        uint32_t home = hash & t->mask, i = home;
        for (;;) {
            uint64_t w = SYM_LOAD(&t->slots[i]);
            if (w == SYM_W_EMPTY && SYM_CAS(&t->slots[i], &w, word)) return true;
            if (w == word) return true;
            if (w == SYM_W_SEALED) break;
            i = (i + 1) & t->mask;
            if (RAY_UNLIKELY(i == home)) {
                if (!sym_tab_next_forced(t)) return false;
                break;
            }
        }
        t = SYM_LOAD(&t->next);
    }
}

static void sym_migrate_chunk(sym_tab_t* t, sym_tab_t* nt, uint32_t ci) {
    uint64_t words[SYM_MIG_CHUNK];
    uint32_t n = 0, end = (ci + 1) * SYM_MIG_CHUNK;
    if (end > t->cap) end = t->cap;
    for (uint32_t i = ci * SYM_MIG_CHUNK; i < end; i++) {
        uint64_t w = SYM_LOAD(&t->slots[i]);
        if (w == SYM_W_EMPTY && SYM_CAS(&t->slots[i], &w, SYM_W_SEALED)) continue;
        if (w != SYM_W_SEALED) words[n++] = w;
    }
    for (uint32_t j = 0; j < n; j++)
        if (!sym_insert_word(nt, words[j])) return;   /* out of memory: a later helper copies it */
    if (__atomic_exchange_n(&t->moved[ci], 1, __ATOMIC_ACQ_REL) == 0)
        __atomic_fetch_add(&t->done, 1, __ATOMIC_SEQ_CST);
}

/* Move one chunk of the root table: one no thread took, else one not done
 * (its mover may have stalled).  The root moves on when all are done. */
static void sym_help(void) {
    sym_tab_t* t = SYM_LOAD(&g_sym.root);
    sym_tab_t* nt = SYM_LOAD(&t->next);
    if (!nt) return;
    uint32_t ci = __atomic_load_n(&t->claim, __ATOMIC_RELAXED);
    if (ci < t->nchunks) ci = __atomic_fetch_add(&t->claim, 1, __ATOMIC_SEQ_CST);
    if (ci < t->nchunks) {
        sym_migrate_chunk(t, nt, ci);
        if (SYM_LOAD(&t->done) < t->nchunks) return;
    } else if (SYM_LOAD(&t->done) < t->nchunks) {
        /* every chunk marked moved is copied, even one its mover has not counted yet */
        uint32_t j = 0;
        while (j < t->nchunks && SYM_LOAD(&t->moved[j])) j++;
        if (j < t->nchunks) {
            sym_migrate_chunk(t, nt, j);
            return;
        }
    }
    (void)SYM_CAS(&g_sym.root, &t, nt);
}

/* The newest table gets a next one at 5/8 full.  One thread makes it; the
 * others make one only when the table is nearly full. */
static void sym_maybe_grow(uint64_t c) {
    sym_tab_t* t = sym_tab_newest();
    if (RAY_LIKELY(c * 8 < (uint64_t)t->cap * 5) || t->cap >= 0x80000000u) return;
    if (__atomic_exchange_n(&t->growing, 1, __ATOMIC_ACQ_REL) && c * 16 < (uint64_t)t->cap * 15) return;
    (void)sym_tab_link(t, t->cap * 2);
}

/* The hash holds `target` names under 5/8 full, moved over whole. */
static bool sym_hash_reserve(uint64_t target) {
    for (sym_tab_t* t; target * 8 >= (uint64_t)(t = sym_tab_newest())->cap * 5; ) {
        uint32_t cap = t->cap;
        while (target * 8 >= (uint64_t)cap * 5) {
            if (cap >= 0x80000000u) return false;
            cap *= 2;
        }
        if (!sym_tab_link(t, cap)) return false;
    }
    while (SYM_LOAD(&SYM_LOAD(&g_sym.root)->next)) sym_help();
    return true;
}

/* The first component keeps a leading dot (.sys.gc starts with .sys). */
static bool sym_dotted_shape(const char* str, size_t len) {
    if (str[len - 1] == '.') return false;
    unsigned parts = 1;
    for (size_t i = 1; i < len; i++) {
        if (str[i] != '.') continue;
        if (str[i + 1] == '.' || ++parts > 255) return false;
    }
    return parts > 1;
}

/* The id of the name this thread's CAS put into the hash; -1 when none is left. */
static int64_t sym_assign(ray_t* e, const char* str, size_t len) {
    uint32_t n = __atomic_fetch_add(&g_sym.count, 1, __ATOMIC_SEQ_CST);
    if (RAY_UNLIKELY(n >= SYM_ID_DEAD)) {
        SYM_STORE(sym_idw(e), SYM_ID_DEAD);
        return -1;
    }
    ray_t** g;
    /* sym_ids_room made it ahead, unless SYM_SLACK ids were taken since */
    while (RAY_UNLIKELY(!(g = SYM_LOAD(&g_sym.gen[sym_gen_of(n)]))))
        if (!sym_gen_reserve((uint64_t)n + 1)) sym_yield();
    uint64_t bit = (uint64_t)1 << (n & 63);
    if (len && memchr(str, '.', len)) {
        __atomic_fetch_or(sym_fact(g, n, SYM_HAS_DOT), bit, __ATOMIC_RELEASE);
        if (sym_dotted_shape(str, len)) __atomic_fetch_or(sym_fact(g, n, SYM_DOTTED), bit, __ATOMIC_RELEASE);
    }
    /* the id word first: once the slot shows the atom, nothing writes it again */
    SYM_STORE(sym_idw(e), n | SYM_ID_FINAL);
    SYM_STORE(sym_slot(g, n), e);
    return (int64_t)n;
}

/* The id of a name in the hash, waiting out the thread still giving it one. */
static int64_t sym_entry_id(ray_t* e) {
    for (uint32_t spins = 0;; spins++) {
        uint32_t v = SYM_LOAD(sym_idw(e));
        if (RAY_LIKELY(v & SYM_ID_FINAL)) return (int64_t)(v & ~SYM_ID_FINAL);
        if (v == SYM_ID_DEAD) return -1;
        sym_spin(spins);
    }
}

/* An atom is built whole before its word is shown; one that loses the CAS
 * to the same name was never seen and goes back to the chunk. */
static int64_t sym_intern_h(uint32_t hash, const char* str, size_t len) {
    sym_cur_t cur = sym_cur(SYM_LOAD(&g_sym.root), hash);
    ray_t* e = sym_probe(&cur, hash, str, len, NULL, 0);
    if (e) return sym_entry_id(e);
    size_t bytes = ray_arena_str_bytes(len);
    sym_chunk_t* c;
    void* at = sym_alloc(bytes, &c);
    if (!at) return -1;
    if (!sym_ids_room(__atomic_load_n(&g_sym.count, __ATOMIC_RELAXED), 1)) {
        sym_alloc_undo(c, at, bytes);
        return -1;
    }
    ray_t* me = ray_arena_str_at(at, str, len);
    e = sym_probe(&cur, hash, str, len, me, sym_word(c, me, hash));
    if (e != me) {
        sym_alloc_undo(c, at, bytes);
        return e ? sym_entry_id(e) : -1;
    }
    int64_t id = sym_assign(me, str, len);
    if (id >= 0) {
        sym_maybe_grow((uint64_t)id);
        sym_help();
    }
    return id;
}

static void sym_clear(void) {
    for (sym_tab_t* t = g_sym.first, *n; t; t = n) {
        n = t->next;
        ray_sys_free(t);
    }
    for (uint32_t k = 0; k < SYM_NGEN; k++) ray_sys_free(g_sym.gen[k]);
    for (sym_chunk_t* c = g_sym.chunks, *n; c; c = n) {
        n = c->next;
        ray_sys_free(c);
    }
    memset(&g_sym, 0, sizeof g_sym);
}

/* Before any other thread uses the table, as runtime creation does. */
ray_err_t ray_sym_init(void) {
    if (ray_sym_count()) return RAY_OK;
    ray_g_sym_audit = getenv("RAY_SYM_AUDIT") != NULL;
    __atomic_fetch_add(&g_sym_life, 1, __ATOMIC_RELAXED);
    g_sym.first = sym_tab_new(SYM_INIT_CAP);
    SYM_STORE(&g_sym.root, g_sym.first);
    if (!g_sym.first || sym_intern_h((uint32_t)ray_hash_bytes("", 0), "", 0) != 0) {
        sym_clear();
        return RAY_ERR_OOM;
    }
    return RAY_OK;
}

/* Runtime shutdown has joined all workers and released borrowed pointers. */
void ray_sym_destroy(void) {
    atomic_store_explicit(&g_sym.visible, 0, memory_order_release);
    sym_clear();
}

/* The first byte belongs to the component even for a leading dot. */
static size_t sym_part_len(const char* p, size_t len) {
    const char* dot = memchr(p + 1, '.', len - 1);
    return dot ? (size_t)(dot - p) : len;
}

/* Shape validation bounds the split to 2..255 nonempty components.  Racing
 * threads intern the same components; the first block CASed in is kept. */
static ray_t* sym_cache_segments(int64_t id, ray_t* name) {
    const char* p = ray_str_ptr(name);
    const char* end = p + ray_str_len(name);
    int64_t ids[255];
    uint32_t n = 0;
    for (;;) {
        size_t len = sym_part_len(p, (size_t)(end - p));
        if ((ids[n++] = sym_intern_h((uint32_t)ray_hash_bytes(p, len), p, len)) < 0) return NULL;
        if (p + len == end) break;
        p += len + 1;
    }
    size_t payload = n * sizeof(int64_t), bytes = 32 + ((payload + 31) & ~(size_t)31);
    sym_chunk_t* c;
    ray_t* block = sym_alloc(bytes, &c);
    if (!block) return NULL;
    memset(block, 0, 32);
    block->len = n;
    memcpy(ray_data(block), ids, payload);
    ray_t* won = NULL;
    if (SYM_CAS(sym_seg_slot(SYM_LOAD(&g_sym.gen[sym_gen_of((uint32_t)id)]), (uint32_t)id), &won, block))
        return block;
    sym_alloc_undo(c, block, bytes);
    return won;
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
    return SYM_LOAD(&g_sym.root) ? sym_intern_h(hash, str, len) : -1;
}

int64_t ray_sym_intern_runtime(const char* str, size_t len) {
    return ray_sym_intern(str, len);
}

bool ray_sym_is_dotted(int64_t id) {
    return sym_get(id) && sym_fact_get(id, SYM_DOTTED);
}

bool ray_sym_has_dot(int64_t id) {
    return sym_get(id) && sym_fact_get(id, SYM_HAS_DOT);
}

static ray_t* sym_segs_block(int64_t id) {
    ray_t** g = SYM_LOAD(&g_sym.gen[sym_gen_of((uint32_t)id)]);
    return SYM_LOAD(sym_seg_slot(g, (uint32_t)id));
}

int64_t ray_sym_find_head(int64_t id) {
    if (!ray_sym_is_dotted(id)) return -1;
    ray_t* block = sym_segs_block(id);
    if (block) return ((const int64_t*)ray_data(block))[0];
    ray_t* name = sym_get(id);
    const char* p = ray_str_ptr(name);
    return ray_sym_find(p, sym_part_len(p, ray_str_len(name)));
}

int ray_sym_segs(int64_t id, const int64_t** out_segs) {
    if (!ray_sym_is_dotted(id)) return 0;
    ray_t* block = sym_segs_block(id);
    if (!block && !(block = sym_cache_segments(id, sym_get(id)))) return 0;
    if (out_segs) *out_segs = ray_data(block);
    return (int)block->len;
}

int64_t ray_sym_find(const char* str, size_t len) {
    sym_tab_t* root = SYM_LOAD(&g_sym.root);
    if (!root) return -1;
    len = sym_name_len(str, len);
    uint32_t hash = (uint32_t)ray_hash_bytes(str, len);
    sym_cur_t cur = sym_cur(root, hash);
    ray_t* e = sym_probe(&cur, hash, str, len, NULL, 0);
    return e ? sym_entry_id(e) : -1;
}

ray_t* ray_sym_str(int64_t id) {
    return sym_get(id);
}

uint32_t ray_sym_stats(size_t* bytes) {
    uint32_t count = ray_sym_count();
    *bytes = 0;
    if (!count) return 0;
    for (sym_tab_t* t = SYM_LOAD(&g_sym.first); t; t = SYM_LOAD(&t->next)) *bytes += ray_sys_mapped_bytes(t);
    for (uint32_t k = 0; k < SYM_NGEN; k++) *bytes += ray_sys_mapped_bytes(SYM_LOAD(&g_sym.gen[k]));
    for (sym_chunk_t* c = SYM_LOAD(&g_sym.chunks); c; c = c->next) *bytes += ray_sys_mapped_bytes(c);
    return count;
}

bool ray_sym_ensure_cap(uint32_t needed) {
    return ray_sym_count() && sym_gen_reserve(needed) && sym_hash_reserve(needed);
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
