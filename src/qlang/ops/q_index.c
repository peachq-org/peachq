// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* q_index — the one-code-path index/amend family (contract in q_index.h). */
#include "qlang/q_count.h"
#include "qlang/ops/q_index.h"
#include "mem/cow.h"            /* ray_rc_sole — an item read into the atom the caller alone holds */
#include "qlang/ops/q_bang.h"   /* q_bang — the `!` verb, which rebuilds a selection */
#include "qlang/ops/q_dollar.h" /* q_dollar_cast — the int/long miss cast to its domain */
#include "qlang/ops/q_table.h"  /* the keyed write's shape law and row-append home */
#include "qlang/io/q_splay.h"   /* q_splay_deferred_map — a deferred table met by an index */
#include "qlang/eval/q_eval.h"
#include "qlang/base/q_err.h"
#include "qlang/q_registry_internal.h"
#include "qlang/base/q_type.h"       /* the type/shape axes: keyed, nested, iter */
#include "lang/internal.h"   /* as_i64 — the int-atom payload accessor */
#include "vec/vec.h"
#include "vec/list.h"        /* ray_list_written / ray_list_set — a slot written in place */
#include "table/dict.h"
#include "mem/heap.h"        /* ray_cow + the vec attr bits — scatter_store, the grow bits */
#include "ops/idxop.h"       /* ray_index_has / ray_index_drop — the block held across the grow */
#include "table/sym.h"       /* ray_read_sym/ray_write_sym — a sym id in the target's own width */
#include <stdlib.h>
#include <string.h>

#define IDX_MAX_DEPTH 2048

static _Thread_local int g_depth;
static _Thread_local int g_store;   /* Assign: an op-amend's computed row, redistributed by table_store, stays strict */
static _Thread_local int g_in_place;

int q_index_in_place(int on) {
    int was = g_in_place;
    g_in_place = on;
    return was;
}

/* index admission: a bool, or any atom of the int-index lane (q_type_int_index_width — bytes, chars and
 * temporals included; floats and syms are not, ref/apply.md errors) */
static int idx_i64(ray_t* v, int64_t* out) {
    if (!v || !ray_is_atom(v)) return 0;
    if (v->type == -RAY_BOOL) { *out = v->b8 ? 1 : 0; return 1; }
    if (!q_type_int_index_width((int8_t)-v->type)) return 0;
    *out = as_i64(v);
    return 1;
}

static int is_coll(ray_t* v) {
    return v && !RAY_IS_ERR(v) && (ray_is_vec(v) || v->type == RAY_LIST);
}

/* the items a dictionary join reads and writes, an enum's included (ref/join.md:92-94 joins whatever the types) */
static int is_items(ray_t* v) { return is_coll(v) || (v && v->type == RAY_ENUM); }

static ray_t* collapse(ray_t* l) {                   /* consumes l */
    ray_t* c = q_list_collapse(l);
    ray_release(l);
    return c;
}

static ray_t* mat(ray_t* r) {                        /* consumes r */
    if (r && ray_is_lazy(r)) return ray_lazy_materialize(r);
    return r;
}

/* v[i] as an owned atom/element (borrowed v): direct payload read for
 * vectors/lists (collection_elem — no index atom, no ray_at_fn dispatch);
 * generic indexing for every other shape.  alloc==0 results are BORROWED
 * list slots — retain, never release (r0 review).  The one element-read home. */
ray_t* q_index_elem_at(ray_t* v, int64_t i) {
    if (v && v->type == RAY_TABLE)      /* the items of a table are its ROWS */
        return q_table_row_at(v, i);
    if (v && v->type == RAY_ENUM)       /* the item of an enum is its -20h atom, the null one past either end */
        return i < 0 || i >= q_count(v) ? q_enum_null_atom(q_enum_domain(v))
                                        : q_enum_stamp(ray_i64(((const int64_t*)ray_data(v))[i]), q_enum_domain(v));
    if (v && (ray_is_vec(v) || v->type == RAY_LIST)) {
        int alloc = 0;
        ray_t* e = collection_elem(v, i, &alloc);
        if (e && !RAY_IS_ERR(e)) { if (!alloc) ray_retain(e); return e; }
        if (e && alloc) ray_release(e);   /* allocated error: generic fallback */
    }
    ray_t* ia = ray_i64(i);
    ray_t* e  = ray_at_fn(v, ia);   /* owned */
    ray_release(ia);
    return e;
}

ray_t* q_index_elem_next(ray_t* v, int64_t i, ray_t* prev) {
    if (prev && v && (v->type == RAY_I64 || v->type == RAY_F64) && prev->type == -v->type && !prev->attrs &&
        ray_rc_sole(prev) && !RAY_ATOM_IS_NULL(prev) && i >= 0 && i < q_count(v) && !ray_vec_is_null(v, i)) {
        if (v->type == RAY_F64) prev->f64 = ((const double*)ray_data(v))[i];
        else prev->i64 = ((const int64_t*)ray_data(v))[i];
        return prev;
    }
    if (prev) ray_release(prev);
    return q_index_elem_at(v, i);
}

/* The rank axis (contract: q_index.h) — both probes read items through
 * q_index_elem_at, so they live at the element-read home rather than dragging
 * it into base/. */
int q_index_is_nested(ray_t* v) {
    if (!v || ray_is_atom(v) || q_count(v) == 0) return 0;
    ray_t* e0 = q_index_elem_at(v, 0);
    int r = e0 && !RAY_IS_ERR(e0) && (!ray_is_atom(e0) || q_type_is_str_atom(e0));
    if (e0) ray_release(e0);
    return r;
}

/* ref/join.md:192's rank, the recursive depth of the first element.  An EMPTY container reads its type-shaped miss
 * (a typed vector's null atom, a table's null row): rank is a property of TYPE, never of count; `()` stays 1 (#688). */
int q_index_rank(ray_t* v) {
    if (!v || RAY_IS_ERR(v)) return 0;
    if (q_type_is_str_atom(v)) return 1;
    if (ray_is_atom(v)) return 0;
    ray_t* c = v->type == RAY_DICT ? ray_dict_vals(v) : v;
    ray_t* e = c && c->type == RAY_LIST && q_count(c) == 0 ? NULL : q_index_elem_at(c, 0);
    int r = 1 + q_index_rank(e);
    if (e) ray_release(e);
    return r;
}

int q_index_any_nested_item(ray_t* v) {
    if (!v || v->type != RAY_LIST) return 0;
    int64_t n = q_count(v);
    for (int64_t i = 0; i < n; i++) {
        ray_t* e = q_index_elem_at(v, i);
        int c = e && !RAY_IS_ERR(e) && !ray_is_atom(e) && e->type != RAY_STR;
        if (e) ray_release(e);
        if (c) return 1;
    }
    return 0;
}

/* one join operand for a single item: atoms join natively, else boxed */
static ray_t* boxed1(ray_t* v) {
    if (ray_is_atom(v)) { ray_retain(v); return v; }
    ray_t* b = ray_list_new(1);
    return ray_list_append(b, v);
}

/* miss result for one absent/OOB element of c: the null SHAPED like the first
 * element (ref/apply.md Index; dict misses ride this via find).  A typed atom
 * item yields its typed null, a LIST-valued item the EMPTY of its own type —
 * the miss of ("aa";"bb") is "" and not " " — a dict or table item itself with
 * no rows (`0#first`, kb/alternative-in-memory-layouts.md:86) — and an item with
 * no typed null (a function, say) answers ::.  With no item to read a shape from, the empty
 * general list answers the empty of its OWN type, which is what makes
 * `first ()` ~ `() 0` ~ `()`. */
static ray_t* miss_null(ray_t* c) {
    if (ray_is_vec(c)) return ray_typed_null((int8_t)-c->type);
    if (c && c->type == RAY_LIST) {
        if (q_count(c) == 0) return ray_list_new(0);
        ray_t* e0 = ((ray_t**)ray_data(c))[0];
        if (e0 && !RAY_IS_ERR(e0) && !RAY_IS_NULL(e0)) {
            if (e0->type < 0) return ray_typed_null(e0->type);
            if (ray_is_vec(e0)) return q_type_empty(e0->type);
            if (e0->type == RAY_LIST) return ray_list_new(0);
            if (e0->type == RAY_DICT || e0->type == RAY_TABLE) {
                ray_t* n0 = ray_i64(0);
                ray_t* r = q_take_wrap(n0, e0);
                ray_release(n0);
                return r ? r : q_err(QE_TYPE);
            }
        }
    }
    ray_retain(RAY_NULL_OBJ);
    return RAY_NULL_OBJ;
}

/* ===== the level ops ====================================================== */

static ray_t* store_level(ray_t* x, ray_t* i, ray_t* v);
static ray_t* amend_seq(ray_t* x, ray_t* sel, ray_t* const* rest, int64_t k, ray_t* f, ray_t* y, int whole,
                        const int64_t* dst);
static ray_t* table_level(ray_t* t, ray_t* i, int write);
static ray_t* table_store(ray_t* t, ray_t* i, ray_t* v);
static ray_t* dict_put1(ray_t* x, ray_t* key, int64_t p, ray_t* v);
static ray_t* keyed_put1(ray_t* x, ray_t* key, ray_t* v);

/* ----- the dict level: Find rules the selector -----------------------------
 * "Dictionary indexing uses Find to search the keys: d[x] ~ v[k?x]" (basics/dictsandtables.md:145) and Find is
 * rank-sensitive (ref/find.md), so the SHAPE of its answer is the rank ruling on a selector — an atom: the whole
 * selector is one key; a vector: one key per item; a boxed list: nested selectors — and the indexer never splits a
 * dict's selector itself.  A keyed table is a dict whose domain is a TABLE (kb/faq.md): the same law with the
 * row-seeking Find, whose record answers are an atom and whose runs (a table, a list of rows) are a vector. */

static ray_t* domain_probe(ray_t* keys, ray_t* i) {  /* a table domain seeks rows: an atom is its one-column row */
    if (ray_is_atom(i) && q_type_is_table(keys)) return ray_enlist_fn(&i, 1);
    ray_retain(i);
    return i;
}

static ray_t* dict_pos(ray_t* x, ray_t* probe) {     /* Find over the domain; owned */
    ray_t* keys = ray_dict_slots(x)[0];
    ray_t* p = domain_probe(keys, probe);
    if (!p || RAY_IS_ERR(p)) return p ? p : q_err(QE_OOM);
    ray_t* pos = q_search_find(keys, p);
    ray_release(p);
    return pos;
}

/* where ONE key sits — an owned i64 atom (Find's miss, the count, when absent) or Find's own error.  A LIST key
 * on a list domain is boxed so Find matches it whole — which is what keeps it one key over `()` keys, where a bare
 * list probe would split (no key to read a rank off); the mirror image of the table domain, which boxes its ATOM. */
static ray_t* key_pos(ray_t* x, ray_t* key) {
    ray_t* keys = ray_dict_slots(x)[0];
    ray_t* p = ray_is_atom(key) == q_type_is_table(keys) ? ray_enlist_fn(&key, 1) : (ray_retain(key), key);
    if (!p || RAY_IS_ERR(p)) return p ? p : q_err(QE_OOM);
    ray_t* pos = q_search_find(keys, p);
    ray_release(p);
    if (!pos || RAY_IS_ERR(pos)) return pos ? pos : q_err(QE_TYPE);
    int64_t n = q_count(keys), r = n;
    if (q_type_is_int_atom(pos)) r = q_type_iatom_val(pos);
    else if (pos->type == RAY_I64 && q_count(pos) == 1) r = ((const int64_t*)ray_data(pos))[0];
    ray_release(pos);
    return ray_i64(r >= 0 && r < n ? r : n);
}

/* A run's positions, from the ONE Find that ruled it (a re-find per item scans the domain each time: i060's
 * 100k-key dict timed the gate out).  The sequential law survives — a key missed twice is appended by its first
 * occurrence and hit by its repeats — which Find over the run itself settles.  A run Find cannot rank (its answer
 * not one position per item: a general list mixing ranks, the gap #701 registered) takes the same law one key at
 * a time, whole — the whole-item lookup against a general-list domain, where Find splits a list item (the dict zip
 * meets it the same way), key_pos against a typed one.  pos (Find's answer) consumed. */
static ray_t* run_positions(ray_t* x, ray_t* sel, ray_t* pos) {
    ray_t* keys = ray_dict_slots(x)[0];
    int64_t n0 = q_count(keys), m = q_count(sel), added = 0;
    int whole = pos->type != RAY_I64 || q_count(pos) != m;
    ray_t* first = whole ? NULL : q_search_find(sel, sel);
    if (first && !RAY_IS_ERR(first) && first->type == RAY_I64 && q_count(first) == m)
        for (int64_t j = 0; j < m && !whole; j++)       /* an item that misses ITSELF: a mixed-rank run (find.md:88) */
            whole = ((const int64_t*)ray_data(first))[j] >= m;
    if (whole || !first || RAY_IS_ERR(first) || first->type != RAY_I64 || q_count(first) != m) {
        ray_release(pos);
        if (first && !RAY_IS_ERR(first)) { ray_release(first); first = NULL; }
        if (!whole || sel->type != RAY_LIST) return first ? first : q_err(QE_TYPE);
        pos = ray_vec_new(RAY_I64, m);
        if (RAY_IS_ERR(pos)) return pos;
        pos->len = m;
    }
    int64_t* d = (int64_t*)ray_data(pos);
    const int64_t* fj = first ? (const int64_t*)ray_data(first) : NULL;
    for (int64_t j = 0; j < m; j++) {
        ray_t* kj = whole ? q_index_elem_at(sel, j) : NULL;
        if (whole && (!kj || RAY_IS_ERR(kj))) { ray_release(pos); return kj ? kj : q_err(QE_OOM); }
        if (whole) {
            ray_t* pj = keys->type == RAY_LIST ? NULL : key_pos(x, kj);
            if (RAY_IS_ERR(pj)) { ray_release(kj); ray_release(pos); return pj; }
            d[j] = pj ? pj->i64 : q_search_find_item(keys, kj, n0);
            if (pj) ray_release(pj);
        }
        if (d[j] >= n0) {
            int64_t f = whole ? q_search_find_item(sel, kj, m) : fj[j];
            d[j] = f == j ? n0 + added++ : d[f];
        }
        if (kj) ray_release(kj);
    }
    if (first) ray_release(first);
    return pos;
}

int q_index_is_step(ray_t* d) {
    return (d->attrs & RAY_ATTR_SORTED) != 0;
}

/* "the items of i that are outside the domain" step, so a nested probe steps at its atoms (ref/apply.md:308) */
ray_t* q_index_step_fill(ray_t* keys, ray_t* pos, ray_t* probe) {
    int64_t n = q_count(keys);
    if (pos->type == RAY_LIST) {
        for (int64_t j = 0, m = q_count(pos); j < m; j++) {
            ray_t* pj = q_index_elem_at(probe, j);
            ray_t* nj = pj && !RAY_IS_ERR(pj) ? q_index_step_fill(keys, q_index_elem_at(pos, j), pj) : NULL;
            if (pj) ray_release(pj);
            if (!nj) continue;
            ray_t* nl = ray_list_set(pos, j, nj);     /* cows; consumes pos on ok */
            ray_release(nj);
            if (!nl || RAY_IS_ERR(nl)) { ray_release(pos); return nl ? nl : q_err(QE_OOM); }
            pos = nl;
        }
        return pos;
    }
    int atom = pos->type == -RAY_I64;
    if (!atom && pos->type != RAY_I64) return pos;
    int64_t m = atom ? 1 : q_count(pos), miss = 0;
    int64_t* d = atom ? &pos->i64 : (int64_t*)ray_data(pos);
    for (int64_t j = 0; j < m && !miss; j++) miss = d[j] >= n;
    if (!miss) return pos;
    ray_t* b = q_bin_wrap(keys, probe);
    if (b && !RAY_IS_ERR(b) && atom && b->type == -RAY_I64) { ray_release(pos); return b; }
    if (b && !RAY_IS_ERR(b) && !atom && b->type == RAY_I64 && q_count(b) == m) {
        const int64_t* bd = (const int64_t*)ray_data(b);
        for (int64_t j = 0; j < m; j++) if (d[j] >= n) d[j] = bd[j];
    }
    if (b) ray_release(b);
    return pos;
}

/* (value d)@pos, pos being Find's answer: its miss, the count (or a step's -1 or 0N), gathers OUT OF RANGE into the
 * typed null (ref/apply.md Index) — the null row for a table range (`` kt `Jack`London ``).  Consumes pos. */
static ray_t* dict_read(ray_t* x, ray_t* pos, ray_t* probe) {
    ray_t* keys = ray_dict_slots(x)[0];
    if (q_index_is_step(x)) {
        ray_t* p = domain_probe(keys, probe);
        if (!p || RAY_IS_ERR(p)) { ray_release(pos); return p ? p : q_err(QE_OOM); }
        pos = q_index_step_fill(keys, pos, p);
        ray_release(p);
    }
    if (RAY_IS_ERR(pos)) return pos;
    ray_t* r = q_index_at(ray_dict_slots(x)[1], &pos, 1);
    ray_release(pos);
    return r;
}

/* one KEY-index READ step: dict = key_pos then dict_read; vec/list = elem or miss.  In write mode a miss/OOB is
 * 'index (a path must exist to be amended). */
static ray_t* index_level(ray_t* x, ray_t* i, int write) {
    if (x->type == RAY_DICT) {
        ray_t* pos = key_pos(x, i);
        if (RAY_IS_ERR(pos)) return pos;
        if (!write) return dict_read(x, pos, i);
        int64_t p = pos->i64;
        ray_release(pos);
        return p < q_count(ray_dict_slots(x)[0]) ? q_index_elem_at(ray_dict_slots(x)[1], p) : q_err(QE_INDEX);
    }
    if (x->type == RAY_TABLE) return table_level(x, i, write);
    if (!is_coll(x)) return q_err(QE_TYPE);
    int64_t ix;
    if (!idx_i64(i, &ix)) return q_err(QE_TYPE);
    if (ix < 0 || ix >= q_count(x)) return write ? q_err(QE_INDEX) : miss_null(x);
    return q_index_elem_at(x, ix);
}

/* (i#x),item,(i+1)_x — the store for a SAME-TYPE item the element writer cannot
 * reach in place (a symbol too wide for the vector).  Borrows c/v; owned. */
static ray_t* splice(ray_t* c, int64_t ix, ray_t* v) {
    ray_t* n0 = ray_i64(ix);
    ray_t* left = q_take_wrap(n0, c);
    ray_release(n0);
    if (!left || RAY_IS_ERR(left)) return left ? left : q_err(QE_TYPE);
    ray_t* n1 = ray_i64(ix + 1);
    ray_t* right = q_drop_wrap(n1, c);
    ray_release(n1);
    if (!right || RAY_IS_ERR(right)) { ray_release(left); return right ? right : q_err(QE_TYPE); }
    ray_t* midv = boxed1(v);
    if (!midv || RAY_IS_ERR(midv)) {
        ray_release(left); ray_release(right);
        return midv ? midv : q_err(QE_OOM);
    }
    ray_t* lm = q_join_wrap(left, midv);
    ray_release(left); ray_release(midv);
    if (!lm || RAY_IS_ERR(lm)) { ray_release(right); return lm ? lm : q_err(QE_TYPE); }
    ray_t* r = q_join_wrap(lm, right);
    ray_release(lm); ray_release(right);
    return r ? r : q_err(QE_TYPE);
}

/* Can a SIMPLE list hold v as one item?  A general list holds anything; a typed
 * vector takes an atom of its own type, its null included (ref/assign.md).
 * THE amend-write law, shared by the vector and dict-value stores. */
static int elem_fits(ray_t* x, ray_t* v) {
    if (!x || x->type == RAY_LIST) return 1;
    if (!ray_is_vec(x) || x->type == RAY_STR) return 0;
    return ray_is_atom(v) && (int8_t)-v->type == x->type;
}

/* a store takes the int/long pair cast to the storage's type (owner ruling 2026-10-03); consumes v */
static ray_t* pair_cast(ray_t* s, ray_t* v) {
    if (!s || !v || RAY_IS_ERR(v) || !ray_is_vec(s) || !q_type_widens(s->type, v->type)) return v;
    ray_t* c = q_dollar_cast(s->type, v);
    ray_release(v);
    return c;
}

/* store v as item ix of a list/typed vector.  x consumed on success, the
 * caller's on error; v borrowed.  rc decides at store time (ray_cow mutates
 * iff sole owner); x's letter follows the indexed-assignment law
 * (q_attr_write_hold).  A mismatched leaf is 'type — ref/assign.md
 * pins `s:1 2 3; s[1]:5f` -> 'type, and a dict's values are a simple list, so
 * they inherit it (a differing item is refused, never re-generalized: only
 * Join itself boxes, ref/join.md:33). */
static ray_t* vec_store(ray_t* x, int64_t ix, ray_t* v) {
    if (!elem_fits(x, v)) return q_err(QE_TYPE);
    ray_t* nx = ray_cow(x);                          /* rc==1 in place, else copy */
    if (!nx || RAY_IS_ERR(nx)) return nx ? nx : q_err(QE_OOM);
    ray_t* held;
    char l = q_attr_write_hold(nx, ix, &held);
    if (nx->type == RAY_LIST) return q_attr_write_keep(l, held, ray_list_set(nx, ix, v), ix);
    if (q_eval_apply_store_elem(nx, ix, v) != 0) {
        ray_t* r = splice(nx, ix, v);                /* a sym id past the vector's width */
        if (r && !RAY_IS_ERR(r)) { ray_release(nx); return q_attr_write_keep(l, held, r, ix); }
        nx = q_attr_write_keep(l, held, nx, ix);     /* the row unwritten: its block back as it was */
        if (nx != x) { ray_release(nx); ray_retain(x); }
        return r ? r : q_err(QE_TYPE);
    }
    if (!RAY_ATOM_IS_NULL(v)) ray_vec_set_null(nx, ix, false);
    nx->attrs &= (uint8_t)~RAY_ATTR_SORTED;          /* an indexed assignment drops `s, sorted or not (Dsgruf) */
    return q_attr_write_keep(l, held, nx, ix);
}

/* ===== the table level (the axis law: q_index.h) ==========================
 * "Tables are indexed first by row; second by column" (basics/syntax.md) plus
 * the `` t[`age] `` column shorthand, so the index TYPE picks the axis. */

/* the amended column dict nd flipped back to a table, consuming nd and (on
 * success) t.  An error left the write's input fd ours to release. */
static ray_t* table_of_cols(ray_t* t, ray_t* fd, ray_t* nd) {
    if (!nd || RAY_IS_ERR(nd)) { ray_release(fd); return nd ? nd : q_err(QE_TYPE); }
    ray_t* r = q_flip_wrap(nd);
    ray_release(nd);
    if (!r || RAY_IS_ERR(r)) return r ? r : q_err(QE_TYPE);
    ray_release(t);
    return r;
}

static ray_t* table_level(ray_t* t, ray_t* i, int write) {
    if (i->type == -RAY_SYM) {
        ray_t* fd = q_table_to_dict(t);
        if (!fd || RAY_IS_ERR(fd)) return fd ? fd : q_err(QE_TYPE);
        ray_t* r = index_level(fd, i, write);   /* an absent column is the column dict's miss */
        ray_release(fd);
        return r;
    }
    int64_t ix;
    if (!idx_i64(i, &ix)) return q_err(QE_TYPE);
    if (write && (ix < 0 || ix >= q_count(t))) return q_err(QE_INDEX);
    return q_index_elem_at(t, ix);           /* the item of a table is its row */
}

/* Both writes are ONE write to the column dict (a table is `flip` of it — the
 * entries-axis law): at a sym that dict's own store, so a new column
 * extends; at a row the same store run per column — `t[i]:d` is
 * `` t[key d; i]:value d ``, so a row dict addresses its OWN keys. */
static ray_t* table_store(ray_t* t, ray_t* i, ray_t* v) {
    ray_t* fd = q_table_to_dict(t);
    if (!fd || RAY_IS_ERR(fd)) return fd ? fd : q_err(QE_TYPE);
    if (i->type == -RAY_SYM) return table_of_cols(t, fd, store_level(fd, i, v));
    int64_t ix;
    if (!idx_i64(i, &ix)) { ray_release(fd); return q_err(QE_TYPE); }
    int rowdict = v && q_type_is_plain_dict(v);
    ray_t* sel = ray_dict_keys(rowdict ? v : fd);
    ray_retain(sel);                         /* outlives the dict rebuilds */
    ray_t* nd = amend_seq(fd, sel, &i, 1, NULL, rowdict ? ray_dict_vals(v) : v, 1, NULL);
    ray_release(sel);
    return table_of_cols(t, fd, nd);
}

/* one KEY-index WRITE step: dict_put1 / table_store / vec_store */
static ray_t* store_level(ray_t* x, ray_t* i, ray_t* v) {
    if (x->type == RAY_DICT) {
        if (q_type_is_keyed(x)) return keyed_put1(x, i, v);   /* the put finds its own row */
        ray_t* pos = key_pos(x, i);
        if (RAY_IS_ERR(pos)) return pos;
        ray_t* r = dict_put1(x, i, pos->i64, v);
        ray_release(pos);
        return r;
    }
    if (x->type == RAY_TABLE) return table_store(x, i, v);
    int64_t ix;
    if (!idx_i64(i, &ix)) return q_err(QE_TYPE);
    if (ix < 0 || ix >= q_count(x)) return q_err(QE_INDEX);
    return vec_store(x, ix, v);
}

/* ===== the read recursion ================================================ */

static ray_t* index_r(ray_t* x, ray_t* i0, ray_t* const* rest, int64_t k);

/* one owned element continued through the rest of the path; a FUNCTION landed
 * on mid-path consumes ONE index as its argument — the ref/apply.md Index fold
 * `((d@i[0])@i[1])@i[2]` makes each step Apply At */
static ray_t* elem_rest(ray_t* e, ray_t* const* ix, int64_t k) {
    while (e && !RAY_IS_ERR(e) && k > 0 && ix[0] && q_eval_apply_is_fn(e)) {
        ray_t* a0 = ix[0];
        ray_t* r = q_eval_apply_value(e, &a0, 1);
        ray_release(e);
        e = r; ix++; k--;
    }
    if (!e || RAY_IS_ERR(e)) return e ? e : q_err(QE_TYPE);
    if (k == 0) return mat(e);
    ray_t* r = mat(index_r(e, ix[0], ix + 1, k - 1));
    ray_release(e);
    return r;
}

static void drop_any(ray_t* r) {
    if (r && RAY_IS_ERR(r)) ray_error_free(r);
    else if (r) ray_release(r);
}

/* Every index of i misses x: each reads x's one miss answer, so the result is that answer n times — one fill when
 * it is an atom of x's type, else the boxed walk's list of it. */
static ray_t* miss_fill(ray_t* x, ray_t* i, ray_t* const* rest) {
    int64_t n = q_count(i);
    ray_t* e = q_index_elem_at(i, 0);
    ray_t* fill = e && !RAY_IS_ERR(e) ? mat(index_r(x, e, rest, 0)) : NULL;
    drop_any(e);
    if (!fill || RAY_IS_ERR(fill)) { drop_any(fill); return NULL; }
    ray_t* r;
    if (fill->type == -x->type) {
        ray_t* cnt = ray_i64(n);
        r = RAY_IS_ERR(cnt) ? cnt : ray_take_fn(fill, cnt);
        drop_any(cnt);
    } else {
        r = ray_list_new(n);
        for (int64_t j = 0; j < n && !RAY_IS_ERR(r); j++) r = ray_list_append(r, fill);
        r = RAY_IS_ERR(r) ? r : collapse(r);
    }
    ray_release(fill);
    return r;
}

/* The terminal vector-by-long-vector step in one pass of the base typed-gather owner (ray_gather_by_idx): the boxed walk
 * costs ~3 allocations a row, which is what made 1M-row link deref lose to lj (2026-08-23 perf round).  The kernel
 * gathers blind and owns no miss law, so a miss (a null or out-of-range index) is gathered from position 0 and then
 * overwritten with the boxed walk's own answer for that index.  NULL when that answer is not an atom of x's type
 * that x's slot can hold, or the gather failed: the boxed walk answers. */
static ray_t* gather_at(ray_t* x, ray_t* i, ray_t* const* rest) {
    int64_t xn = q_count(x), n = q_count(i), j = 0;
    const int64_t* ix = (const int64_t*)ray_data(i);
    if (n <= 0) return NULL;
    while (j < n && ix[j] >= 0 && ix[j] < xn) j++;
    int64_t hit = j > 0;
    for (int64_t m = j; m < n && !hit; m++) hit = ix[m] >= 0 && ix[m] < xn;
    if (!hit) return miss_fill(x, i, rest);
    int64_t* at = (int64_t*)ix;
    if (j < n) {
        if (x->type == RAY_STR || !(at = malloc((size_t)n * sizeof(int64_t)))) return NULL;
        for (int64_t m = 0; m < n; m++) at[m] = ix[m] >= 0 && ix[m] < xn ? ix[m] : 0;
    }
    ray_t* r = ray_gather_by_idx(x, at, n);
    if (at != ix) free(at);
    if (!r || RAY_IS_ERR(r)) { drop_any(r); return NULL; }
    ray_t* fill = NULL;
    int64_t fill_ix = 0;
    for (int64_t m = j; m < n; m++) {
        if (ix[m] >= 0 && ix[m] < xn) continue;
        if (!fill || ix[m] != fill_ix) {
            drop_any(fill);
            fill_ix = ix[m];
            ray_t* e = q_index_elem_at(i, m);
            fill = e && !RAY_IS_ERR(e) ? mat(index_r(x, e, rest, 0)) : NULL;
            drop_any(e);
        }
        if (!fill || RAY_IS_ERR(fill) || fill->type != -x->type || store_typed_elem(r, m, fill)) {
            drop_any(fill);
            ray_release(r);
            return NULL;
        }
    }
    drop_any(fill);
    return r;
}

/* The terminal general-list-by-long-vector step: each item is the boxed walk's own answer — the slot retained (the
 * base gather's pointer arm), a miss x's one miss answer.  NULL when an index meets a hole — the boxed walk owns it. */
static ray_t* list_gather(ray_t* x, ray_t* i, ray_t* const* rest) {
    int64_t xn = q_count(x), n = q_count(i);
    int64_t* ix = (int64_t*)ray_data(i);
    ray_t* const* xe = (ray_t* const*)ray_data(x);
    ray_t* fill = NULL;
    if (n <= 0) return NULL;
    for (int64_t j = 0; j < n; j++) {
        if (ix[j] >= 0 && ix[j] < xn ? xe[ix[j]] != NULL : fill != NULL) continue;
        ray_t* e = ix[j] >= 0 && ix[j] < xn ? NULL : q_index_elem_at(i, j);
        fill = e && !RAY_IS_ERR(e) ? mat(index_r(x, e, rest, 0)) : NULL;
        drop_any(e);
        if (!fill || RAY_IS_ERR(fill)) { drop_any(fill); return NULL; }
    }
    if (!fill) {
        ray_t* r = ray_gather_by_idx(x, ix, n);
        return !r || RAY_IS_ERR(r) ? r : collapse(r);
    }
    ray_t* out = ray_list_new(n);
    for (int64_t j = 0; j < n && !RAY_IS_ERR(out); j++)
        out = ray_list_append(out, ix[j] >= 0 && ix[j] < xn ? xe[ix[j]] : fill);
    ray_release(fill);
    return RAY_IS_ERR(out) ? out : collapse(out);
}

/* one result item per j — over the items of i (a collection index maps its
 * structure) or, when i is NULL (`::`), over the items of x themselves */

static ray_t* index_map(ray_t* x, ray_t* i, ray_t* const* rest, int64_t k) {
    if (i && k == 0 && x && ray_is_vec(x) && i->type == RAY_I64) {
        ray_t* r = gather_at(x, i, rest);
        if (r) return r;
    }
    if (i && k == 0 && x && x->type == RAY_LIST && i->type == RAY_I64) {
        ray_t* r = list_gather(x, i, rest);
        if (r) return r;
    }
    ray_t* src = i ? i : x;
    int64_t n = q_count(src);
    ray_t* out = ray_list_new(n > 0 ? n : 1);
    for (int64_t j = 0; j < n; j++) {
        ray_t* ej = q_index_elem_at(src, j);
        ray_t* r;
        if (!ej || RAY_IS_ERR(ej)) r = ej ? ej : q_err(QE_TYPE);
        else if (!i) r = elem_rest(ej, rest, k);     /* consumes ej */
        else { r = mat(index_r(x, ej, rest, k)); ray_release(ej); }
        if (!r || RAY_IS_ERR(r)) { ray_release(out); return r ? r : q_err(QE_TYPE); }
        out = ray_list_append(out, r);
        ray_release(r);
    }
    /* at the terminal step the items ARE x's, so an empty gather keeps x's
     * element type (`2 4 4 9 _ til 10` cuts to `` `long$() ``, ref/cut.md);
     * a general index keeps its own, `1 2 3@()` is () (IsItQ 90_enumerated:8912) */
    return k == 0 && !q_type_is_empty_list(i) ? q_typed_empty_like(collapse(out), x) : collapse(out);
}

/* An enum INDEX (owned; NULL: i0 stands): its positions into a list, and its values into a keyed table, whose row
 * probe is built of plain cells.  Into any other dictionary it stands, the keys being Find's to seek by value. */
static ray_t* index_by_enum(ray_t* x, ray_t* i0) {
    if (!i0 || !q_enum_is(i0)) return NULL;
    if (x->type != RAY_DICT) return q_enum_positions(i0);
    return q_type_is_table(ray_dict_slots(x)[0]) ? q_enum_val_image(i0) : NULL;
}

static ray_t* index_step(ray_t* x, ray_t* i0, ray_t* const* rest, int64_t k) {
    if (x->type == RAY_ENUM) {                       /* an enum at any depth indexes as its positions and keeps 20h */
        ray_t* p = q_enum_positions_view(x);
        if (!p || RAY_IS_ERR(p)) return p ? p : q_err(QE_OOM);
        ray_t* r = index_step(p, i0, rest, k);
        ray_release(p);
        return q_enum_stamp(r, q_enum_domain(x));
    }
    ray_t* ei = index_by_enum(x, i0);
    if (ei) {
        ray_t* r = RAY_IS_ERR(ei) ? ei : index_step(x, ei, rest, k);
        if (r != ei) ray_release(ei);
        return r;
    }
    if (!i0 || RAY_IS_NULL(i0)) {                    /* `::`: identity / all */
        /* `x[::]` IS x for every structure (ref/identity.md; ref/apply.md:151
         * "selects the entire left argument"); an ATOM is not applicable, so it
         * keeps signalling 'type (identity.qcmd pins `3[::]`). */
        if (!is_coll(x) && x->type != RAY_DICT && x->type != RAY_TABLE)
            return q_err(QE_TYPE);
        if (k == 0) { ray_retain(x); return x; }
        if (x->type == RAY_DICT) {                   /* `d[;i] ~ (key d)!(value d)[;i]`, a keyed table too */
            ray_t* v = index_r(ray_dict_slots(x)[1], NULL, rest, k);
            if (!v || RAY_IS_ERR(v)) return v ? v : q_err(QE_TYPE);
            ray_t* r = q_bang(ray_dict_slots(x)[0], v);
            ray_release(v);
            return r;
        }
        if (x->type == RAY_TABLE && q_type_is_sym_atom(rest[0])) {   /* `t[;c;…]` is `t[c][;…]` */
            ray_t* col = index_r(x, rest[0], rest + 1, 0);
            if (!col || RAY_IS_ERR(col)) return col ? col : q_err(QE_TYPE);
            ray_t* r = index_r(col, NULL, rest + 1, k - 1);
            ray_release(col);
            return r;
        }
        return index_map(x, NULL, rest, k);          /* a table's items are its rows */
    }
    /* Index AT a dictionary: `x[d] ~ (key d)!x[value d]` (ref/fby.md prints it as `dat group grp`).  Reads off the
     * INDEX, so it outranks x's own shape — except on a TABLE domain, where the dict IS a key row (kb/faq.md). */
    if (q_type_is_plain_dict(i0) && !(x->type == RAY_DICT && q_type_is_table(ray_dict_slots(x)[0]))) {
        ray_t* v = index_r(x, ray_dict_slots(i0)[1], rest, k);
        if (!v || RAY_IS_ERR(v)) return v ? v : q_err(QE_TYPE);
        ray_t* r = q_bang(ray_dict_slots(i0)[0], v);
        ray_release(v);
        return r;
    }
    if (x->type == RAY_DICT) {                       /* `d[x] ~ v[k?x]`, whatever shape x has */
        ray_t* pos = dict_pos(x, i0);
        if (!pos || RAY_IS_ERR(pos)) return pos ? pos : q_err(QE_TYPE);
        if (k == 0 || ray_is_atom(pos)) return elem_rest(dict_read(x, pos, i0), rest, k);
        if (pos->type == RAY_LIST) { ray_release(pos); return index_map(x, i0, rest, k); }
        ray_t* g = dict_read(x, pos, i0);              /* a run: the rest applies to each key (ref/apply.md:233-239) */
        if (!g || RAY_IS_ERR(g)) return g ? g : q_err(QE_TYPE);
        /* a keyed table's rows are a table: `kt[t;c]` is its column even when t has no rows */
        ray_t* r = g->type == RAY_TABLE ? index_r(g, NULL, rest, k) : index_map(g, NULL, rest, k);
        ray_release(g);
        return r;
    }
    if (x->type == RAY_TABLE) {                      /* pure delegation */
        ray_t* nx = q_table_at(x, i0);
        if (!nx && i0->type == -RAY_SYM && !ray_table_get_col(x, i0->i64)) nx = table_level(x, i0, 0);
        if (!nx) nx = ray_at_fn(x, i0);
        return elem_rest(nx, rest, k);
    }
    if (is_coll(i0)) return index_map(x, i0, rest, k);
    return elem_rest(index_level(x, i0, 0), rest, k);
}

/* Does i0 name one row, or a run of consecutive rows — `t 5`, `t 5 6 7`?  Then *z is the same index counted from
 * the run's first row (owned), which is what reads the table of just those rows. */
static int index_run(ray_t* i0, int64_t* lo, int64_t* n, ray_t** z) {
    if (!i0) return 0;
    if (ray_is_atom(i0)) {
        if (!q_type_int_index_width((int8_t)-i0->type) || as_i64(i0) < 0) return 0;
        *lo = as_i64(i0);
        *n = 1;
        *z = ray_i64(0);
    } else {
        if (i0->type != RAY_I64 || i0->len < 1 || (i0->attrs & RAY_ATTR_SLICE)) return 0;
        const int64_t* d = (const int64_t*)ray_data(i0);
        if (d[0] < 0 || d[0] > INT64_MAX - i0->len) return 0;
        for (int64_t i = 1; i < i0->len; i++) if (d[i] != d[0] + i) return 0;
        *lo = d[0];
        *n = i0->len;
        ray_t* len = ray_i64(*n);
        *z = ray_til_fn(len);
        ray_release(len);
    }
    if (*z && !RAY_IS_ERR(*z)) return 1;
    if (*z) ray_error_free(*z);
    return 0;
}

static ray_t* index_r(ray_t* x, ray_t* i0, ray_t* const* rest, int64_t k) {
    if (!x || RAY_IS_ERR(x)) return x ? x : q_err(QE_TYPE);
    if (++g_depth > IDX_MAX_DEPTH) { g_depth--; return q_err(QE_STACK); }
    /* a deferred splay met at any depth.  A row or a run of rows (`t 0`, `t[i;`a]`) is read as those rows alone, of
     * the columns the index names; anything else maps those columns (`t`a`) while it runs. */
    int64_t lo = 0, n = 0;
    ray_t* z = NULL;
    ray_t* m = x->type == RAY_TABLE && q_splay_table_path(x) && index_run(i0, &lo, &n, &z)
             ? q_splay_deferred_rows(x, k == 1 ? rest[0] : NULL, lo, n) : NULL;
    if (z && !m) { ray_release(z); z = NULL; }
    if (!m) m = x->type == RAY_TABLE ? q_splay_deferred_map(x, k > 1 ? NULL : k ? rest[0] : i0) : NULL;
    int bad = m && RAY_IS_ERR(m);
    ray_t* r = bad ? m : index_step(m ? m : x, z ? z : i0, rest, k);
    if (m && !bad) ray_release(m);
    if (z) ray_release(z);
    g_depth--;
    return r;
}

ray_t* q_index_at(ray_t* x, ray_t* const* ix, int64_t k) {
    if (k <= 0) { ray_retain(x); return x; }
    return index_r(x, ix[0], ix + 1, k - 1);
}

/* ===== the amend recursion =============================================== */

static ray_t* amend_r(ray_t* x, ray_t* i0, ray_t* const* rest, int64_t k,
                      ray_t* f, ray_t* y);

/* new value for one selection S: f NULL replaces with y, y NULL is the
 * ternary u[S], else v[S;y] — f fully general through the apply seam */
static ray_t* leaf_apply(ray_t* f, ray_t* s, ray_t* y) {
    if (!f) { ray_retain(y); return q_splay_contained(mat(y)); }
    ray_t* av[2] = { s, y };
    int was = g_in_place;
    if (q_registry_row_of(f, Q_DYADIC) != q_ops_find(",", 1)) g_in_place = 0;   /* only `,:` writes in place */
    ray_t* r = q_eval_apply_value(f, av, y ? 2 : 1);
    g_in_place = was;
    return r ? mat(r) : q_err(QE_TYPE);
}

/* amend_seq's plain-replace leaf with every fallible step hoisted ahead of the
 * first write, so the in-place path needs no error-restore guard; COW still
 * decides at store time, so a shared target (value form, alias) copies once
 * exactly as before.  NULL = shape not covered (caller loops); errors leave
 * x to the caller; x consumed on success. */
static ray_t* scatter_store(ray_t* x, ray_t* sel, ray_t* y) {
    if (!ray_is_vec(x) || x->type == RAY_SYM || x->type == RAY_STR) return NULL;
    if (x->attrs & (RAY_ATTR_SLICE | RAY_ATTR_ARENA | RAY_ATTR_HAS_INDEX)) return NULL;
    if (sel->type != RAY_I64 || (sel->attrs & RAY_ATTR_SLICE)) return NULL;
    size_t esz = ray_type_sizes[(uint8_t)x->type];
    if (!esz) return NULL;
    int bc = ray_is_atom(y);
    if (bc) {
        int guid = x->type == RAY_GUID && y->type == -RAY_GUID;
        if (!guid && !q_eval_apply_store_elem_ok(x->type)) return NULL;
        if (!guid && (int8_t)-y->type != x->type) return NULL;
    } else {
        if (y->type != x->type || (y->attrs & RAY_ATTR_SLICE)) return NULL;
    }
    int64_t n = q_count(sel), xn = q_count(x);
    if (n == 0) return x;                       /* conformability held by amend_seq */
    if (sel == x || y == x) return NULL;        /* self-referential: keep the loop's snapshot */
    const int64_t* ix = (const int64_t*)ray_data(sel);
    for (int64_t j = 0; j < n; j++)
        if (ix[j] < 0 || ix[j] >= xn) return q_err(QE_INDEX);
    ray_t* nx = ray_cow(x);
    if (!nx || RAY_IS_ERR(nx)) return nx ? nx : q_err(QE_OOM);
    ray_list_unmark(nx);
    nx->attrs &= (uint8_t)~RAY_ATTR_SORTED;
    if (bc) {
        for (int64_t j = 0; j < n; j++) q_eval_apply_store_elem(nx, ix[j], y);
        return nx;
    }
    uint8_t* dst = (uint8_t*)ray_data(nx);
    const uint8_t* src = (const uint8_t*)ray_data(y);
    for (int64_t j = 0; j < n; j++)
        memcpy(dst + (size_t)ix[j] * esz, src + (size_t)j * esz, esz);
    /* the loop marks nulls per written ATOM (payload truth — validate.c law:
     * a reserved sentinel needs HAS_NULLS); probe the written lanes with the
     * gate open and keep the attr exactly when the loop would have set it */
    uint8_t had = nx->attrs & RAY_ATTR_HAS_NULLS;
    nx->attrs |= RAY_ATTR_HAS_NULLS;
    int any = 0;
    for (int64_t j = 0; j < n && !any; j++) any = ray_vec_is_null(nx, ix[j]);
    if (!any && !had) nx->attrs &= (uint8_t)~RAY_ATTR_HAS_NULLS;
    return nx;
}

/* ===== THE dict write (contract: q_index.h) ============================== */

/* Append's law over a run (ref/join.md:173 "values of the same type"): every payload value is an item the slot can
 * hold — elem_fits per item, a same-type vector whole. */
static int run_fits(ray_t* x, ray_t* vy) {
    if (x->type == RAY_LIST || vy->type == x->type) return 1;
    for (int64_t j = 0, m = q_count(vy); j < m; j++) {
        ray_t* e = q_index_elem_at(vy, j);
        int ok = e && !RAY_IS_ERR(e) && elem_fits(x, e);
        if (e) ray_release(e);
        if (!ok) return 0;
    }
    return 1;
}

/* A key-type mismatch on a dict join is 'type, under `,` as under `,:` (owner ruling 2026-09-15: the join is a Find
 * over the keys and Find is type-specific): a key that MISSES is stored, so a typed domain must hold it — its own
 * type, elem_fits's law, or the int/long pair, cast to the domain as an insert casts its column (grow_misses);
 * whether a foreign key HITS is Find's law, asked once through dict_pos.  An empty domain adopts the payload's key
 * type. */
static int misses_fit(ray_t* keys, ray_t* ky, const int64_t* d, int64_t m, int64_t n0) {
    if (!n0 || !ray_is_vec(keys) || ky->type == keys->type || q_type_widens(keys->type, ky->type)) return 1;
    for (int64_t j = 0; j < m; j++) {
        if (d[j] < n0) continue;
        ray_t* e = q_index_elem_at(ky, j);
        int ok = e && !RAY_IS_ERR(e) && (elem_fits(keys, e) || (ray_is_atom(e) && q_type_widens(keys->type, e->type)));
        if (e) ray_release(e);
        if (!ok) return 0;
    }
    return 1;
}

/* v at the positions f[0..n) (f NULL: every item) as the general list of its items — the boxed gather, which never
 * collapses (a run of row dicts would come back a table): Join's "otherwise a mixed list" (ref/join.md:33) on a
 * slot a payload item cannot enter, and the miss items of a list or table payload.  Owned. */
static ray_t* items(ray_t* v, const int64_t* f, int64_t n) {
    ray_t* l = ray_list_new(n > 0 ? n : 1);
    for (int64_t i = 0; i < n && !RAY_IS_ERR(l); i++) {
        ray_t* e = q_index_elem_at(v, f ? f[i] : i);
        if (!e || RAY_IS_ERR(e)) { ray_release(l); return e ? e : q_err(QE_OOM); }
        l = ray_list_append(l, e);
        ray_release(e);
    }
    return l;
}

/* the payload row of each miss's FIRST occurrence, in slot order (a repeat hits the slot that occurrence appends);
 * owned */
static ray_t* first_misses(const int64_t* d, int64_t m, int64_t n0, int64_t added) {
    ray_t* mj = ray_vec_new(RAY_I64, added);
    if (!mj || RAY_IS_ERR(mj)) return mj ? mj : q_err(QE_OOM);
    mj->len = added;
    int64_t* f = (int64_t*)ray_data(mj);
    for (int64_t i = 0; i < added; i++) f[i] = -1;
    for (int64_t j = 0; j < m; j++) if (d[j] >= n0 && f[d[j] - n0] < 0) f[d[j] - n0] = j;
    return mj;
}

/* The misses gathered and joined — one grow per slot, in the slack at rc 1 or by the copy; a key-type mismatch
 * boxes the keys (ref/join.md:33).  NULL on success with the grown slots in nk and nv; else the error with both
 * back at n0. */
static ray_t* grow_misses(ray_t** nk, ray_t** nv, ray_t* ky, ray_t* vy, const int64_t* d, int64_t m, int64_t n0,
                          int64_t added) {
    ray_t* mj = first_misses(d, m, n0, added);
    if (RAY_IS_ERR(mj)) return mj;
    const int64_t* f = (const int64_t*)ray_data(mj);
    ray_t* mk = ray_is_vec(ky) || ky->type == RAY_ENUM ? q_index_at(ky, &mj, 1) : items(ky, f, added);
    ray_t* mv = ray_is_vec(vy) || vy->type == RAY_ENUM ? q_index_at(vy, &mj, 1) : items(vy, f, added);
    ray_release(mj);
    int8_t kt = (*nk)->type;
    if (mk && !RAY_IS_ERR(mk) && (kt == RAY_I32 || kt == RAY_I64) && mk->type != kt) {   /* the int/long miss */
        ray_t* c = q_dollar_cast(kt, mk);
        ray_release(mk);
        mk = c;
    }
    ray_t* err = !mk || RAY_IS_ERR(mk) ? (mk ? mk : q_err(QE_OOM))
               : !mv || RAY_IS_ERR(mv) ? (mv ? mv : q_err(QE_OOM)) : NULL;
    if (!err) {
        uint8_t was = (*nk)->attrs;
        ray_t* r = q_join_grow(nk, mk);
        if (!r || RAY_IS_ERR(r)) err = r ? r : q_err(QE_OOM);
        else {
            *nk = r;
            r = q_join_grow(nv, mv);
            if (!r || RAY_IS_ERR(r)) { err = r ? r : q_err(QE_OOM); q_index_ungrow(*nk, n0, was); }
            else *nv = r;
        }
    }
    if (mk && !RAY_IS_ERR(mk)) ray_release(mk);
    if (mv && !RAY_IS_ERR(mv)) ray_release(mv);
    return err;
}

/* A write of more rows than this rebuilds a `g` index once after it, where each row's upkeep (q_attr_write_hold)
 * walks its key's chain and the ordered first rows: past it the rows cost more than the rebuild. */
#define G_ROW_UPKEEP 64

/* For a write of n rows past G_ROW_UPKEEP to a `g` list: a copy of x without the letter, which the write runs on
 * and q_attr_regroup groups after.  NULL where x follows its rows one by one. */
static ray_t* bulk_ungrouped_copy(ray_t* x, int64_t n) {
    return n > G_ROW_UPKEEP && q_attr_letter(x) == 'g' ? q_attr_set_letter(0, x) : NULL;
}

/* Every value at its settled position — a hit, or a miss's slot once grown (its first occurrence rewrites itself,
 * a repeat overwrites it: last wins): a table slot's items are rows, so the amend's table level stores them; else one
 * typed scatter when the shapes allow, else the item store; in place at rc 1 either way.  NULL on success. */
static ray_t* store_run(ray_t** nv, ray_t* pos, ray_t* vy) {
    ray_t* bare = bulk_ungrouped_copy(*nv, q_count(pos));
    if (bare) {
        ray_t* err = RAY_IS_ERR(bare) ? bare : store_run(&bare, pos, vy);
        if (err) {
            if (err != bare) ray_release(bare);
            return err;
        }
        ray_release(*nv);
        *nv = q_attr_regroup(bare);
        return NULL;
    }
    int amend = (*nv)->type == RAY_TABLE || (*nv)->type == RAY_ENUM;   /* the amend home writes rows and domains */
    ray_t* r = amend ? q_index_amend(*nv, &pos, 1, NULL, vy) : scatter_store(*nv, pos, vy);
    if (r && RAY_IS_ERR(r)) return r;
    if (r) { *nv = r; return NULL; }
    const int64_t* d = (const int64_t*)ray_data(pos);
    for (int64_t j = 0, m = q_count(pos); j < m; j++) {
        ray_t* e = q_index_elem_at(vy, j);
        if (!e || RAY_IS_ERR(e)) return e ? e : q_err(QE_OOM);
        r = vec_store(*nv, d[j], e);
        ray_release(e);
        if (RAY_IS_ERR(r)) return r;
        *nv = r;
    }
    return NULL;
}

/* THE dict write: the payload (ky;vy) at pos, the settled position of every item (run_positions' law: the misses
 * take n0.. in first-occurrence order).  strict is Append's law (`,:`, ref/join.md:173: a value the slot cannot
 * hold is 'type, checked before any write); else Join's (ref/join.md:33: the slot boxes).  A header at rc 1 is
 * exclusive (own_slot's law): its slots are lifted, written where they stand — a shared slot copies itself at
 * store time — and put back; a shared header gets a new one.  x consumed on success, the caller's on error —
 * consistent (both slots one length) but, past the type check, not transactional: an OOM mid-store leaves the
 * earlier stores standing, as #688's in-place amend does.  ky/vy borrowed; pos consumed. */
static ray_t* dict_put(ray_t* x, ray_t* ky, ray_t* vy, ray_t* pos, int strict) {
    ray_t** slots = ray_dict_slots(x);
    int64_t n0 = q_count(slots[0]), m = q_count(pos), added = 0;
    const int64_t* d = (const int64_t*)ray_data(pos);
    for (int64_t j = 0; j < m; j++) if (d[j] >= n0 + added) added = d[j] + 1 - n0;
    if (m == 0) { ray_release(pos); return x; }
    if (!misses_fit(slots[0], ky, d, m, n0) || (strict && !run_fits(slots[1], vy))) {
        ray_release(pos);
        return q_err(QE_TYPE);
    }
    if (added && g_in_place && !q_type_is_table(slots[0]) && q_index_is_step(x)) {
        ray_release(pos);
        return q_err(QE_STEP);
    }
    int excl = x->rc == 1 && !(x->attrs & (RAY_ATTR_ARENA | RAY_ATTR_SLICE));
    ray_t* nk = slots[0];
    ray_t* nv = slots[1];
    if (excl) slots[0] = slots[1] = NULL;
    else { ray_retain(nk); ray_retain(nv); }
    ray_t* err = NULL;
    if (!strict && !run_fits(nv, vy)) {
        ray_t* b = items(nv, NULL, q_count(nv));
        if (RAY_IS_ERR(b)) err = b;
        else { ray_release(nv); nv = b; }
    }
    if (!err && added) err = grow_misses(&nk, &nv, ky, vy, d, m, n0, added);
    if (!err) err = store_run(&nv, pos, vy);
    ray_release(pos);
    if (err || excl) {
        if (excl) { slots[0] = nk; slots[1] = nv; }
        else { ray_release(nk); ray_release(nv); }
        return err ? err : x;
    }
    ray_t* nd = ray_dict_new(nk, nv);
    if (!nd || RAY_IS_ERR(nd)) return nd ? nd : q_err(QE_OOM);
    ray_release(x);
    return nd;
}

/* ===== THE keyed-table write (contract: q_index.h) ======================= */

/* insert's positions (ref/insert.md:56): a hit is 'insert; every row takes its own new slot in payload order — a
 * payload's own repeats are rows, as they are for a plain table.  pos consumed. */
static ray_t* insert_positions(ray_t* pos, int64_t n0) {
    int64_t* d = (int64_t*)ray_data(pos);
    for (int64_t j = 0, m = q_count(pos); j < m; j++) {
        if (d[j] < n0) { ray_release(pos); return q_err(QE_INSERT); }
        d[j] = n0 + j;
    }
    return pos;
}

/* the rows mj (ctx) names of one payload column — a general column boxed (items): a dict cell must reach the
 * row-append as a dict, not as the table a collapsed run would make of it (D43) */
static ray_t* miss_col(void* ctx, ray_t* col) {
    ray_t* mj = ctx;
    if (col->type != RAY_LIST) return q_index_at(col, &mj, 1);
    return items(col, (const int64_t*)ray_data(mj), q_count(mj));
}

/* one slot table grown by the payload rows mj names through THE row-append home — in the slack when the slot is
 * ours at rc 1, else by the copy.  *pt replaced on success; NULL on success, else the error with *pt untouched. */
static ray_t* keyed_grow(ray_t** pt, ray_t* p, ray_t* mj) {
    ray_t* pm = q_table_map_cols(miss_col, mj, p);
    if (!pm || RAY_IS_ERR(pm)) return pm ? pm : q_err(QE_OOM);
    ray_t* g = q_table_append(*pt, pm, (*pt)->rc == 1, 1);
    ray_release(pm);
    if (!g || RAY_IS_ERR(g)) return g ? g : q_err(QE_OOM);
    ray_release(*pt);
    *pt = g;
    return NULL;
}

/* every payload column hit names (a boolean per column; NULL: every column) stored at its position (store_run's
 * law; an enum column through the amend's enum arm — its positions copy, coerce, stamp), each on the column lifted
 * out of its slot so it writes where it stands at rc 1 — a shared column copies itself there, a shared header
 * copies first.  NULL on success. */
static ray_t* keyed_store(ray_t** pt, ray_t* p, ray_t* pos, ray_t* hit) {
    ray_t* t = ray_cow(*pt);
    if (!t || RAY_IS_ERR(t)) return t ? t : q_err(QE_OOM);
    *pt = t;
    for (int64_t c = 0, nc = ray_table_ncols(t); c < nc; c++) {
        if (hit && !((const bool*)ray_data(hit))[c]) continue;
        ray_t* col = ray_table_get_col_idx(t, c);
        ray_t* pc = ray_table_get_col_idx(p, c);
        ray_retain(col);
        ray_table_set_col_idx(t, c, RAY_NULL_OBJ);
        ray_t* err = NULL;
        if (q_enum_is(col)) {
            ray_t* r = q_index_amend(col, &pos, 1, NULL, pc);
            if (RAY_IS_ERR(r)) err = r; else col = r;
        } else err = store_run(&col, pos, pc);
        ray_table_set_col_idx(t, c, col);
        ray_release(col);
        if (err) return err;
    }
    return NULL;
}

ray_t* q_index_keyed_put(ray_t* x, ray_t* y, ray_t* hit, int mode, int exclusive) {
    if (!q_type_is_keyed(x) || !q_type_is_keyed(y)) return q_err(QE_TYPE);
    ray_t** xs = ray_dict_slots(x);
    ray_t** ys = ray_dict_slots(y);
    int64_t n0 = q_count(xs[0]), m = q_count(ys[0]);
    int64_t nkc = ray_table_ncols(xs[0]), nvc = ray_table_ncols(xs[1]);
    if (ray_table_ncols(ys[0]) != nkc || ray_table_ncols(ys[1]) != nvc) return q_err(QE_TYPE);
    if (hit && (hit->type != RAY_BOOL || q_count(hit) != nvc)) return q_err(QE_TYPE);
    if (m == 0) { ray_retain(x); return x; }
    ray_t* tk = q_table_rows_typed(xs[0], ys[0]);   /* the gate over both parts, before any write */
    if (RAY_IS_ERR(tk)) return tk;
    ray_t* tv = q_table_rows_typed(xs[1], ys[1]);
    if (RAY_IS_ERR(tv)) { ray_release(tk); return tv; }
    ray_t* pos = dict_pos(x, tk);
    if (pos && !RAY_IS_ERR(pos) && (pos->type != RAY_I64 || q_count(pos) != m)) { ray_release(pos); pos = q_err(QE_TYPE); }
    if (pos && !RAY_IS_ERR(pos)) pos = mode == Q_KEYED_INSERT ? insert_positions(pos, n0) : run_positions(x, tk, pos);
    ray_t* err = !pos ? q_err(QE_OOM) : RAY_IS_ERR(pos) ? pos : NULL;
    const int64_t* d = err ? NULL : (const int64_t*)ray_data(pos);
    int64_t added = 0;
    for (int64_t j = 0; !err && j < m; j++) if (d[j] >= n0 + added) added = d[j] + 1 - n0;
    ray_t* mj = err || !added ? NULL : first_misses(d, m, n0, added);
    if (mj && RAY_IS_ERR(mj)) { err = mj; mj = NULL; }
    uint8_t* was = err ? NULL : (uint8_t*)malloc((size_t)(nkc > 0 ? nkc : 1));
    if (!err && !was) err = q_err(QE_WSFULL);
    if (err) {
        if (pos && err != pos) ray_release(pos);
        if (mj) ray_release(mj);
        ray_release(tk);
        ray_release(tv);
        return err;
    }
    int excl = exclusive && x->rc == 1 && !(x->attrs & (RAY_ATTR_ARENA | RAY_ATTR_SLICE));
    ray_t* nk = xs[0];
    ray_t* nv = xs[1];
    if (excl) xs[0] = xs[1] = NULL;
    else { ray_retain(nk); ray_retain(nv); }
    for (int64_t c = 0; c < nkc; c++) was[c] = ray_table_get_col_idx(nk, c)->attrs;
    if (mj) err = keyed_grow(&nk, tk, mj);
    if (mj && !err && (err = keyed_grow(&nv, tv, mj)) != NULL)    /* both slots one length */
        for (int64_t c = 0; c < nkc; c++) q_index_ungrow(ray_table_get_col_idx(nk, c), n0, was[c]);
    if (!err && mode != Q_KEYED_INSERT) err = keyed_store(&nv, tv, pos, hit);
    free(was);
    ray_release(pos);
    ray_release(tk);
    ray_release(tv);
    if (mj) ray_release(mj);
    if (excl) { xs[0] = nk; xs[1] = nv; }
    if (err) {
        if (!excl) { ray_release(nk); ray_release(nv); }
        return err;
    }
    if (excl) { ray_retain(x); return x; }
    ray_t* nd = ray_dict_new(nk, nv);                /* consumes both */
    return nd ? nd : q_err(QE_OOM);
}

/* the store mask of a dict row: the value columns it names (the rest keep their cell on a hit); a name no column
 * carries, or a repeated one, is the amend law's 'index — the path must exist */
static ray_t* row_cols(ray_t* v, ray_t* row) {
    int64_t named = 0, nc = ray_table_ncols(v);
    ray_t* hit = ray_vec_new(RAY_BOOL, nc > 0 ? nc : 1);
    if (!hit || RAY_IS_ERR(hit)) return hit ? hit : q_err(QE_OOM);
    hit->len = nc;
    bool* b = (bool*)ray_data(hit);
    for (int64_t c = 0; c < nc; c++) {
        ray_t* ka = ray_sym(ray_table_col_name(v, c));
        ray_t* cell = ray_dict_get(row, ka);
        ray_release(ka);
        b[c] = cell != NULL;
        if (!cell) continue;
        if (RAY_IS_ERR(cell)) { ray_release(hit); return cell; }
        ray_release(cell);
        named++;
    }
    if (named != q_count(ray_dict_keys(row))) { ray_release(hit); return q_err(QE_INDEX); }
    return hit;
}

/* the keyed table's run of one, `kt[k]:v` (ref/assign.md; .aiAmendTest): the key and the value each the one
 * row of their slot's schema (q_table_rows_normalize) — a dict value names its columns, the rest retained on a
 * hit and null on a miss; a list or an atom is the whole row.  x consumed on success. */
static ray_t* keyed_put1(ray_t* x, ray_t* key, ray_t* v) {
    ray_t** xs = ray_dict_slots(x);
    ray_t* hit = q_type_is_plain_dict(v) ? row_cols(xs[1], v) : NULL;
    if (hit && RAY_IS_ERR(hit)) return hit;
    ray_t* kr = q_table_rows_normalize(xs[0], key, Q_ROWS_JOIN);
    ray_t* vr = kr && !RAY_IS_ERR(kr) ? q_table_rows_normalize(xs[1], v, Q_ROWS_JOIN) : NULL;
    ray_t* y = NULL;
    if (!kr || RAY_IS_ERR(kr)) y = kr ? kr : q_err(QE_TYPE);
    else if (!vr || RAY_IS_ERR(vr)) { ray_release(kr); y = vr ? vr : q_err(QE_TYPE); }
    else y = ray_dict_new(kr, vr);                   /* consumes both */
    ray_t* r = y && !RAY_IS_ERR(y) ? q_index_keyed_put(x, y, hit, Q_KEYED_UPSERT, x->rc == 1) : y ? y : q_err(QE_OOM);
    if (y && !RAY_IS_ERR(y)) ray_release(y);
    if (hit) ray_release(hit);
    if (!RAY_IS_ERR(r)) ray_release(x);
    return r;
}

/* the run of one: an atom enlists to its typed vector (so the miss grows typed), anything else is one item of a
 * general list (enlist would make a table of a dict) */
static ray_t* run1(ray_t* v) {
    return ray_is_atom(v) ? ray_enlist_fn(&v, 1) : ray_list_append(ray_list_new(1), v);
}

/* x, or its dict value list, through `collapse`; the write stands whatever it answers.  Consumes x. */
static ray_t* vals_collapse(ray_t* x, ray_t* (*collapse)(ray_t*)) {
    if (!x || RAY_IS_ERR(x)) return x;
    ray_t* v = x->type == RAY_LIST ? x : x->type == RAY_DICT ? ray_dict_slots(x)[1] : NULL;
    if (!v || v->type != RAY_LIST) return x;
    ray_t* cv = collapse(v);
    if (!cv || RAY_IS_ERR(cv) || cv == v) {
        if (cv && RAY_IS_ERR(cv)) ray_error_free(cv); else if (cv) ray_release(cv);
        return x;
    }
    ray_t* nd = cv;
    if (v != x) {
        ray_retain(ray_dict_slots(x)[0]);
        nd = ray_dict_new(ray_dict_slots(x)[0], cv);     /* consumes both, on failure too */
        if (!nd || RAY_IS_ERR(nd)) { if (nd) ray_error_free(nd); return x; }
    }
    ray_release(x);
    return nd;
}

/* A table value list is a list of records (basics/glossary.md:769): the same dict over its rows, which a write
 * extends and dict_put1 makes a table again only if every value is still a like record.  Owned. */
static ray_t* dict_rows(ray_t* x) {
    ray_t* rows = q_list_uncollapse(ray_dict_slots(x)[1]);
    if (!rows || RAY_IS_ERR(rows)) return rows ? rows : q_err(QE_OOM);
    ray_retain(ray_dict_slots(x)[0]);
    ray_t* d = ray_dict_new(ray_dict_slots(x)[0], rows);
    return d ? d : q_err(QE_OOM);
}

/* one key at settled position p: the run of one — or the keyed table's row put, which finds its own row.  A table
 * domain over vector values is a dict (its keys grow by the row join).  A table as the VALUE list takes the row
 * among its rows (dict_rows) and stays a table while they are like, so a ragged one widens its columns (qcheck
 * qc.q:145); a NEW key's record grows the list as Join does (uqf test_registries.q:53-65).  Atoms wait for the
 * level: typing them here would refuse the next key's write. */
static ray_t* dict_put1(ray_t* x, ray_t* key, int64_t p, ray_t* v) {
    ray_t** slots = ray_dict_slots(x);
    if (q_type_is_keyed(x)) return keyed_put1(x, key, v);
    if (q_type_is_table(slots[1])) {
        /* a row at a NEW key is a row of the table: Join's row law null-fills an absent column and refuses a foreign
         * one (uqf test_registries.q:53, a registry of declarations) */
        ray_t* row = NULL;
        if (p >= q_count(slots[0]) && q_type_is_plain_dict(v)) {
            ray_t* rows = q_table_rows_normalize(slots[1], v, Q_ROWS_JOIN);
            if (!rows || RAY_IS_ERR(rows)) return rows ? rows : q_err(QE_OOM);
            row = q_index_elem_at(rows, 0);
            ray_release(rows);
            if (!row || RAY_IS_ERR(row)) return row ? row : q_err(QE_OOM);
            v = row;
        }
        ray_t* d = dict_rows(x);
        if (RAY_IS_ERR(d)) { if (row) ray_release(row); return d; }
        ray_t* r = dict_put1(d, key, p, v);
        if (row) ray_release(row);
        if (RAY_IS_ERR(r)) { ray_release(d); return r; }
        ray_release(x);
        return vals_collapse(r, q_list_collapse_rows);
    }
    if (!(is_coll(slots[0]) || q_type_is_table(slots[0])) || !is_coll(slots[1])) return q_err(QE_TYPE);
    int grow = p >= q_count(slots[0]) && q_type_is_plain_dict(v);
    ray_t* ky = run1(key);
    ray_t* vy = run1(v);
    ray_t* pos = ray_vec_new(RAY_I64, 1);
    ray_t* r = NULL;
    if (RAY_IS_ERR(ky)) r = ky;
    else if (RAY_IS_ERR(vy)) r = vy;
    else if (RAY_IS_ERR(pos)) r = pos;
    if (!r) {
        pos->len = 1;
        ((int64_t*)ray_data(pos))[0] = p;
        r = dict_put(x, ky, vy, pos, 1);
    } else if (!RAY_IS_ERR(pos)) ray_release(pos);
    if (!RAY_IS_ERR(ky)) ray_release(ky);
    if (!RAY_IS_ERR(vy)) ray_release(vy);
    return grow ? vals_collapse(r, q_list_collapse_rows) : r;
}

ray_t* q_index_dict_align(ray_t* x, ray_t* ykeys) {
    int64_t n0 = q_count(ray_dict_slots(x)[0]), m = q_count(ykeys), added = 0, miss = 0;
    ray_t* pos = m ? dict_pos(x, ykeys) : ray_vec_new(RAY_I64, 1);
    if (!pos || RAY_IS_ERR(pos)) return pos ? pos : q_err(QE_OOM);
    if (!m) pos->len = 0;
    int run = pos->type == RAY_I64 && q_count(pos) == m;
    for (int64_t j = 0; run && j < m; j++) miss |= ((const int64_t*)ray_data(pos))[j] >= n0;
    if (miss || !run) pos = run_positions(x, ykeys, pos);        /* a hit-only run needs no repeat settling */
    if (RAY_IS_ERR(pos)) return pos;
    const int64_t* d = (const int64_t*)ray_data(pos);
    for (int64_t j = 0; j < m; j++) if (d[j] >= n0 + added) added = d[j] + 1 - n0;
    ray_t* out = ray_vec_new(RAY_I64, n0 + added > 0 ? n0 + added : 1);
    if (!out || RAY_IS_ERR(out)) { ray_release(pos); return out ? out : q_err(QE_OOM); }
    out->len = n0 + added;
    int64_t* o = (int64_t*)ray_data(out);
    for (int64_t r = 0; r < n0 + added; r++) o[r] = m;
    for (int64_t j = m - 1; j >= 0; j--) o[d[j]] = j;              /* reversed, so the first occurrence wins */
    ray_release(pos);
    return out;
}

/* the join writes the rows (dict_rows), then collapses its completed level */
static ray_t* dict_join_rows(ray_t* x, ray_t* y, int strict) {
    ray_t* d = dict_rows(x);
    if (RAY_IS_ERR(d)) return d;
    ray_t* r = q_index_dict_join(d, y, strict);
    if (RAY_IS_ERR(r)) { ray_release(d); return r; }
    ray_release(x);
    return vals_collapse(r, q_list_collapse);
}

ray_t* q_index_dict_join(ray_t* x, ray_t* y, int strict) {
    ray_t** slots = ray_dict_slots(x);
    if (q_type_is_table(slots[1])) return q_count(ray_dict_slots(y)[0]) ? dict_join_rows(x, y, strict) : x;
    ray_t* ky = ray_dict_slots(y)[0];
    ray_t* vy = ray_dict_slots(y)[1];
    if (!is_items(slots[0]) || !is_items(slots[1]) || !is_items(ky) || !q_type_is_iter(vy)) return q_err(QE_TYPE);
    int64_t m = q_count(ky);
    if (m == 0) return x;
    ray_t* pos = dict_pos(x, ky);
    if (!pos || RAY_IS_ERR(pos)) return pos ? pos : q_err(QE_TYPE);
    pos = run_positions(x, ky, pos);
    if (RAY_IS_ERR(pos)) return pos;
    ray_retain(vy);
    ray_t* cy = strict ? pair_cast(slots[1], vy) : vy;
    if (RAY_IS_ERR(cy)) { ray_release(pos); return cy; }
    ray_t* r = dict_put(x, ky, cy, pos, strict);
    ray_release(cy);
    return r;
}

/* Amend Entire: the selection is x itself.  x consumed on success. */
static ray_t* amend_entire(ray_t* x, ray_t* f, ray_t* y) {
    ray_t* nv = leaf_apply(f, x, y);
    if (!nv || RAY_IS_ERR(nv)) return nv ? nv : q_err(QE_TYPE);
    ray_release(x);
    return nv;
}

/* leaf store at ONE index i0: read S, apply, store (a dict key miss reads the typed null and the store INSERTS —
 * ref/amend.md).  p >= 0 is a dict key's position the run's Find already settled; -1 looks it up here.
 * An ABSENT key under an operator is undefined, exactly `a+:5` on an unbound name (ref/assign.md:135; owner ruling
 * 2026-09-17): S is the operator's identity, never the miss null, so `()!()` accumulates under `+` (i100) and `^`,
 * whose identity is y's own null, stores y.  The step dictionary (`s#) is excluded — it defines every key. */
static ray_t* leaf1(ray_t* x, ray_t* i0, int64_t p, ray_t* f, ray_t* y) {
    ray_t* nv;
    if (f) {
        ray_t* keys = p >= 0 ? ray_dict_slots(x)[0] : NULL;
        const q_op_t* row = keys && p >= q_count(keys) && !q_index_is_step(x) && y
                          ? q_registry_row_of(f, Q_DYADIC) : NULL;
        ray_t* s = row ? q_ops_identity(row->name, QI_VALUE) : NULL;
        if (!s && row && q_ops_identity_is_null(row->name)) nv = leaf_apply(NULL, NULL, y);
        else {
            if (!s) s = p >= 0 ? dict_read(x, ray_i64(p), i0) : index_level(x, i0, 0);
            if (!s || RAY_IS_ERR(s)) return s ? s : q_err(QE_TYPE);
            nv = leaf_apply(f, s, y);
            ray_release(s);
        }
    } else {
        nv = leaf_apply(NULL, NULL, y);
        if (g_store) nv = pair_cast(q_type_is_plain_dict(x) ? ray_dict_slots(x)[1] : x, nv);
    }
    if (!nv || RAY_IS_ERR(nv)) return nv ? nv : q_err(QE_TYPE);
    ray_t* r = p >= 0 ? dict_put1(x, i0, p, nv) : store_level(x, i0, nv);
    ray_release(nv);
    return r;
}

/* A completed level owns the homogeneity invariant (owner ruling 2026-09-14: amends and removals collapse, appends
 * never do): same-typed ATOMS are the typed vector, like records stay a list (ref/assign.md:57; resq on kdb).  Once
 * per level: per item would type the second item of `x[0 1]:(`b;2)`.  Consumes x. */
static ray_t* level_collapse(ray_t* x) { return vals_collapse(x, q_list_collapse_atoms); }

/* The slot x's child at atom index i0 sits in, when the LEVEL is ours to write: x at rc 1 and its slot array (a
 * list's own slots, a dict's value list, a table's column list) held by x alone.  The child itself may be shared —
 * the store copies it where it stands (ray_cow, the consume convention).  NULL: the path-copying walk. */
static ray_t** slot_of(ray_t* x, ray_t* i0) {
    if (!x || !i0 || x->rc != 1 || (x->attrs & (RAY_ATTR_ARENA | RAY_ATTR_SLICE))) return NULL;
    ray_t* l = x;
    int64_t p = -1;
    if (x->type == RAY_DICT || x->type == RAY_TABLE) {
        l = ray_dict_slots(x)[1];
        if (!l || l->type != RAY_LIST || l->rc != 1 || (l->attrs & (RAY_ATTR_ARENA | RAY_ATTR_SLICE))) return NULL;
        if (x->type == RAY_TABLE) {
            if (i0->type != -RAY_SYM) return NULL;
            for (int64_t c = 0, n = ray_table_ncols(x); c < n && p < 0; c++)
                if (ray_table_col_name(x, c) == i0->i64) p = c;
        } else {
            ray_t* pos = key_pos(x, i0);
            if (!pos || RAY_IS_ERR(pos)) { if (pos) ray_release(pos); return NULL; }
            p = pos->i64;
            ray_release(pos);
        }
    } else if (x->type != RAY_LIST || !idx_i64(i0, &p)) return NULL;
    if (p < 0 || p >= q_count(l)) return NULL;
    ray_t** slot = (ray_t**)ray_data(l) + p;
    if (!*slot || RAY_IS_ERR(*slot)) return NULL;
    ray_list_written(l);
    return slot;
}

ray_t** q_index_item_slot(ray_t* x, ray_t* i0) {
    if (x->type != RAY_LIST && !q_type_is_plain_dict(x)) return NULL;
    ray_t* l = x->type == RAY_LIST ? x : ray_dict_slots(x)[1];
    return l && !q_attr_letter(l) && !ray_index_has(l) ? slot_of(x, i0) : NULL;
}

/* slot_of when the child too is ours at rc 1 — what a grow in the slack (`x[i],:y`) needs; a shared level anywhere
 * answers NULL and the path-copying walk COWs it there, as ref/amend.md's other-references law says. */
static ray_t** own_slot(ray_t* x, ray_t* i0) {
    ray_t** slot = slot_of(x, i0);
    return slot && (*slot)->rc == 1 && !((*slot)->attrs & (RAY_ATTR_ARENA | RAY_ATTR_SLICE)) ? slot : NULL;
}

/* The column slot a keyed table's cell `kt[k;`c]` sits in — `V[`c;p]`, the table axis law one level down — when x
 * and its value table are ours to write (the column copies itself at the store if shared); *pa is the row position,
 * owned.  NULL (a miss, a shared level) leaves the path-copying walk to answer. */
static ray_t** keyed_slot_of(ray_t* x, ray_t* key, ray_t* c, ray_t** pa) {
    if (x->rc != 1 || (x->attrs & (RAY_ATTR_ARENA | RAY_ATTR_SLICE))) return NULL;
    ray_t* pos = key_pos(x, key);
    if (!pos || RAY_IS_ERR(pos)) { if (pos) ray_release(pos); return NULL; }
    int64_t p = pos->i64;
    ray_release(pos);
    ray_t* v = ray_dict_slots(x)[1];
    ray_t** vl = ray_dict_slots(v) + 1;
    if (v->rc == 1 && (*vl)->rc != 1) {              /* flip's table shares the dict's list: ours once cowed */
        ray_t* nl = ray_cow(*vl);
        if (nl && RAY_IS_ERR(nl)) ray_error_free(nl); else if (nl) *vl = nl;
    }
    ray_t** slot = p < q_count(v) ? slot_of(v, c) : NULL;
    if (slot) *pa = ray_i64(p);
    return slot;
}

/* one index item at this level: the leaf, or the path continued through the child it names.  An exclusive path
 * lifts the child OUT of its slot (the slot's ref becomes the walk's, so rc 1 reaches the store and it writes where
 * it stands) and puts the amended child back; a table names its column at either depth (the axis law), a keyed
 * table's cell is a column's. */
static ray_t* amend_item(ray_t* x, ray_t* i0, ray_t* const* rest, int64_t k, ray_t* f, ray_t* y) {
    if (k == 0) {
        ray_t** slot = y && f && q_registry_row_of(f, Q_DYADIC) == q_ops_find(",", 1) ? own_slot(x, i0) : NULL;
        if (!slot && q_type_is_plain_dict(x)) {      /* one Find serves the read and the store */
            ray_t* pos = key_pos(x, i0);
            if (RAY_IS_ERR(pos)) return pos;
            int64_t p = pos->i64;
            ray_release(pos);
            return leaf1(x, i0, p, f, y);
        }
        if (!slot) return leaf1(x, i0, -1, f, y);
        ray_t* child = *slot;                        /* `x[i],:y` grows the child where it stands */
        *slot = NULL;
        ray_t* r = q_join_grow(&child, y);
        *slot = RAY_IS_ERR(r) ? child : r;
        return RAY_IS_ERR(r) ? r : x;
    }
    ray_t* ci = rest[0];
    ray_t* pa = NULL;
    ray_t** slot = own_slot(x, i0);
    if (!slot && ci && ci->type == -RAY_SYM) {
        if (x->type == RAY_TABLE && (slot = own_slot(x, ci)) != NULL) ci = i0;
        else if (q_type_is_keyed(x) && (slot = keyed_slot_of(x, i0, ci, &pa)) != NULL) ci = pa;
    }
    if (slot) {
        ray_t* child = *slot;
        *slot = NULL;
        ray_t* nc = amend_r(child, ci, rest + 1, k - 1, f, y);
        if (pa) ray_release(pa);
        if (RAY_IS_ERR(nc)) { *slot = child; return nc; }
        *slot = level_collapse(nc);
        return x;
    }
    ray_t* child = index_level(x, i0, !q_type_is_keyed(x));   /* absent: 'index, but a keyed miss amends its null row */
    if (!child || RAY_IS_ERR(child)) return child ? child : q_err(QE_TYPE);
    ray_t* nc = level_collapse(amend_r(child, rest[0], rest + 1, k - 1, f, y));
    if (RAY_IS_ERR(nc)) { ray_release(child); return nc; }
    ray_t* r = store_level(x, i0, nc);
    ray_release(nc);
    return r;
}

/* amend_item on an exclusive `g` general list writes its row in place, through the item's own slot too, so the row
 * is held out of its index across the write as vec_store holds it (the indexed-assignment law). */
static ray_t* amend_one(ray_t* x, ray_t* i0, ray_t* const* rest, int64_t k, ray_t* f, ray_t* y) {
    int64_t p = -1;
    ray_t* held = NULL;
    char l = x->type == RAY_LIST && q_attr_letter(x) == 'g' && x->rc == 1 &&
             !(x->attrs & (RAY_ATTR_ARENA | RAY_ATTR_SLICE)) && idx_i64(i0, &p) && p >= 0 && p < q_count(x)
           ? q_attr_write_hold(x, p, &held) : 0;
    ray_t* r = amend_item(x, i0, rest, k, f, y);
    if (!l) return r;
    if (!RAY_IS_ERR(r)) return q_attr_write_keep(l, held, r, p);
    (void)q_attr_write_keep(l, held, x, p);         /* the error left x as it was: its row goes back in place */
    return r;
}

/* sequential left-to-right accumulation over a selection (sel NULL = all
 * indices: dict keys / 0..n-1), so repeat-accumulation falls out.  x consumed
 * on success.  The retained guard keeps x alive across a mid-loop error and
 * STANDS IN for the ref a successful early step consumed — count-neutral
 * because every amend caller releases its ref on error.  whole: the items ARE
 * the indices (a dict's keys, a run Find ruled) and never distribute again;
 * dst: a dict run's settled positions, one per item (run_positions). */
static ray_t* amend_seq(ray_t* x, ray_t* sel, ray_t* const* rest, int64_t k,
                        ray_t* f, ray_t* y, int whole, const int64_t* dst) {
    ray_t* keys = (!sel && x->type == RAY_DICT) ? ray_dict_slots(x)[0] : NULL;
    if (keys) ray_retain(keys);                      /* outlives dict rebuilds */
    int64_t n = q_count(sel ? sel : keys ? keys : x);
    /* THE length law, once per level (ref/amend.md errors; conformable.md: an
     * atom conforms to everything, lists only at equal counts — so it must
     * fire for n==0 too, which a per-iteration check never reaches).  Pairing
     * reads the ITERATION domain, so a table of replacement ROWS pairs like
     * any list.  Before the guard: the caller's on-error release stays right. */
    if (y && q_type_is_iter(y) && q_count(y) != n) {
        if (keys) ray_release(keys);
        return q_err(QE_LENGTH);
    }
    ray_t* bare = keys ? NULL : bulk_ungrouped_copy(x, n);
    if (bare) {
        ray_t* r = RAY_IS_ERR(bare) ? bare : amend_seq(bare, sel, rest, k, f, y, whole, dst);
        if (RAY_IS_ERR(r)) {
            if (r != bare) ray_release(bare);
            return r;
        }
        ray_release(x);
        return q_attr_regroup(r);
    }
    if (sel && k == 0 && y &&
        (!f || q_registry_row_of(f, Q_DYADIC) == q_ops_find(":", 1))) {
        ray_retain(y);
        ray_t* cy = g_store ? pair_cast(x, y) : y;
        if (RAY_IS_ERR(cy)) { if (keys) ray_release(keys); return cy; }
        ray_t* r = scatter_store(x, sel, cy);   /* registry `:` IS plain replace */
        ray_release(cy);
        if (r) return r;
    }
    ray_retain(x);                                   /* the error-restore guard */
    ray_t* cur = x;
    ray_t* err = NULL;
    for (int64_t j = 0; j < n && !err; j++) {
        ray_t* yj = !y ? NULL                        /* ternary: no replacement */
                  : !q_type_is_iter(y) ? (ray_retain(y), y)
                  : q_index_elem_at(y, j);
        if (yj && RAY_IS_ERR(yj)) { err = yj; break; }
        ray_t* kj = sel  ? q_index_elem_at(sel, j)
                  : keys ? q_index_elem_at(keys, j)
                         : ray_i64(j);
        if (!kj || RAY_IS_ERR(kj)) err = kj ? kj : q_err(QE_OOM);
        else {
            ray_t* nd = dst ? leaf1(cur, kj, dst[j], f, yj)
                      : whole ? amend_one(cur, kj, rest, k, f, yj) : amend_r(cur, kj, rest, k, f, yj);
            ray_release(kj);
            if (RAY_IS_ERR(nd)) err = nd;
            else cur = nd;
        }
        if (yj) ray_release(yj);
    }
    if (keys) ray_release(keys);
    if (err) {
        ray_release(cur);            /* our copy chain, or the guard when cur==x */
        return err;
    }
    ray_release(x);                                  /* drop the guard */
    return cur;
}

static ray_t* amend_step(ray_t* x, ray_t* i0, ray_t* const* rest, int64_t k,
                         ray_t* f, ray_t* y);

/* An enum target at any depth (no path: amended entire): index-assign enforces the domain — an in-domain sym
 * coerces to its position, out-of-domain is 'cast (owner training `` el[0]:`oo ``); only plain replacement is
 * defined on 20h.  x consumed on success. */
static ray_t* amend_enum(ray_t* x, ray_t* i0, ray_t* const* rest, int64_t k, ray_t* f, ray_t* y) {
    if (f) return q_err(QE_TYPE);
    ray_t* ny = q_enum_coerce(q_enum_domain(x), y);
    if (!ny || RAY_IS_ERR(ny)) return ny ? ny : q_err(QE_TYPE);
    ray_t* p = q_enum_positions(x);
    if (!p || RAY_IS_ERR(p)) { ray_release(ny); return p ? p : q_err(QE_OOM); }
    ray_t* r = rest ? amend_step(p, i0, rest, k, f, ny) : amend_entire(p, f, ny);
    ray_release(ny);
    if (!r || RAY_IS_ERR(r)) { ray_release(p); return r ? r : q_err(QE_TYPE); }
    r = q_enum_stamp(r, q_enum_domain(x));
    if (r && !RAY_IS_ERR(r) && q_attr_letter(x) == 'g') r = q_attr_rebuild(r, 'g');   /* the positions were copied */
    if (r && !RAY_IS_ERR(r)) ray_release(x);
    return r;
}

static ray_t* amend_step(ray_t* x, ray_t* i0, ray_t* const* rest, int64_t k,
                         ray_t* f, ray_t* y) {
    if (x->type == RAY_ENUM) return amend_enum(x, i0, rest, k, f, y);
    if (!is_coll(x) && x->type != RAY_DICT && x->type != RAY_TABLE) return q_err(QE_TYPE);
    if (!i0 || RAY_IS_NULL(i0)) return amend_seq(x, NULL, rest, k, f, y, 1, NULL);
    ray_t* ei = index_by_enum(x, i0);
    if (ei) {
        ray_t* r = RAY_IS_ERR(ei) ? ei : amend_step(x, ei, rest, k, f, y);
        if (r != ei) ray_release(ei);
        return r;
    }
    if (x->type == RAY_DICT && !ray_is_atom(i0)) {   /* Find's ruling: one key, a run of keys, nested selectors */
        ray_t* pos = dict_pos(x, i0);
        if (!pos || RAY_IS_ERR(pos)) return pos ? pos : q_err(QE_TYPE);
        int rank = pos->type == -RAY_I64 ? 0 : pos->type == RAY_I64 ? 1 : pos->type == RAY_LIST ? 2 : -1;
        if (rank == 1 && k == 0) {                   /* the run's leaf takes its positions from this one Find */
            pos = run_positions(x, i0, pos);
            if (RAY_IS_ERR(pos)) return pos;
            ray_t** slots = ray_dict_slots(x);
            if (!f && y && is_coll(y) && q_count(y) == q_count(pos) && is_coll(slots[0]) && is_coll(slots[1]) &&
                run_fits(slots[1], y))
                return dict_put(x, i0, y, pos, 1);   /* `d[ks]:vs` IS `d,:ks!vs`; else item by item, as leaf1 casts */
            ray_t* r = amend_seq(x, i0, rest, k, f, y, 1, (const int64_t*)ray_data(pos));
            ray_release(pos);
            return r;
        }
        ray_release(pos);
        if (rank < 0) return q_err(QE_TYPE);
        return rank ? amend_seq(x, i0, rest, k, f, y, rank == 1, NULL) : amend_one(x, i0, rest, k, f, y);
    }
    if (is_coll(i0)) return amend_seq(x, i0, rest, k, f, y, 0, NULL);   /* a collection index distributes */
    return amend_one(x, i0, rest, k, f, y);
}

static ray_t* amend_r(ray_t* x, ray_t* i0, ray_t* const* rest, int64_t k,
                      ray_t* f, ray_t* y) {
    if (!x || RAY_IS_ERR(x)) return q_err(QE_TYPE);
    if (++g_depth > IDX_MAX_DEPTH) { g_depth--; return q_err(QE_STACK); }
    ray_t* r = amend_step(x, i0, rest, k, f, y);
    g_depth--;
    return r;
}

/* entry guards (ref/amend.md): a sym atom d is 'domain (handles resolve at the
 * name-lift seam, never here); a non-handle ATOM d selects d itself — top
 * level only, mid-path atoms 'type */
ray_t* q_index_amend(ray_t* x, ray_t* const* ix, int64_t k, ray_t* f, ray_t* y) {
    if (!x || RAY_IS_ERR(x)) return q_err(QE_TYPE);
    if (x->type == -RAY_SYM) return q_err(QE_DOMAIN);
    if (f && y && q_registry_row_of(f, Q_DYADIC) == q_ops_find(":", 1)) f = NULL;   /* Assign IS plain replace (ref/amend.md) */
    if (x->type == RAY_ENUM && k <= 0) return amend_enum(x, NULL, NULL, 0, f, y);
    if (k <= 0 || (!is_coll(x) && x->type != RAY_DICT && x->type != RAY_TABLE && x->type != RAY_ENUM))
        return amend_entire(x, f, y);
    int was = g_store;
    g_store = !f && y;
    ray_t* r = level_collapse(amend_r(x, ix[0], ix + 1, k - 1, f, y));
    g_store = was;
    return r;
}

ray_t* q_index_amend_at(ray_t* x, ray_t* i, ray_t* f, ray_t* y) {
    return q_index_amend(x, &i, 1, f, y);            /* @: path = enlist i */
}

ray_t* q_index_amend_dot(ray_t* x, ray_t* i, ray_t* f, ray_t* y) {
    if (!i || (!is_coll(i) && i->type != RAY_ENUM)) return q_err(QE_TYPE);   /* i is a list, an enum one too */
    int64_t k = q_count(i);
    if (k > IDX_MAX_DEPTH) return q_err(QE_STACK);
    ray_t* buf[16];
    ray_t** ix = k <= 16 ? buf : malloc((size_t)k * sizeof *ix);
    if (!ix) return q_err(QE_OOM);
    ray_t* r = NULL;
    int64_t got = 0;
    for (; got < k; got++) {
        ix[got] = q_index_elem_at(i, got);
        if (!ix[got] || RAY_IS_ERR(ix[got])) {
            r = ix[got] ? ix[got] : q_err(QE_TYPE);
            break;
        }
    }
    if (!r) r = q_index_amend(x, ix, k, f, y);
    for (int64_t j = 0; j < got; j++) ray_release(ix[j]);
    if (ix != buf) free(ix);
    return r;
}

ray_t* q_index_assign_wrap(ray_t* x, ray_t* y) {
    (void)x;
    ray_retain(y);
    return y;
}

/* Amend Entire with `,` on a vector or general list the writer owns outright: copy a matching run
 * into spare capacity or append its cells one by one through ray_vec_append / ray_list_append. Base concat
 * allocates na+nb and copies.  What base concat does and append does NOT is why the guard exists: a sym id is translated to
 * the column's domain and widened (append memcpy's esz bytes — so the domain must match and every id fit);
 * HAS_NULLS is derived from the result (so it is OR'd in here); a STR column merges pools.  A general list takes
 * each item of a list or typed vector as one cell and never collapses (an append is additive: owner 2026-09-14);
 * a table, dict or STR payload keeps the copying join's law.  An enum takes positions of its own domain (the
 * caller coerces).  An index-backed letter is admitted: its block is lifted off before the first write and the
 * retention law extends or drops it. */
int q_index_growable(ray_t* x, ray_t* y) {
    if (!x || !y || x->mmod || (x->attrs & (RAY_ATTR_SLICE | RAY_ATTR_ARENA | RAY_ATTR_HAS_LINK)) ||
        (y->attrs & RAY_ATTR_SLICE))
        return 0;
    if (x->type == RAY_LIST) return y->type == RAY_LIST || (ray_is_vec(y) && y->type != RAY_STR);
    if (x->type == RAY_ENUM) return y->type == RAY_ENUM && q_enum_domain(x) == q_enum_domain(y);
    if (!ray_is_vec(x) || x->type == RAY_STR || y->type != x->type) return 0;
    if (x->type == RAY_SYM) {
        if (ray_sym_vec_domain(x) != ray_sym_vec_domain(y)) return 0;
        for (int64_t i = 0, n = q_count(y); i < n; i++)
            if (ray_sym_dict_width(ray_read_sym(ray_data(y), i, RAY_SYM, y->attrs) + 1) > (x->attrs & RAY_SYM_W_MASK))
                return 0;
    }
    return 1;
}

/* The appends drop any index they find, so a u/g/p block is lifted off x and held across them; the retention law
 * extends it onto the grown x or lets it go.  A cell is shared with y, never copied: nothing writes through a
 * list to its cells.  Failure anywhere leaves x bare. */
ray_t* q_index_grow(ray_t** px, ray_t* y) {
    ray_t* x = *px;
    int64_t nx = q_count(x);
    char lx = q_attr_letter(x);
    ray_t* held = ray_index_has(x) ? x->index : NULL;
    if (held) { ray_retain(held); ray_index_drop(&x); }
    uint8_t esz = ray_sym_elem_size(y->type, y->attrs), xesz = ray_sym_elem_size(x->type, x->attrs);
    int nulls = x->type == RAY_ENUM && (y->attrs & RAY_ATTR_HAS_NULLS);
    x->attrs &= (uint8_t)~RAY_ATTR_SORTED;               /* append keeps attrs; the law re-derives s */
    int64_t n = q_count(y);
    int64_t copied = n > 1 && ray_vec_try_extend(x, y) ? n : 0;
    for (int64_t i = copied; i < n; i++) {
        ray_t* nv;
        if (x->type == RAY_LIST) {
            ray_t* cell = q_index_elem_at(y, i);
            nv = cell && !RAY_IS_ERR(cell) ? ray_list_append(x, cell) : cell;
            if (cell && !RAY_IS_ERR(cell)) ray_release(cell);
        } else {
            const void* elem = (const char*)ray_data(y) + i * esz;
            int64_t id = 0;
            if (esz != xesz) {
                ray_write_sym(&id, 0, (uint64_t)ray_read_sym(ray_data(y), i, RAY_SYM, y->attrs), RAY_SYM, x->attrs);
                elem = &id;
            }
            nulls |= ray_vec_is_null(y, i);
            nv = ray_vec_append(x, elem);
        }
        if (!nv || RAY_IS_ERR(nv)) { if (held) ray_release(held); *px = x; return nv ? nv : q_err(QE_OOM); }
        x = nv;
    }
    if (nulls) x->attrs |= RAY_ATTR_HAS_NULLS;
    q_enum_attr_set(x, 0);                               /* an enum's s rides its domain slot: the copying join drops it */
    *px = q_attr_append_keep(lx, nx, held, x);
    return NULL;
}

/* A block extended over rows the rollback removes goes with them: the letter is lost, never held at a stale length. */
void q_index_ungrow(ray_t* x, int64_t nx, uint8_t was) {
    if (ray_index_has(x)) ray_index_drop(&x);
    if (x->type == RAY_LIST)
        for (ray_t** slots = (ray_t**)ray_data(x); q_count(x) > nx;) ray_release(slots[--x->len]);
    x->len = nx;
    x->attrs = (x->attrs & (uint8_t)~(RAY_ATTR_SORTED | RAY_ATTR_HAS_NULLS)) | (was & (RAY_ATTR_SORTED | RAY_ATTR_HAS_NULLS));
}
