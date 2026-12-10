// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* q_symmap — THE symbol id (>= 0) -> ordinal map: open addressing over a power-of-two table at most half full, so a
 * probe always ends.  The caller owns what an ordinal means and how long the map lives; an ordinal's address lasts
 * until the next put. */
#ifndef Q_SYMMAP_H
#define Q_SYMMAP_H

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct { int64_t sym, ord; } q_symcell_t;     /* empty: sym < 0, its ord -1 (all bytes 0xff) */
typedef struct { q_symcell_t* cell; uint64_t mask, used; } q_symmap_t;

/* sym's cell in the mask + 1 cells, or the empty cell it would take */
static inline q_symcell_t* q_symmap_cell(const q_symcell_t* cell, uint64_t mask, int64_t sym) {
    uint64_t h = ((uint64_t)sym * 0x9E3779B97F4A7C15ull) >> 32;
    while (cell[h & mask].sym >= 0 && cell[h & mask].sym != sym) h++;
    return (q_symcell_t*)&cell[h & mask];
}

/* cap a power of two; false on OOM */
static inline bool q_symmap_init(q_symmap_t* m, uint64_t cap) {
    m->cell = (q_symcell_t*)malloc(cap * sizeof *m->cell);
    m->mask = cap - 1;
    m->used = 0;
    if (m->cell) memset(m->cell, 0xff, cap * sizeof *m->cell);
    return m->cell != NULL;
}

static inline void q_symmap_free(q_symmap_t* m) {
    free(m->cell);
    m->cell = NULL;
}

/* q_symmap_put's insert into c, the empty cell sym probed to */
static inline int64_t* q_symmap_add(q_symmap_t* m, q_symcell_t* c, int64_t sym) {
    if (2 * (m->used + 1) > m->mask + 1) {
        q_symmap_t g;
        if (!q_symmap_init(&g, 2 * (m->mask + 1))) return NULL;
        for (uint64_t i = 0; i <= m->mask; i++)
            if (m->cell[i].sym >= 0) *q_symmap_cell(g.cell, g.mask, m->cell[i].sym) = m->cell[i];
        g.used = m->used;
        free(m->cell);
        *m = g;
        c = q_symmap_cell(m->cell, m->mask, sym);
    }
    c->sym = sym;
    m->used++;
    return &c->ord;
}

/* sym's ordinal, -1 when just added; NULL when the map cannot grow */
static inline int64_t* q_symmap_put(q_symmap_t* m, int64_t sym) {
    q_symcell_t* c = q_symmap_cell(m->cell, m->mask, sym);
    return c->sym >= 0 ? &c->ord : q_symmap_add(m, c, sym);
}

static inline int64_t q_symmap_get(const q_symmap_t* m, int64_t sym) {
    return m->cell ? q_symmap_cell(m->cell, m->mask, sym)->ord : -1;
}

#endif
