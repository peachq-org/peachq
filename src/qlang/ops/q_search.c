// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* ops/q_search.c — the SEARCH family: query a value against a REFERENCE and
 * report where it stands, without building a new collection.  `within` (in
 * the bounds?), `in` (a member?), `?` find (at which position?), `bin`/`binr`
 * (where does it fall in a sorted domain?).  Set algebra
 * (except/inter/union/distinct) is deliberately absent: it BUILDS
 * collections, so it is a different concept.
 *
 * `?` is multi-concept, so only the find ARM lives here; the glyph's
 * roll/deal/generate classifier stays in ops/q_rand.c and routes find shapes
 * to q_search_find.
 *
 * Assembled 2026-07-24 from ops/q_math.c (within) and ops/q_list.c (in, find)
 * — pure moves except within, rewritten onto the comparison primitives.
 * bin/binr were written here 2026-07-25; they had no q-layer body before. */
#define _POSIX_C_SOURCE 200809L
#include "qlang/q_count.h"
#include "qlang/q_registry_internal.h" /* the split's shared surface — brings qlang/q_registry.h + qlang/q_ops.h */
#include "qlang/base/q_err.h"
#include "qlang/base/q_type.h"  /* the type-axis home: the shape predicates and the int-lane reads */
#include "qlang/eval/q_eval.h"  /* q_eval_apply_value — within composes on `>=`/`<=`/`&` */
#include "qlang/ops/q_index.h"  /* q_index_elem_at, q_index_rank — THE element-read home and its rank axis */
#include "qlang/ops/q_dollar.h" /* q_dollar_cast — bin's int side widens to long */
#include "qlang/ops/q_bang.h"   /* q_bang — a dict left of `in` rebuilt through the `!` home */
#include "qlang/ops/q_table.h"  /* q_table_is_cell — the per-column rank rule a record probe is read under */
#include "lang/eval.h"     /* ray_in_fn, ray_find_fn */
#include "lang/internal.h" /* atom_eq, ray_sorted_bound */
#include "ops/idxop.h"     /* ray_index_item_row — Find through a general list's index */
#include "mem/heap.h"      /* RAY_ATTR_HAS_NULLS — ? find miss remap */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* ===== q `x within y` — inclusive bounds =================================== */

/* `x op y[k]` — y's item at k (an atom is its own) against the whole of x, taken
 * through the apply seam so the atomic lift and every shape law come with it
 * and this file owns no type knowledge. */
static ray_t* item_cmp(ray_t* x, ray_t* y, int64_t k, const char* op) {
    ray_t* b = ray_is_atom(y) ? (ray_retain(y), y) : q_index_elem_at(y, k);
    if (!b || RAY_IS_ERR(b)) return b ? b : q_err(QE_TYPE);
    ray_t* f = q_registry_lookup_name(op, strlen(op), Q_DYADIC);   /* borrowed */
    ray_t* av[2] = { x, b };
    ray_t* r = f ? q_eval_apply_value(f, av, 2) : NULL;
    ray_release(b);
    return r ? r : q_err(QE_TYPE);
}

/* ref/within.md: y is an ordered pair, or the flip of a list of ordered pairs.
 * BOTH forms are exactly `(x >= y 0) & (x <= y 1)`, so within owns no type
 * knowledge — chars, syms, temporals, nesting and the pair-flip all arrive via
 * the atomic lift on the comparison verbs.  y is BOUNDS, not an operand that
 * conforms to x, so the row is family `none` and this receives whole args. */
ray_t* q_within_wrap(ray_t* x, ray_t* y) {
    if (!x || !y || ray_is_atom(y)) return q_err(QE_TYPE);
    if (q_count(y) != 2) return q_err(QE_LENGTH);
    ray_t* ge = item_cmp(x, y, 0, ">=");
    if (RAY_IS_ERR(ge)) return ge;
    ray_t* le = item_cmp(x, y, 1, "<=");
    if (RAY_IS_ERR(le)) { ray_release(ge); return le; }
    ray_t* f = q_registry_lookup_name("&", 1, Q_DYADIC);      /* borrowed */
    ray_t* av[2] = { ge, le };
    ray_t* r = f ? q_eval_apply_value(f, av, 2) : NULL;
    ray_release(ge);
    ray_release(le);
    return r ? r : q_err(QE_TYPE);
}

/* ===== q `x in y` — membership ============================================= */

/* Whole-item scan over a STR list-of-strings: does any ITEM of y match v (Find's
 * sameness, q_match_exact)?  Indexes via ray_at_fn, the one read of that physical lane.  Borrows
 * both. */
static int seq_has_item(ray_t* y, ray_t* v) {
    int64_t n = q_count(y);
    for (int64_t i = 0; i < n; i++) {
        ray_t* ia = ray_i64(i);
        ray_t* ye = ray_at_fn(y, ia);                /* owned item */
        ray_release(ia);
        if (!ye || RAY_IS_ERR(ye)) { if (ye) ray_release(ye); continue; }
        int hit = v && q_match_exact(ye, v);
        ray_release(ye);
        if (hit) return 1;
    }
    return 0;
}

/* q `x in y` — membership (ref/in.md).  Where y is a TYPED vector the test is
 * left-atomic (delegates to base ray_in_fn).  Where y is a general LIST or a
 * TABLE, "in uses Find" (in.md:63) is the whole law: the flag is
 * `(y?x) < count y`, so the rank Find reads off y's first item, the whole-x
 * match, the row search and the empty-y miss all come from the one home.  A
 * dict's membership is its RANGE's (`x in value y`, owner ruling 2026-09-17;
 * `y?x` would answer a KEY, which a null key could not distinguish from a
 * miss).  A dict LEFT of an atom or vector y is left-atomic (in.md:22):
 * `(key x)!(value x) in y`; of a list y it is one item sought whole (in.md:34).  An atom or 1-item y Find refuses is
 * compared with `=`, the wider type mix; any longer or empty vector is Find's domain, of x's type.  A 1-char string x
 * against string y unwraps the base char row to an ATOM bool. */
ray_t* q_in_wrap(ray_t* x, ray_t* y) {
    if (!x || !y) return q_err(QE_TYPE);
    if (q_type_is_plain_dict(y)) {
        int vo = 0;
        ray_t* vv = q_table_dict_vals(y, &vo);
        if (!vv) return q_err(QE_TYPE);
        ray_t* r = q_in_wrap(x, vv);
        if (vo) ray_release(vv);
        return r;
    }
    if (q_type_is_plain_dict(x) && (ray_is_atom(y) || ray_is_vec(y))) {
        int vo = 0;
        ray_t* vv = q_table_dict_vals(x, &vo);
        if (!vv) return q_err(QE_TYPE);
        ray_t* v = q_in_wrap(vv, y);
        if (vo) ray_release(vv);
        if (!v || RAY_IS_ERR(v)) return v ? v : q_err(QE_TYPE);
        ray_t* r = q_bang(ray_dict_keys(x), v);
        ray_release(v);
        return r;
    }
    if (q_type_is_table(y) || y->type == RAY_LIST) {
        ray_t* i = q_search_find(y, x);
        if (!i || RAY_IS_ERR(i)) return i ? i : q_err(QE_TYPE);
        ray_t* n = ray_i64(q_count(y));
        ray_t* f = q_registry_lookup_name("<", 1, Q_DYADIC);  /* borrowed */
        ray_t* av[2] = { i, n };
        ray_t* r = f ? q_eval_apply_value(f, av, 2) : NULL;
        ray_release(i);
        ray_release(n);
        return r ? r : q_err(QE_TYPE);
    }
    /* an atom or 1-item y takes the wider type mix of a comparison, `x=first y` (in.md "Mixed argument types"):
     * the pairs `=` refuses are 'type, the rest compare, a numeric null meeting a numeric null, `()` answering
     * `()`.  A pair Find admits stays Find's, exact (basics/precision.md:217-221); byte against another type falls
     * to Find's 'type (owner ruling 2026-11-16); a general x is asked item by item below */
    int narrow = (ray_is_atom(y) && !q_type_is_str_atom(y)) || (ray_is_vec(y) && y->type != RAY_STR && q_count(y) == 1);
    if (narrow && (x->type == RAY_LIST ? q_count(x) == 0 : !q_search_admits(y, x) &&
                   ray_is_byte_only(-q_type_elem_tag(x)) == ray_is_byte_only(-q_type_elem_tag(y))))
        return item_cmp(x, y, 0, "=");
    if (x->type == RAY_LIST && y->type != RAY_STR) {
        /* left-atomic to the LEAVES (in.md:22), whatever the first item's rank: `x in\:y`, Each Left's own loop */
        if (q_count(x) == 0) return q_type_empty(RAY_BOOL);
        ray_t* f = q_registry_lookup_name("in", 2, Q_DYADIC);  /* borrowed */
        ray_t* av[2] = { x, y };
        return f ? q_adverb_apply(5, f, q_registry_row_of(f, Q_DYADIC), av, 2) : q_err(QE_TYPE);
    }
    /* STR-vector y (peachq list-of-strings): whole-item membership -> atom */
    if (y->type == RAY_STR && x->type == -RAY_STR)
        return ray_bool(seq_has_item(y, x) != 0);
    /* any other typed domain is Find's (ref/find.md:102 "Find is implicit in ... in"), so its type law rules */
    if ((y->type < 0 || (ray_is_vec(y) && y->type != RAY_STR)) && !q_search_admits(y, x))
        return q_err(QE_TYPE);
    /* Against a non-list y the comparison is left-atomic (ref/in.md) — one
     * boolean per item of x, and NONE is still boolean, where the base kernel
     * answers the untyped `()` that no downstream `where` survives.  A STR y
     * is excluded: it is a LIST of strings, seeking whole-x above. */
    if (y->type != RAY_STR && !ray_is_atom(x) && q_count(x) == 0)
        return q_type_empty(RAY_BOOL);
    ray_t* r = ray_in_fn(x, y);
    /* 1-char string x: base char membership returns a 1-vec; kdb wants an
     * ATOM (`"x" in "a"` -> 0b). */
    if (r && !RAY_IS_ERR(r) && x->type == -RAY_STR && ray_str_len(x) == 1 &&
        r->type == RAY_BOOL && q_count(r) == 1) {
        int b = ((const bool*)ray_data(r))[0] != 0;
        ray_release(r);
        return ray_bool(b != 0);
    }
    return r;
}

/* ===== row-wise search =====================================================
 * A table row is searched IN PLACE: the row kernel (ray_find_rows_fn) walks the domain comparing key columns cell
 * by cell, a typed cell under the kernel's compare (`0N~0N`, the int/long widening) and a boxed one under
 * q_match_exact, so nothing proportional to the domain is built per call but a table-valued column's rows
 * (row_col).  The q layer owns the probe's SHAPE (probe_cols) and the type gate. */

/* A column as the row kernel reads it: an atom is its one-row column, an enumeration its values (q_enum owns the
 * 20h representation; the kernel knows base types only).  Consumes c; owned. */
static ray_t* row_col(ray_t* c) {
    if (c && q_enum_is(c)) { ray_t* v = q_enum_val_image(c); ray_release(c); c = v; }
    if (c && !RAY_IS_ERR(c) && ray_is_atom(c)) { ray_t* v = ray_enlist_fn(&c, 1); ray_release(c); c = v; }
    if (c && q_type_is_table(c)) { ray_t* v = q_list_uncollapse(c); ray_release(c); c = v; }
    return c ? c : q_err(QE_OOM);
}

/* The domain's first k columns as the kernel reads them, each admitted against its probe column under Find's type
 * law (ref/find.md:42; owner ruling 2026-09-15: a foreign-typed cell is 'type, int and long widen).  Owned dc[0..k);
 * nonzero on a fault. */
static int row_domain(ray_t* x, ray_t** dc, ray_t* const* pc, int64_t k) {
    int bad = 0;
    for (int64_t j = 0; j < k; j++) {
        ray_t* c = ray_table_get_col_idx(x, j);
        ray_retain(c);
        dc[j] = row_col(c);
        if (RAY_IS_ERR(dc[j]) || (ray_is_vec(dc[j]) && dc[j]->type != RAY_STR && !q_search_admits(dc[j], pc[j]))) bad = 1;
    }
    return bad;
}

/* Find's miss is `count x` (find.md) where the kernel answers 0N: the atom, and every item of a run.  Consumes i. */
static ray_t* miss_is_count(ray_t* i, int64_t cnt) {
    if (!i || RAY_IS_ERR(i)) return i;
    if (ray_is_atom(i) && i->type == -RAY_I64 && RAY_ATOM_IS_NULL(i)) { ray_release(i); return ray_i64(cnt); }
    if (i->type == RAY_I64) {
        int64_t* d = (int64_t*)ray_data(i);          /* fresh rc=1 from find */
        for (int64_t j = 0, n = q_count(i); j < n; j++) if (d[j] == NULL_I64) d[j] = cnt;
        i->attrs &= (uint8_t)~RAY_ATTR_HAS_NULLS;
    }
    return i;
}

/* find.md's rank law one level up: a boxed list whose ITEMS are rows is a RUN
 * of records, not one record.  The DOMAIN settles the ambiguity — a collection
 * item can only be a FIELD where that column itself holds collections (a string
 * column), so a simple leading column means the probe is a list of rows.  `flip`
 * then hands it to the positional column path unchanged. */
static int probe_is_rowlist(ray_t* dom, ray_t* y) {
    if (!y || y->type != RAY_LIST || q_count(y) == 0) return 0;
    ray_t* y0 = ((ray_t**)ray_data(y))[0];
    if (!y0 || ray_is_atom(y0)) return 0;
    return !q_index_is_nested(ray_table_get_col_idx(dom, 0));
}

/* probe_cols' fault code as the q error it means */
static ray_t* probe_err(int bad) { return q_err(bad == 2 ? QE_LENGTH : QE_TYPE); }

/* One probe value v (consumed) against domain column col, into *pc as the kernel reads it, under Find's rank law
 * (ref/find.md:106): a value that is one ITEM of col is one field, anything else a run, and every value of a table
 * probe (`cols`) is a run.  Nonzero, probe_cols' arity fault, for a run of another width. */
static int probe_field(ray_t* col, ray_t* v, int cols, ray_t** pc, int64_t* m, int* rec) {
    int64_t l = -1;
    if (!ray_is_atom(v)) {
        if (cols || q_table_is_cell(col, v) != 1) l = q_count(v);
        else { ray_t* e = ray_list_append(ray_list_new(1), v); ray_release(v); v = e; }
    }
    *pc = row_col(v);
    if (RAY_IS_ERR(*pc)) return 1;
    if (l < 0) return 0;
    if (!*rec && l != *m) return 2;                   /* rows of unequal width */
    *rec = 0;
    *m = l;
    return 0;
}

/* Split a probe into one value per DOMAIN column.  A table probe FLIPS to its
 * column dict, so a table and a dict record share ONE path: named entries are
 * matched to the domain's own column names through find — order-free, and a
 * name the probe lacks lands out of range and refuses.  A list is positional.
 * *m gets the probe's row count and *rec whether it is a single RECORD, whose
 * answer is an atom rather than a run (find.md "a compatible record
 * (dictionary or list) or table").  Owned pc[0..k), each as the kernel reads it (row_col); nothing owned on a
 * shape mismatch, reported as 1 for a TYPE fault and 2 for an ARITY one. */
static int probe_cols(ray_t* x, ray_t* y, ray_t** pc, int64_t k, int64_t* m, int* rec) {
    if (ray_is_atom(y)) return -1;               /* find.md: a rank-2 x seeks rank-1 records */
    int rows = probe_is_rowlist(x, y), cols = rows || q_type_is_table(y);
    ray_t* fy = q_type_is_table(y) ? q_table_to_dict(y) : rows ? q_flip_wrap(y) : NULL;   /* owned */
    ray_t* d = fy ? fy : y;
    ray_t* pn = q_type_is_plain_dict(d) ? ray_dict_keys(d) : NULL;  /* borrowed */
    ray_t* pv = pn ? ray_dict_vals(d) : d;
    ray_t* fx = pn ? q_table_to_dict(x) : NULL;                     /* owned */
    ray_t* pos = fx && q_type_is_plain_dict(fx)
                     ? q_search_find(pn, ray_dict_keys(fx)) : NULL;
    if (fx) ray_release(fx);
    int bad = ((pn && (!pos || RAY_IS_ERR(pos))) || !pv) ? 1 : 0;
    /* a POSITIONAL record carries one field per domain column, so a count that
     * disagrees is an arity fault, not a type one: `.Q.ft` (ref/dotq.md) pins
     * `s 2 3` — two elements against one key column — as 'length. */
    if (!bad && q_count(pv) != k) bad = pn ? 1 : 2;
    *rec = 1;
    *m = 1;
    int64_t got = 0;
    for (; got < k && !bad; got++) {
        int64_t at = got;
        if (pos) {
            ray_t* e = q_index_elem_at(pos, got);
            at = e && q_type_is_int_atom(e) ? q_type_iatom_val(e) : -1;
            if (e) ray_release(e);
        }
        ray_t* v = at >= 0 && at < k ? q_index_elem_at(pv, at) : NULL;
        if (!v || RAY_IS_ERR(v)) { if (v) ray_release(v); bad = 1; break; }
        bad = probe_field(ray_table_get_col_idx(x, got), v, cols, &pc[got], m, rec);
    }
    if (bad)
        for (int64_t j = 0; j < got; j++) ray_release(pc[j]);
    if (fy) ray_release(fy);
    if (pos) ray_release(pos);
    return bad;
}

/* The shape law of a row search: a RECORD probe answers with an atom, a run of
 * rows with the index vector itself.  Consumes r. */
static ray_t* row_answer(ray_t* r, int rec) {
    if (!rec || !r || RAY_IS_ERR(r) || ray_is_atom(r)) return r;
    int64_t v = ((const int64_t*)ray_data(r))[0];
    ray_release(r);
    return ray_i64(v);
}

/* Is y the one-field RECORD of a one-column table rather than a run (owner 2026-09-16)?  A value at the column's
 * cell rank is: an atom, a string in a string column (finos/kdb dep.q:68 `moduleName in key .finos.dep.list`).  A
 * named record is never a cell, and an empty general column has no cell rank to read, so both keep probe_cols'
 * reading. */
static int probe_is_cell(ray_t* x, ray_t* y) {
    if (ray_table_ncols(x) != 1) return 0;
    if (ray_is_atom(y)) return 1;
    if (q_type_is_plain_dict(y) || q_type_is_table(y)) return 0;
    return q_table_is_cell(ray_table_get_col_idx(x, 0), y) == 1;
}

/* The row search proper over a record or run probe y of the k-column, n-row table x. */
static ray_t* find_rows_probe(ray_t* x, ray_t* y, int64_t k, int64_t n) {
    ray_t** pc = (ray_t**)calloc((size_t)k * 2, sizeof *pc);
    if (!pc) return q_err(QE_TYPE);
    ray_t** dc = pc + k;
    int64_t m;
    int rec;
    int bad = probe_cols(x, y, pc, k, &m, &rec);
    if (bad) { free(pc); return probe_err(bad); }
    bad = row_domain(x, dc, pc, k);
    ray_t* r = bad ? q_err(QE_TYPE) : ray_find_rows_fn(dc, pc, k, m, q_match_exact);
    for (int64_t j = 0; j < 2 * k; j++) ray_release(pc[j]);
    free(pc);
    return row_answer(miss_is_count(r, n), rec);
}

/* `t ? row` — the smallest row index of table x matching the probe (find.md Searching tables); a miss is
 * `count x`. */
static ray_t* find_rows(ray_t* x, ray_t* y) {
    int64_t k = ray_table_ncols(x), n = q_count(x);
    if (k <= 0 || !y) return q_err(QE_TYPE);
    if (!probe_is_cell(x, y)) return find_rows_probe(x, y, k, n);
    ray_t* rec = ray_enlist_fn(&y, 1);
    if (!rec || RAY_IS_ERR(rec)) return rec ? rec : q_err(QE_OOM);
    ray_t* r = find_rows_probe(x, rec, k, n);
    ray_release(rec);
    return r;
}

/* ===== q `?` find ==========================================================
 * list ? y -> find.  kdb miss semantics: the smallest index NOT in the list,
 * i.e. `count x` — rayfall find returns 0N on a miss (atom result) or
 * per-element 0N (vector needle), so both shapes are remapped to count here.
 * The dict reverse lookup keys[vals?y] composes on find, so it lives here
 * WITH find.  The roll/deal/generate arms of `?` live in ops/q_rand.c
 * (q_roll_wrap, the `?` shape dispatcher — it routes find shapes here). */

/* A dict search REPORTS KEYS: read the key domain at the index (or indices)
 * the value search landed on.  The index home null-fills an out-of-range index
 * — find's miss (count) and bin's miss (-1/0N) all become the key null that way
 * — but the mixed nulls come back BOXED, so collapse to the key type.  A KEYED
 * table's keys are a TABLE, which only that home reads.  Consumes i, borrows
 * keys. */
static ray_t* keys_at(ray_t* keys, ray_t* i) {
    ray_t* r = q_index_at(keys, &i, 1);
    ray_release(i);
    if (!r || r->type != RAY_LIST) return r;
    ray_t* c = q_typed_empty_like(q_list_collapse(r), keys);
    ray_release(r);
    return c;
}

int64_t q_search_find_item(ray_t* x, ray_t* v, int64_t cnt) {
    int64_t row = ray_index_item_row(x, v);          /* a `u#`/`g#` general list answers from its index */
    if (row > -2) return row < 0 || row >= cnt ? cnt : row;   /* the first row of all: past cnt is a miss */
    ray_t** ex = (ray_t**)ray_data(x);
    for (int64_t i = 0; i < cnt; i++)
        if (ex[i] && v && q_match_exact(ex[i], v)) return i;
    return cnt;
}

/* Find is type-specific relative to x (ref/find.md:42; owner ruling 2026-09-15): a needle reaches a typed domain at
 * the domain's own type or across the int/long pair (learn/python/examples/list.md:91 finds a long in an int
 * vector; IsItQ on q 5 04_lists_indexing.q:139-140), and is 'type otherwise, short included (IsItQ
 * 90_enumerated.q:9106,12672); a general-list needle is a run under the rank law, so each item is asked, and an
 * empty needle has nothing to compare.  Byte never mixes with the integers (owner ruling 2026-11-16).  The pairs
 * no source rules keep the kernel's coercion: real against float, an enum on a sym domain.  x a typed vector or
 * atom, never STR. */
int q_search_admits(ray_t* x, ray_t* y) {
    if (!y) return 1;
    if (y->type == RAY_LIST) {
        ray_t** e = (ray_t**)ray_data(y);
        for (int64_t i = 0, n = q_count(y); i < n; i++) if (!q_search_admits(x, e[i])) return 0;
        return 1;
    }
    int8_t d = x->type == -RAY_STR ? RAY_CHARV : x->type < 0 ? (int8_t)-x->type : x->type;
    if (y->type == RAY_STR) return d == RAY_CHARV;             /* a list of strings: char-vector items */
    int8_t t = y->type == -RAY_STR ? RAY_CHARV : y->type < 0 ? (int8_t)-y->type : y->type;
    if (t == d || t == RAY_ENUM || (ray_is_vec(y) && q_count(y) == 0)) return 1;
    return q_type_widens(d, t) || (q_type_is_float_tag(d) && q_type_is_float_tag(t));   /* a short is 'type (IsItQ 90_enumerated:12672) */
}

/* A needle y above the rank x's items have ("x?y looks for objects of rank n-1", find.md:88) is a run: y's FIRST
 * item decides the level (owner ruling 2026-11-09; KX in.md at 2b4bb842: "the first item of y is an atom, returns
 * ... which items of x match items of y").  `whole`: that item is at the rank sought, so every item of y is
 * matched whole where it stands — after an atom, "foo" is one item.  Else the first item is deeper and each item
 * is searched on its own, the rule re-read off ITS first item, so a ragged needle round-trips (`m?m@(3 1;1)`).
 * Over a typed x the leaf is Find itself, right-atomic as the older editions print `w?(10 5 -1;-8;3 17)` ->
 * (0 3 4;1;2 7) (docs-v1 search.md:132; list/find.qcmd records the divergence).  The answer keeps y's shape, a run
 * of atoms collapsing to the index vector.  Borrows both. */
static ray_t* find_items(ray_t* x, ray_t* y, int whole, int64_t cnt) {
    int64_t ny = q_count(y);
    if (ny == 0) return q_type_empty(RAY_I64);    /* no items sought: the long empty, so `x in ()` stays boolean */
    if (whole && ny > FIND_SCAN_NEEDLES && x->type == RAY_LIST && y->type == RAY_LIST && !q_list_has_hole(x) && !q_list_has_hole(y))
        return miss_is_count(ray_find_rows_fn(&x, &y, 1, ny, q_match_exact), cnt);   /* one column of rows: hashed */
    ray_t* out = ray_list_new(ny);
    if (RAY_IS_ERR(out)) return out;
    for (int64_t j = 0; j < ny; j++) {
        ray_t* ej = q_index_elem_at(y, j);
        if (ej && RAY_IS_ERR(ej)) { ray_release(out); return ej; }
        ray_t* rr = !ej ? ray_i64(cnt)
                  : whole && x->type == RAY_LIST ? ray_i64(q_search_find_item(x, ej, cnt)) : q_search_find(x, ej);
        if (ej) ray_release(ej);
        if (!rr || RAY_IS_ERR(rr)) { ray_release(out); return rr; }
        out = ray_list_append(out, rr);              /* retains */
        ray_release(rr);
        if (RAY_IS_ERR(out)) return out;
    }
    ray_t* c = q_list_collapse(out);
    ray_release(out);
    return c;
}

ray_t* q_search_find(ray_t* x, ray_t* y) {
    if (q_enum_is(x) || q_enum_is(y)) {
        ray_t* m[2];
        ray_t* bad = q_enum_meet(x, y, 0, m);
        if (bad) return bad;
        ray_t* r = q_search_find(m[0], m[1]);
        if (m[0]) ray_release(m[0]);
        if (m[1]) ray_release(m[1]);
        return r;
    }
    if (q_type_is_table(x)) return find_rows(x, y);
    /* kt?row — a keyed table IS keytable!valuetable, so the dict's reverse
     * lookup reads through unchanged: the KEY row at the value row found. */
    if (q_type_is_keyed(x)) {
        ray_t* i = find_rows(ray_dict_vals(x), y);
        if (!i || RAY_IS_ERR(i)) return i;
        return keys_at(ray_dict_keys(x), i);
    }
    /* d?y — reverse dictionary lookup (basics/dictsandtables.md): the key of
     * the FIRST value matching y, i.e. keys[vals?y]. */
    if (q_type_is_plain_dict(x)) {
        ray_t* keys = ray_dict_keys(x);              /* borrowed */
        if (!keys) return q_err(QE_TYPE);
        int vo = 0;
        ray_t* vv = q_table_dict_vals(x, &vo);
        if (!vv) return q_err(QE_TYPE);
        ray_t* i = q_search_find(vv, y);             /* find arm: miss -> count */
        if (vo) ray_release(vv);
        if (!i || RAY_IS_ERR(i)) return i;
        return keys_at(keys, i);
    }
    if (x && x->type == RAY_LIST) {
        if (y && y->type == RAY_LIST && q_count(y) == 0)
            return q_type_empty(RAY_I64);            /* `()` has no first item to read a rank off: zero items sought */
        int64_t cnt = q_count(x);
        int xd = q_index_rank(x) - 1;                /* the rank of x's items, read off the first (find.md) */
        int yd = q_index_rank(y);
        if (cnt == 0) return ray_is_atom(y) ? ray_i64(0) : find_items(x, y, 1, 0);   /* no rank to read: one miss per item */
        if (yd > xd) return find_items(x, y, yd - 1 == xd, cnt);
        if (yd == xd - 1) {
            /* a y one rank below x's items is sought enlisted (find.md:88, in.md:110; kdb transcript 2026-09-17) —
             * the step `,:` took to append it (join.md:192), so `"a.q" in l` finds what `l,:enlist "a.q"` nested */
            ray_t* ey = ray_enlist_fn(&y, 1);
            if (!ey || RAY_IS_ERR(ey)) return ey ? ey : q_err(QE_OOM);
            int64_t i = q_search_find_item(x, ey, cnt);
            ray_release(ey);
            return ray_i64(i);
        }
        return ray_i64(q_search_find_item(x, y, cnt));
    }
    if (x && ray_is_vec(x)) {
        if (x->type != RAY_STR && !q_search_admits(x, y)) return q_err(QE_TYPE);
        int64_t cnt = q_count(x);
        if (y && y->type == RAY_LIST) return find_items(x, y, 0, cnt);
        return miss_is_count(ray_find_fn(x, y), cnt);
    }
    return q_err(QE_TYPE);   /* unreachable: q_roll_wrap routes only find shapes here */
}

/* ===== q `x bin y` / `x binr y` — binary search ============================
 * kdbx/ref/bin.md:14: x sorted, y the same type, int and long mixed freely.
 * `bin` -> index of the LAST item <= y (-1 below the domain); `binr` -> the
 * FIRST item >= y (count x past the end).  A simple same-type vector searches
 * its storage (bin_lane); every other shape orders as asc does (ord_cmp).
 * Row-wise domains are below (bin_rows). */

/* A general list's item is borrowed (*own 0); any other value's is read, owned, and a position outside it (an
 * enumeration's null) reads its null, as indexing does. */
static ray_t* bin_item(ray_t* v, int64_t i, int* own) {
    *own = v->type != RAY_LIST;
    if (!*own) return ((ray_t**)ray_data(v))[i];
    return i >= 0 && i < q_count(v) ? q_index_elem_at(v, i) : ray_typed_null(-v->type);
}

/* Total order on two values: -1/0/1, *err on an incomparable pair.  A pair is
 * admitted by its types alone: one type is ordered as asc orders it
 * (q_sort_cmp), so a float pair compares exactly (kdbx/ref/precision.md:189-195
 * keeps tolerance from the sort keywords) and deeper ranks compare
 * item-by-item then break ties on length (bin.md "items are lexicographically
 * sorted").  Of two atom types only int and long are admitted, by value with
 * the int null as long's: any other mix (a float y with a long x) is 'type,
 * where comparison WOULD promote it. */
static int ord_cmp(ray_t* a, ray_t* b, int* err) {
    if (!a || !b || RAY_IS_ERR(a) || RAY_IS_ERR(b)) { *err = 1; return 0; }
    if (a->type == b->type && q_enum_is(a)) {              /* an enumeration orders by its values */
        ray_t* m[2];
        ray_t* r = q_enum_meet(a, b, 1, m);
        if (r) { ray_release(r); *err = 1; return 0; }
        int c = ord_cmp(m[0], m[1], err);
        ray_release(m[0]);
        ray_release(m[1]);
        return c;
    }
    if (a->type == b->type && (a->type < 0 || ray_is_vec(a))) return q_sort_cmp(a, b);
    if (a == b || atom_eq(a, b)) return 0;
    if (ray_is_atom(a) || ray_is_atom(b)) {
        if (!ray_is_atom(a) || !ray_is_atom(b) || !q_type_widens(a->type, b->type)) { *err = 1; return 0; }
        if (RAY_ATOM_IS_NULL(a) || RAY_ATOM_IS_NULL(b)) return RAY_ATOM_IS_NULL(a) ? -1 : 1;
        return q_type_as_i64(a) < q_type_as_i64(b) ? -1 : 1;
    }
    int64_t na = q_count(a), nb = q_count(b), n = na < nb ? na : nb;
    int c = 0;
    for (int64_t i = 0; i < n && !*err && !c; i++) {
        int oa, ob;
        ray_t* ea = bin_item(a, i, &oa);
        ray_t* eb = bin_item(b, i, &ob);
        c = ord_cmp(ea, eb, err);
        if (oa && ea) ray_release(ea);
        if (ob && eb) ray_release(eb);
    }
    return *err || c ? c : na < nb ? -1 : na > nb;
}

/* One probe against the sorted run x[sel[0..n)] — sel NULL reads x straight,
 * and a row-wise bin passes the positions of one equivalence class.  `right`
 * selects binr: the leftmost item >= y.  The answer indexes the RUN, and its
 * out-of-run signals (-1 below, n above) are the caller's to interpret. */
static int64_t bin_probe(ray_t* x, const int64_t* sel, int64_t n, ray_t* y,
                         int right, int* err) {
    int64_t lo = 0, hi = n - 1, r = right ? n : -1;
    while (lo <= hi && !*err) {
        int64_t mid = lo + (hi - lo) / 2;
        int own;
        ray_t* e = bin_item(x, sel ? sel[mid] : mid, &own);
        int c = ord_cmp(e, y, err);
        if (own && e) ray_release(e);
        if (*err) break;
        if (right ? c >= 0 : c <= 0) { r = mid; if (right) hi = mid - 1; else lo = mid + 1; }
        else { if (right) lo = mid + 1; else hi = mid - 1; }
    }
    return r;
}

/* A simple vector x searched straight off its storage, y an item or a vector of its own type: 1 when the lane
 * serves the pair. */
static int bin_lane(ray_t* x, ray_t* y) {
    if (!ray_is_vec(x) || (y->type != x->type && y->type != -x->type)) return 0;
    switch (x->type) {
    case RAY_BOOL: RAY_BYTE_CASES: case RAY_I16: case RAY_I32: case RAY_I64: case RAY_F32: case RAY_F64:
    RAY_TEMPORAL32_CASES: RAY_TEMPORAL64_CASES: RAY_TEMPORALF_CASES: case RAY_SYM: case RAY_GUID:
        return 1;
    default:
        return 0;
    }
}

/* A lane of floats: its nulls are NaNs. */
static int bin_float_lane(int8_t t) { return q_type_is_float_tag(t) || RAY_IS_TEMPORALF(t); }

/* Table bin and aj share one grouped search (docs/types-architecture.md).  The engine's serves a table whose every
 * column is a simple vector under a probe vector of its own type, one item a probe row (bin_lane), with no null in
 * a leading column (the engine matches no null key, bin_rows matches them), and whose last is no guid, which the
 * engine cannot order.  A column name held twice cannot be asked for by name; a lone column has no classes to find,
 * and a few probe rows stay with the row Find's scan: both cost bin_rows a probe where the engine's search costs a
 * pass over x. */
static int bin_asof_serves(ray_t* x, ray_t* const* pc, int64_t k, int64_t m) {
    int ok = m > FIND_SCAN_NEEDLES && k > 1 && k <= 256;
    for (int64_t j = 0; ok && j < k; j++) {
        ray_t* c = ray_table_get_col_idx(x, j);
        ok = q_table_col_index(x, ray_table_col_name(x, j)) == j && bin_lane(c, pc[j]) && pc[j]->len == m
          && (j < k - 1 ? !((c->attrs | pc[j]->attrs) & RAY_ATTR_HAS_NULLS) : c->type != RAY_GUID);
    }
    return ok;
}

/* `t bin row` — bin.md Tables: the LAST row of x whose leading k-1 values MATCH the probe's and whose last value
 * does not exceed it; `0N` when no row matches the leading columns, or none within them is low enough.  The
 * equivalence classes come from the row Find over the leading columns (one pass for a run of probes); ORDER on the
 * last column stays a binary search over each class's positions, within which bin.md requires that column sorted.
 * This is the general search, for the columns the engine's does not serve (bin_asof_serves). */
static ray_t* bin_rows(ray_t* x, ray_t* y, int right) {
    int64_t k = ray_table_ncols(x), n = q_count(x);
    if (k <= 0 || !y) return q_err(QE_TYPE);
    ray_t** pc = (ray_t**)calloc((size_t)k * 2, sizeof *pc);
    if (!pc) return q_err(QE_TYPE);
    ray_t** dc = pc + k;
    int64_t m;
    int rec;
    int err = probe_cols(x, y, pc, k, &m, &rec);
    if (err) { free(pc); return probe_err(err); }
    err = row_domain(x, dc, pc, k - 1);
    ray_t* last = ray_table_get_col_idx(x, k - 1);
    /* bin keeps the kernel's cell compare: the owner ruled Find's sameness, not bin's (a question on #1124) */
    int asof = !err && bin_asof_serves(x, pc, k, m);
    ray_t* cls = err || asof || k == 1 ? NULL : ray_find_rows_class_fn(dc, pc, k - 1, m, atom_eq);   /* no leading columns: one class */
    ray_t* out = asof ? q_join_asof_rows(x, pc, right) : cls && RAY_IS_ERR(cls) ? cls : ray_vec_new(RAY_I64, m > 0 ? m : 1);
    if (RAY_IS_ERR(out)) {                            /* the kernel's own error, propagated unmodified */
        for (int64_t j = 0; j < 2 * k; j++) if (pc[j]) ray_release(pc[j]);
        free(pc);
        if (cls && cls != out) ray_release(cls);
        return out;
    }
    out->len = m;
    for (int64_t i = 0; asof && i < m; i++) {            /* the engine's miss is -1 */
        int64_t* od = (int64_t*)ray_data(out);
        if (od[i] < 0) { od[i] = NULL_I64; out->attrs |= RAY_ATTR_HAS_NULLS; }
    }
    for (int64_t i = 0; i < m && !err && !asof; i++) {
        ray_t* sel = cls ? ((ray_t**)ray_data(cls))[i] : NULL;                       /* borrowed */
        int64_t cn = sel ? q_count(sel) : n;
        const int64_t* sd = sel ? (const int64_t*)ray_data(sel) : NULL;
        ray_t* pv = q_index_elem_at(pc[k - 1],
                                    q_count(pc[k - 1]) == 1 ? 0 : i);
        if (!pv || RAY_IS_ERR(pv)) err = 1;
        int64_t r = err || cn == 0 ? -1 : bin_probe(last, sd, cn, pv, right, &err);
        int64_t* od = (int64_t*)ray_data(out);
        od[i] = !err && r >= 0 && r < cn ? (sd ? sd[r] : r) : NULL_I64;
        if (od[i] == NULL_I64) out->attrs |= RAY_ATTR_HAS_NULLS;
        if (pv) ray_release(pv);
    }
    for (int64_t j = 0; j < 2 * k; j++) if (pc[j]) ray_release(pc[j]);
    free(pc);
    if (cls) ray_release(cls);
    if (err) { ray_release(out); return q_err(QE_TYPE); }
    return row_answer(out, rec);
}

static int bin_isnan(ray_t* v, int64_t i) {
    if (ray_is_atom(v)) return isnan(v->f64);
    return v->type == RAY_F32 ? isnan(((const float*)ray_data(v))[i]) : isnan(((const double*)ray_data(v))[i]);
}

/* bin = (first index > y) - 1, binr = first index >= y.  Nulls sort first: a float lane's NaN prefix (nn items) is
 * below every number and equal to a NaN probe, while an int lane's null sentinel is already its lane minimum. */
static int64_t bin_lane_probe(ray_t* x, int64_t n, int64_t nn, ray_t* y, int64_t j, int right, int* err) {
    int64_t b;
    if (nn >= 0 && bin_isnan(y, j)) b = right ? 0 : nn;
    else b = ray_sorted_bound(x, nn > 0 ? nn : 0, n, y, j, !right);
    if (b < 0) *err = 1;
    return right ? b : b - 1;
}

static ray_t* bin_lane_search(ray_t* x, ray_t* y, int right) {
    int64_t n = x->len, nn = -1, lo = 0, hi = n;
    int err = 0;
    if (bin_float_lane(x->type)) {
        while (lo < hi) { int64_t mid = lo + (hi - lo) / 2; if (bin_isnan(x, mid)) lo = mid + 1; else hi = mid; }
        nn = lo;
    }
    if (ray_is_atom(y)) {
        int64_t r = bin_lane_probe(x, n, nn, y, 0, right, &err);
        return err ? q_err(QE_TYPE) : ray_i64(r);
    }
    ray_t* out = ray_vec_new(RAY_I64, y->len > 0 ? y->len : 1);
    if (RAY_IS_ERR(out)) return out;
    out->len = y->len;
    int64_t* o = (int64_t*)ray_data(out);
    if (y->len >= 1024) {
        int batch = ray_sorted_bounds_vec(x, y, nn > 0 ? nn : 0, !right, o);
        if (batch > 0) return out;
        if (batch < 0) { ray_release(out); return q_err(QE_STOP); }
    }
    for (int64_t j = 0; j < y->len && !err; j++) {
        if ((j & 0xFFFFF) == 0 && ray_interrupted()) { ray_release(out); return q_err(QE_STOP); }
        o[j] = bin_lane_probe(x, n, nn, y, j, right, &err);
    }
    if (err) { ray_release(out); return q_err(QE_TYPE); }
    return out;
}

/* Every probe of y against the sorted run x[sel[0..n)] (sel NULL: x itself): one probe when y is an atom or an item
 * of x, else one per item of y. */
static ray_t* bin_each(ray_t* x, const int64_t* sel, int64_t n, ray_t* y, int right) {
    int err = 0;
    if (ray_is_atom(y) || q_index_is_nested(y) != q_index_is_nested(x)) {
        int64_t r = bin_probe(x, sel, n, y, right, &err);
        return err ? q_err(QE_TYPE) : ray_i64(r);
    }
    int64_t ny = q_count(y);
    ray_t* out = ray_vec_new(RAY_I64, ny > 0 ? ny : 1);
    if (RAY_IS_ERR(out)) return out;
    out->len = ny;
    int64_t* o = (int64_t*)ray_data(out);
    for (int64_t j = 0; j < ny && !err; j++) {
        int own;
        ray_t* e = bin_item(y, j, &own);
        if (!e || RAY_IS_ERR(e)) err = 1;
        else o[j] = bin_probe(x, sel, n, e, right, &err);
        if (own && e) ray_release(e);
    }
    if (err) { ray_release(out); return q_err(QE_TYPE); }
    return out;
}

/* An enumerated x searched for the atom y through its domain's value list vals: item i is vals[position i], read as
 * the search goes, so the probe costs log n reads, not a resolved copy of x. */
static ray_t* bin_enum(ray_t* x, ray_t* vals, ray_t* y, int right) {
    ray_t* yv = q_enum_is(y) ? q_enum_val_image(y) : (ray_retain(y), y);
    if (!yv || RAY_IS_ERR(yv)) return yv ? yv : q_err(QE_OOM);
    ray_t* pos = q_enum_positions_view(x);
    ray_t* r = !pos || RAY_IS_ERR(pos) ? (pos ? pos : q_err(QE_OOM))
             : bin_each(vals, (const int64_t*)ray_data(pos), q_count(x), yv, right);
    if (pos && r != pos) ray_release(pos);
    ray_release(yv);
    return r;
}

static ray_t* bin_search(ray_t* x, ray_t* y, int right) {
    if (!x || !y) return q_err(QE_TYPE);
    /* An ordered search reads values (q_enum_meet).  One probe reads x through its domain, a boxed item per step; a
     * vector of probes resolves x once for the typed lane's batch search, which a boxed read per step cannot match. */
    if (q_enum_is(x) || q_enum_is(y)) {
        ray_t* vals = NULL;
        if (x->type == RAY_ENUM && ray_is_atom(y)) (void)q_enum_domain_kind(q_enum_domain(x), &vals);   /* borrowed */
        if (vals) return bin_enum(x, vals, y, right);
        ray_t* m[2];
        ray_t* r = q_enum_meet(x, y, 1, m);
        if (r) return r;
        r = bin_search(m[0], m[1], right);
        ray_release(m[0]);
        ray_release(m[1]);
        return r;
    }
    if (q_type_is_table(x)) return bin_rows(x, y, right);
    /* keyed domain (bin.md "y needs to contain all value columns, and it is
     * the keys that are returned"): the same dict law as below, over rows. */
    if (q_type_is_keyed(x)) {
        ray_t* i = bin_rows(ray_dict_vals(x), y, right);
        if (!i || RAY_IS_ERR(i)) return i;
        return keys_at(ray_dict_keys(x), i);
    }
    /* dict domain (bin.md "x is a dictionary with its values sorted"):
     * keys[vals bin y] — the -1 miss reads back as the key null. */
    if (q_type_is_plain_dict(x)) {
        ray_t* keys = ray_dict_keys(x);              /* borrowed */
        if (!keys) return q_err(QE_TYPE);
        int vo = 0;
        ray_t* vv = q_table_dict_vals(x, &vo);
        if (!vv) return q_err(QE_TYPE);
        ray_t* i = bin_search(vv, y, right);
        if (vo) ray_release(vv);
        if (!i || RAY_IS_ERR(i)) return i;
        return keys_at(keys, i);
    }
    if (!ray_is_vec(x) && x->type != RAY_LIST) return q_err(QE_TYPE);
    /* one lane: the int side widens to long, except an int x under one long probe, which ord_cmp orders in log n */
    if (q_type_widens(x->type, y->type) && (x->type == RAY_I64 || !ray_is_atom(y))) {
        ray_t* wx = q_dollar_cast(RAY_I64, x);
        ray_t* wy = q_dollar_cast(RAY_I64, y);
        ray_t* r = RAY_IS_ERR(wx) ? wx : RAY_IS_ERR(wy) ? wy : bin_search(wx, wy, right);
        if (r != wx) ray_release(wx);
        if (r != wy) ray_release(wy);
        return r;
    }
    if (bin_lane(x, y)) return bin_lane_search(x, y, right);
    return bin_each(x, NULL, q_count(x), y, right);
}

ray_t* q_bin_wrap(ray_t* x, ray_t* y)  { return bin_search(x, y, 0); }
ray_t* q_binr_wrap(ray_t* x, ray_t* y) { return bin_search(x, y, 1); }
