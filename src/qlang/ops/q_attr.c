// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* ops/q_attr.c — column attributes (`` `s#`u#`g#`p# ``): the q surface over the
 * engine's built accelerator-index family (.attr.*).
 *
 * Consumers: the `attr` verb, q_fmt's display prefix, `#`'s set-attribute arm
 * (ops/q_takedrop.c), q.q's asc/xasc via `.Q.c.sorted`/`.Q.c.parted`, the three
 * append verbs via q_table.c, indexed assignment via q_index.c, and the wire decoder via q_attr_stamp_byte.
 * The lifecycle rule (ARCHITECTURE.md 2026-09-16): a u/g/p letter exists only
 * with its index on the same block — attr_build mints one, and a kx p# column file's
 * waits for its own (q_attr_parted_pending); `s` needs no index, so a caller may vouch for it.
 * The carrier is the list, typed or general (kdbx ref/set-attribute.md:36,68); `p` alone is simple-only (:17).
 * Design: git show ed7a27283:docs/attributes-status.md. */
#define _POSIX_C_SOURCE 200809L
#include "qlang/q_count.h"
#include "qlang/q_registry_internal.h" /* the split's shared surface — brings qlang/q_registry.h + qlang/q_ops.h */
#include "qlang/base/q_err.h"
#include "qlang/eval/q_eval.h"  /* q_eval_apply_value — the retention scan composes on `<=` */
#include "qlang/ops/q_table.h"   /* q_attr_index_keys — declared beside its group/distinct callers */
#include "qlang/ops/q_index.h"   /* q_index_at — an enum or general-list index's keys gathered as items */
#include "qlang/q_prim.h"        /* q_match_exact — a general list's items under Find's sameness; q_enum_* */
#include "ops/idxop.h"     /* .attr.* engine calls: ray_attr_*, RAY_IDX_*, RAY_MARK_* */
#include "mem/heap.h"      /* RAY_ATTR_HAS_NULLS / RAY_ATTR_SORTED, ray_cow */
#include "table/sym.h"     /* ray_sym_intern_runtime, ray_read_sym */
#include "table/dict.h"    /* ray_dict_slots — a By result's key slot */
#include "vec/vec.h"       /* ray_gather_by_idx — the distinct keys of a non-sym index */
#include <stdlib.h>        /* malloc, free — the adopted parts */
#include <string.h>        /* strcmp — the error remap; strchr — the letter set */

/* Read a vector's attribute as kdb's SINGLE letter: 's'/'u'/'g'/'p', or 0 for
 * none.  Reads the block markers/kind DIRECTLY rather than delegating to the
 * engine's `.attr.get` (ray_attr_get_fn is now rayfall-native and would mislabel
 * q's hash-backed `u#`/`p#` — which carry RAY_IDX_HASH + a marker — as `g`).
 * The kdb u#/p# policy is composed in q (attr_build): the marker bit is the
 * attribute identity, winning over the hash kind; a bare hash is `g`, a native
 * RAY_IDX_PART directory is `p`, and the attrs sorted bit is `s`.  Borrows v;
 * never releases it. */
char q_attr_letter(ray_t* v) {
    if (!v || RAY_IS_ERR(v)) return 0;
    if (v->type == RAY_ENUM && !ray_index_has(v)) return q_enum_attr(v);   /* `s` rides the domain slot */
    if (v->type == RAY_TABLE || v->type == RAY_DICT)      /* `s#t/`s#kt key table (set-attribute.md:35-37) */
        return (v->attrs & RAY_ATTR_SORTED) ? 's' : 0;
    if (!ray_is_vec(v) && v->type != RAY_ENUM && v->type != RAY_LIST) return 0;
    if (ray_index_has(v)) {
        ray_index_t* ix = ray_index_payload(v->index);
        if (ix->markers & RAY_MARK_UNIQUE) return 'u';
        if (ix->markers & RAY_MARK_PARTED) return 'p';
        if (ix->markers & RAY_MARK_GROUPED) return 'g';
        if (ix->kind == RAY_IDX_HASH) return 'g';
        if (ix->kind == RAY_IDX_PART) return 'p';
    }
    return (v->attrs & RAY_ATTR_SORTED) ? 's' : 0;
}

/* q `attr x` — the column attribute as a symbol atom (`` ` ``/`s`/`u`/`g`/`p`).
 * Atoms and unattributed vectors return the empty symbol.  Borrows x.
 * Exported (q_registry.h) so the `-2!` internal-fn alias single-homes here. */
ray_t* q_attr_wrap(ray_t* x) {
    char c = q_attr_letter(x);
    char s1[1]; s1[0] = c;
    int64_t id = ray_sym_intern_runtime(c ? s1 : "", c ? 1 : 0);
    return ray_sym(id);
}

/* PRODUCER `s#` (asc/xasc): no verify, no numeric gate — the caller just built
 * the order, and the gate would drop symbol sorts (asc.md:18-28, 189).  Borrows x. */
ray_t* q_attr_stamp_sorted(ray_t* x) {
    if (!x || RAY_IS_ERR(x)) return x ? (ray_retain(x), x) : q_err(QE_TYPE);
    ray_retain(x);
    if ((ray_is_vec(x) || x->type == RAY_LIST) &&
        !(x->attrs & (RAY_ATTR_SLICE | RAY_ATTR_ARENA)))
        x->attrs |= RAY_ATTR_SORTED;   /* IN PLACE — asc.md:31-33: an already-ordered
                                        * argument (identity grade) is marked itself */
    return x;
}

/* True iff r[from..from+n) is non-descending.  Composes `<=`/`min`/truthiness
 * over two zero-copy slice VIEWS, so it owns no type knowledge (symbols included); `<=` is item-wise on a general
 * list, whose items the order home compares whole. */
static bool non_descending(ray_t* r, int64_t from, int64_t n) {
    int64_t m = n - 1;
    if (m < 1) return true;
    if (r->type == RAY_LIST) return q_sort_non_descending(r, from, n);
    ray_t* a = ray_vec_slice(r, from, m);
    ray_t* b = ray_vec_slice(r, from + 1, m);
    ray_t* le = NULL;
    if (a && !RAY_IS_ERR(a) && b && !RAY_IS_ERR(b)) {
        ray_t* f = q_registry_lookup_name("<=", 2, Q_DYADIC);      /* borrowed */
        ray_t* av[2] = { a, b };
        le = f ? q_eval_apply_value(f, av, 2) : NULL;
    }
    if (a && !RAY_IS_ERR(a)) ray_release(a);
    if (b && !RAY_IS_ERR(b)) ray_release(b);
    if (!le || RAY_IS_ERR(le)) { if (le) ray_release(le); return false; }
    ray_t* g = q_registry_lookup_name("min", 3, Q_MONADIC);        /* borrowed */
    ray_t* all = g ? q_eval_apply_value(g, &le, 1) : NULL;
    ray_release(le);
    if (!all) return false;
    ray_t* err = NULL;
    int ok = q_eval_apply_truthy(all, &err);                       /* consumes all */
    if (err) { ray_release(err); return false; }
    return ok != 0;
}

/* The vouched `s` stamp (the wire 127 tag, the disk byte 1): sortedness needs no
 * index, so the caller's word is enough.  Any other letter is DROPPED here — a
 * u/g/p letter comes with an index.  Owned exclusive v. */
ray_t* q_attr_stamp_trusted(ray_t* v, char letter) {
    if (!v || RAY_IS_ERR(v) || letter != 's') return v;
    if (v->type == RAY_ENUM) {
        if (v->rc == 1) (void)q_enum_attr_set(v, letter);
        return v;
    }
    /* the carrier set MIRRORS q_attr_letter's sorted arm, or a stamp and a read disagree */
    if ((ray_is_vec(v) || v->type == RAY_LIST || v->type == RAY_TABLE || v->type == RAY_DICT) &&
        !(v->attrs & (RAY_ATTR_SLICE | RAY_ATTR_ARENA)) && v->rc == 1)
        v->attrs |= RAY_ATTR_SORTED;
    return v;
}

/* kdb spells an attribute as a BYTE — the same 0-4 on the wire (kb/serialization.md:39) and on disk —
 * which COLLIDES with rayforce's attrs bits, so both directions translate through the letter above
 * rather than copying the bitfield. */
static const char attr_byte_letters[5] = { 0, 's', 'u', 'p', 'g' };

uint8_t q_attr_byte(ray_t* v) {
    char c = q_attr_letter(v);
    for (uint8_t b = 1; b < 5; b++)
        if (attr_byte_letters[b] == c) return b;
    return 0;
}

static ray_t* attr_rebuild(ray_t* v, char letter, bool trusted);

ray_t* q_attr_stamp_byte(ray_t* v, uint8_t byte) {
    if (!v || RAY_IS_ERR(v) || byte < 1 || byte > 4) return v;
    return attr_rebuild(v, attr_byte_letters[byte], false);
}

/* THE disk door: a read trusts the attribute byte, as kdb does — the image is in memory, so u/p/g take their index
 * here, without the verifying scan the wire's letter gets. */
ray_t* q_attr_stamp_disk(ray_t* v, uint8_t byte) {
    if (!v || RAY_IS_ERR(v) || byte < 1 || byte > 4) return v;
    return attr_rebuild(v, attr_byte_letters[byte], true);
}

/* Remap the engine's set-attribute failure codes to kdb's error text.  The
 * verification failures use "domain"; an index kind the type cannot carry uses
 * "nyi"; type guards use "type".  kdb signals: `'s-fail` (sorted not ascending), `'u-fail`
 * (unique not distinct OR parted not contiguous — SHARED), `'type` (wrong type
 * / non-numeric).  There is deliberately NO `p-fail` (ref set-attribute.md).
 * Consumes err, returns a fresh error; passes oom/unexpected codes through. */
static ray_t* attr_remap_err(ray_t* err, char letter) {
    const char* code = ray_err_code(err);
    q_err_e sig = QE__COUNT;
    if (code) {
        if (strcmp(code, "domain") == 0)
            sig = (letter == 's') ? QE_SFAIL
                : (letter == 'u' || letter == 'p') ? QE_UFAIL
                : QE_TYPE;
        else if (strcmp(code, "nyi") == 0 || strcmp(code, "type") == 0)
            sig = QE_TYPE;
    }
    if (sig == QE__COUNT) return err;                /* oom / unexpected */
    ray_error_free(err);
    return q_err(sig);
}

/* kdb `u#`: a null is a value, so a column with TWO OR MORE nulls is not unique
 * (`` `u#0N 0N `` -> `'u-fail`).  The neutral engine ray_attr_verify_distinct is
 * rayfall-native and only checks NON-null distinctness (it skips nulls); this
 * q-side pass adds the kdb null policy so the engine stays untouched.  A single
 * null is fine.  Only scans when the column actually carries nulls. */
static bool attr_no_dup_nulls(ray_t* v) {
    if (!(v->attrs & RAY_ATTR_HAS_NULLS)) return true;
    int64_t nulls = 0, n = q_count(v);
    for (int64_t i = 0; i < n; i++)
        if (ray_vec_is_null(v, i) && ++nulls > 1) return false;
    return true;
}

/* A copying writer's block for the law: a clone, so the source keeps its own while the result's is extended.
 * NULL when no extension could keep the letter (not u/g). */
ray_t* q_attr_index_clone(ray_t* x) {
    char l = q_attr_letter(x);
    if ((l != 'u' && l != 'g') || !ray_index_has(x)) return NULL;
    ray_t* c = ray_index_clone(x->index);
    if (c && RAY_IS_ERR(c)) { ray_error_free(c); return NULL; }
    return c;
}

/* A kdb u# holds at most ONE null (attr_no_dup_nulls); the hash skips nulls, so a null among the new rows is judged
 * here: the letter survives iff the whole vector still holds at most one. */
static bool u_nulls_ok(ray_t* r, int64_t nx) {
    if (r->type == RAY_LIST) return true;             /* a general list's null is an item like any other */
    for (int64_t i = nx, n = q_count(r); i < n; i++)
        if (ray_vec_is_null(r, i)) return attr_no_dup_nulls(r);
    return true;
}

/* THE append-retention law (set-attribute.md:31-32, :94; the lifecycle rule in docs/attributes-architecture.md): s kept iff the
 * tail from x's LAST item is non-descending; u/g kept iff the index EXTENDS over the new rows (a u repeat drops
 * the letter, no error); p dropped.  Stated over x's letter, length and DETACHED block (idx, owned, consumed —
 * NULL when nothing could be kept), not x itself, so an append that grew x IN PLACE applies it too (x's own
 * letter is stale by then, its length the result's).  r CONSUMED (rc==1 fresh); slices/arena refused. */
ray_t* q_attr_append_keep(char lx, int64_t nx, ray_t* idx, ray_t* r) {
    bool vec = r && !RAY_IS_ERR(r) && (ray_is_vec(r) || r->type == RAY_LIST) && !q_attr_letter(r) &&
               !(r->attrs & (RAY_ATTR_SLICE | RAY_ATTR_ARENA))
            && nx <= q_count(r);
    if (lx == 'u' || lx == 'g') {
        if (idx && vec && (lx == 'g' || u_nulls_ok(r, nx)) && ray_index_extend(idx, r, nx) == 1) {
            ray_t* e = ray_index_attach_built(&r, idx);
            if (e && !RAY_IS_ERR(e)) return e;
            if (e) ray_error_free(e);
        }
        if (idx) ray_release(idx);
        return r;
    }
    if (idx) ray_release(idx);
    if (lx != 's' || !vec) return r;
    if (!non_descending(r, nx > 0 ? nx - 1 : 0, q_count(r) - (nx > 0 ? nx - 1 : 0))) return r;
    r = ray_cow(r);                 /* rc==1 here (fresh append result): in place */
    if (r && !RAY_IS_ERR(r)) r->attrs |= RAY_ATTR_SORTED;
    return r;
}

/* Where a u/g/p letter is minted with its index: verify the layout (u distinct with
 * kdb's null policy, p contiguous, g nothing), build the index on the block,
 * set the identity marker.  A SYMBOL vector is already id-coded, so its index
 * is the direct-addressed CODES kind (its build is the verify; the domain
 * pointer stays in place beside it). Sparse resident integer partitions
 * can use a run directory. The remaining numeric vectors and enum
 * positions use the hash with the builder's canonical key.  A general list takes the ITEMS kind for u and g: its
 * items keyed by the rows hash under Find's sameness.
 * `trusted` is the disk door's: the layout is the writer's word and the scan is skipped (a symbol vector's build
 * still refuses what it cannot hold).  The engine attach contract: *vp is
 * the caller's owned live vector, cow'd when shared; NULL on success, else an
 * owned RAW engine error with *vp untouched (the `#` door remaps it). */
static ray_t* attr_build(ray_t** vp, char letter, bool trusted) {
    ray_t* v = *vp;
    uint8_t mark = letter == 'u' ? RAY_MARK_UNIQUE : letter == 'p' ? RAY_MARK_PARTED : RAY_MARK_GROUPED;
    if (ray_is_vec(v) && v->type == RAY_SYM) {
        ray_t* e = ray_index_attach_codes(vp, letter == 'u' ? RAY_CODES_UNIQUE
                                            : letter == 'p' ? RAY_CODES_PARTED : RAY_CODES_GROUPED);
        if (RAY_IS_ERR(e)) return e;
        ray_index_payload((*vp)->index)->markers |= mark;
        return NULL;
    }
    if (v->type == RAY_LIST && letter != 'p') {
        ray_t* e = ray_index_attach_items(vp, letter == 'g', letter == 'u' && !trusted, q_match_exact);
        if (RAY_IS_ERR(e)) return e;
        ray_index_payload((*vp)->index)->markers |= mark;
        return NULL;
    }
    if ((!ray_is_vec(v) && v->type != RAY_ENUM) || !ray_attr_keyable(v->type)) return q_err(QE_TYPE);
    if (letter == 'p' && !trusted) {
        ray_t* part = ray_index_try_part_runs(vp);
        if (part) return RAY_IS_ERR(part) ? part : NULL;
    }
    bool ok = trusted || (letter == 'u' ? attr_no_dup_nulls(v)
                        : letter == 'p' ? ray_attr_verify_contiguous(v) : true);
    if (!ok) return q_err(QE_DOMAIN);
    ray_t* e = letter == 'u' ? ray_index_attach_hash_unique(vp, !trusted) : ray_index_attach_hash(vp);
    if (RAY_IS_ERR(e)) return e;
    if (letter != 'g') ray_index_payload((*vp)->index)->markers |= mark;   /* the attach's own block: no clone */
    return NULL;
}

/* The decode / producer door onto attr_build: IPC and `-9!` hand a letter with
 * no index, asc and `s#t` hand a column they just ordered.  A letter the
 * carrier cannot hold, or (untrusted) the data contradicts, is DROPPED, never an
 * error; a resource failure is the caller's.  Owned v
 * in, owned out (consumed on that error). */
static ray_t* attr_rebuild(ray_t* v, char letter, bool trusted) {
    if (!v || RAY_IS_ERR(v) || !letter) return v;
    if (letter == 's') return q_attr_stamp_trusted(v, 's');
    ray_t* e = attr_build(&v, letter, trusted);
    if (!e) return v;
    const char* code = ray_err_code(e);
    if (code && (strcmp(code, "type") == 0 || strcmp(code, "domain") == 0)) { ray_error_free(e); return v; }
    ray_release(v);
    return e;
}

ray_t* q_attr_rebuild(ray_t* v, char letter) { return attr_rebuild(v, letter, false); }

/* THE indexed-assignment law (docs/attributes-architecture.md § Rules; kdbx learn/q4m/8_Tables.md:1658): `g` follows
 * the write row by row, `u` and `p` drop (`s` is the store's own, Dsgruf).  x is the exclusive vector about to take
 * a write at row, its index still on: answers x's letter, with *held the detached `g` block, row unlinked (NULL
 * when it could not follow). */
char q_attr_write_hold(ray_t* x, int64_t row, ray_t** held) {
    *held = NULL;
    if (!ray_index_has(x)) return 0;
    char l = q_attr_letter(x);
    ray_t* b = x->index;
    ray_retain(b);
    ray_index_drop(&x);
    if (l == 'g' && b->rc > 1) {                     /* a copy's block is still its source's */
        ray_t* c = ray_index_clone(b);
        ray_release(b);
        b = c && !RAY_IS_ERR(c) ? c : NULL;
        if (c && RAY_IS_ERR(c)) ray_error_free(c);
    }
    if (b && (l != 'g' || ray_index_unlink(b, x, row) != 1)) { ray_release(b); b = NULL; }
    *held = b;
    return l;
}

/* x's `g` built whole after a write its index did not follow; a build that cannot be made (out of memory) drops
 * the letter.  x owned in and out, never released. */
ray_t* q_attr_regroup(ray_t* x) {
    ray_t* e = x && !RAY_IS_ERR(x) ? attr_build(&x, 'g', false) : NULL;
    if (e) ray_error_free(e);
    return x;
}

/* The written row back into the held block, attached again; a `g` whose block was lost is regrouped.  x owned in
 * and out, never released. */
ray_t* q_attr_write_keep(char l, ray_t* held, ray_t* x, int64_t row) {
    if (l == 'g' && held && x && !RAY_IS_ERR(x) && ray_index_link(held, x, row) == 1) {
        ray_t* e = ray_index_attach_built(&x, held);
        if (e && !RAY_IS_ERR(e)) return e;
        if (e) ray_error_free(e);
    }
    if (held) ray_release(held);
    return l == 'g' ? q_attr_regroup(x) : x;
}

/* A kx `p#` column file's letter before its index: the PARTED marker on an empty block, in place (a mapped column
 * stays on its map), so `attr` answers from the header byte and nothing is read.  A type no index holds, or whose
 * trailer q_attr_parted_adopt cannot key (wider than 8 bytes: a guid, Dvjtkh), passes through unlettered.  Owned v
 * in and out. */
ray_t* q_attr_parted_pending(ray_t* v) {
    if (!v || RAY_IS_ERR(v) || (!ray_is_vec(v) && v->type != RAY_ENUM) || !ray_attr_keyable(v->type) ||
        (v->type != RAY_ENUM && ray_type_sizes[(uint8_t)v->type] > 8)) return v;
    return ray_attr_mark_attach(v, RAY_MARK_PARTED);
}

/* THE trusted sibling of attr_build: v's pending block (q_attr_parted_pending) filled from kx's own index — the n
 * distinct values (width w, first-occurrence order) and the n+1 group starts the file carries after the data.
 * The column is never read. A 32-bit position widens as the reader widens the column. The starts begin at 0,
 * ascend strictly and end on the row count. The directory builder rejects repeated keys. A trailer failure drops the letter
 * and the column scans. */
void q_attr_parted_adopt(ray_t* v, const uint8_t* vals, int w, int64_t n, const uint8_t* starts) {
    if (!ray_index_has(v)) return;
    ray_index_t* ix = ray_index_payload(v->index);
    if (ix->kind != RAY_IDX_NONE || !(ix->markers & RAY_MARK_PARTED)) return;
    int8_t kt = v->type == RAY_ENUM ? RAY_I64 : v->type;
    int kw = (int)ray_type_sizes[(uint8_t)kt];
    int64_t rows = q_count(v), at = 0;
    ray_part_run_t* parts = (ray_part_run_t*)malloc((size_t)(n > 0 ? n : 1) * sizeof *parts);
    bool ok = parts && n >= 0 && (w == 1 || w == 2 || w == 4 || w == 8) && w <= kw;
    for (int64_t i = 0; ok && i <= n; i++) {
        int64_t s;
        memcpy(&s, starts + 8 * i, 8);
        ok = i == 0 ? s == 0 : s > at;
        if (i > 0) parts[i - 1].len = s - at;
        if (i < n) {
            int64_t k = 0;
            memcpy(&k, vals + (size_t)i * (size_t)w, (size_t)w);
            parts[i].key = w == 1 ? k : w == 2 ? (int16_t)k : w == 4 ? (int32_t)k : k;
            if (w == 4 && kw == 8 && parts[i].key == NULL_I32) parts[i].key = NULL_I64;
            parts[i].start = s;
        }
        at = s;
    }
    if (!ok || at != rows || !ray_index_part_fill(v, parts, n))
        ix->markers &= (uint8_t)~RAY_MARK_PARTED;
    free(parts);
}

/* `s#` on a TABLE: verify the FIRST column, stamp parted on it (sortedness
 * implies contiguity; set-attribute.md:65-73) and mark the table.  Borrows y. */
static ray_t* attr_set_table_s(ray_t* y) {
    int64_t nc = ray_table_ncols(y);
    ray_t* out = ray_table_new(nc > 0 ? nc : 1);
    if (!out || RAY_IS_ERR(out)) return out ? out : q_err(QE_OOM);
    for (int64_t c = 0; c < nc; c++) {
        ray_t* col = ray_table_get_col_idx(y, c);           /* borrowed */
        if (!col) { ray_release(out); return q_err(QE_TYPE); }
        if (c == 0) {
            if (!non_descending(col, 0, q_count(col))) { ray_release(out); return q_err(QE_SFAIL); }
            ray_retain(col);
            ray_t* pc = ray_cow(col);                        /* copy-on-shared (:29) */
            if (!pc || RAY_IS_ERR(pc)) { ray_release(out); return pc ? pc : q_err(QE_OOM); }
            pc = q_attr_rebuild(pc, 'p');
            if (!pc || RAY_IS_ERR(pc)) { ray_release(out); return pc ? pc : q_err(QE_OOM); }
            out = ray_table_add_col(out, ray_table_col_name(y, c), pc);
            ray_release(pc);
        } else {
            out = ray_table_add_col(out, ray_table_col_name(y, c), col);
        }
        if (!out || RAY_IS_ERR(out)) return out ? out : q_err(QE_OOM);
    }
    out->attrs |= RAY_ATTR_SORTED;
    return out;
}

static ray_t* attr_sorted(ray_t* y);

/* The key of dict y as `s#` leaves it: a key list through the list's own `s#`, a key table marked with its first
 * column — sorted, not parted: q 5 writes it 0b 01 (community/wire/attributes.qcmd, Dcdmxr).  The key itself where
 * `s#` marks in place, a copy where it copies.  Owned, or the error. */
static ray_t* attr_sorted_key(ray_t* y) {
    ray_t* k = ray_dict_keys(y);                             /* borrowed */
    ray_t* c0 = k && k->type == RAY_TABLE ? ray_table_get_col_idx(k, 0) : k;
    ray_t* s0 = c0 ? attr_sorted(c0) : q_err(QE_TYPE);
    if (RAY_IS_ERR(s0) || c0 == k) return s0;
    ray_retain(k);
    ray_t* nk = s0 == c0 ? k : ray_cow(k);
    if (nk && !RAY_IS_ERR(nk)) {
        if (s0 != c0) ray_table_set_col_idx(nk, 0, s0);
        nk->attrs |= RAY_ATTR_SORTED;
    }
    ray_release(s0);
    return nk ? nk : q_err(QE_OOM);
}

/* `s#` on a dictionary or keyed table "sets the sorted attribute for the key but copies the outer object"
 * (set-attribute.md:63): the key's half alone, which is all a select-by or exec-by result carries.  Borrows y,
 * whose header the caller owns; NULL, or the owned error. */
ray_t* q_attr_sort_key(ray_t* y) {
    ray_t* nk = attr_sorted_key(y);
    if (RAY_IS_ERR(nk)) return nk;
    ray_t** slots = ray_dict_slots(y);
    ray_release(slots[0]);
    slots[0] = nk;
    return NULL;
}

/* The copying half: the RESULT is the step function, the argument's own dict stays unmarked. */
static ray_t* attr_set_dict_s(ray_t* y) {
    ray_t* nk = attr_sorted_key(y);
    if (RAY_IS_ERR(nk)) return nk;
    ray_t* vals = ray_dict_vals(y);
    ray_retain(vals);
    ray_t* d = ray_dict_new(nk, vals);                       /* consumes both */
    if (d && !RAY_IS_ERR(d)) d->attrs |= RAY_ATTR_SORTED;
    return d;
}

/* `` `# `` on a container: the undo of the arms above; values are left as data. */
static ray_t* attr_clear_container(ray_t* y) {
    if (y->type == RAY_TABLE) {
        int64_t nc = ray_table_ncols(y);
        ray_t* out = ray_table_new(nc > 0 ? nc : 1);
        if (!out || RAY_IS_ERR(out)) return out ? out : q_err(QE_OOM);
        for (int64_t c = 0; c < nc; c++) {
            ray_t* dc = ray_attr_drop_fn(ray_table_get_col_idx(y, c));   /* owned */
            if (!dc || RAY_IS_ERR(dc)) { ray_release(out); return dc ? dc : q_err(QE_OOM); }
            out = ray_table_add_col(out, ray_table_col_name(y, c), dc);
            ray_release(dc);
            if (!out || RAY_IS_ERR(out)) return out ? out : q_err(QE_OOM);
        }
        return out;
    }
    ray_t* k = ray_dict_keys(y);
    ray_t* nk = k && k->type == RAY_TABLE ? attr_clear_container(k)
              : k && (ray_is_vec(k) || k->type == RAY_LIST) ? ray_attr_drop_fn(k)
              : NULL;
    if (!nk || RAY_IS_ERR(nk)) return nk ? nk : q_err(QE_TYPE);
    ray_t* vals = ray_dict_vals(y);
    ray_retain(vals);
    return ray_dict_new(nk, vals);                           /* consumes both */
}

/* u/g/p on a 20h vector index its positions, the domain id staying beside the index; `s#` is the VALUES' own
 * `s#` (n, the letter's symbol, asks it), since positions need not ascend where the symbols do.  `#` clears. */
static ray_t* attr_set_enum(ray_t* n, char letter, ray_t* y) {
    if (letter == 's') {
        ray_t* v = q_enum_val_image(y);
        ray_t* sv = v && !RAY_IS_ERR(v) ? q_attr_set_dispatch(n, v) : v;
        if (v && !RAY_IS_ERR(v)) ray_release(v);     /* sv may be v itself, marked where it stands and retained */
        if (!sv || RAY_IS_ERR(sv)) return sv ? sv : q_err(QE_OOM);
        ray_release(sv);
    }
    ray_t* w;
    if (y->attrs & RAY_ATTR_SLICE) {                         /* a column VIEW: materialize */
        ray_t* pos = q_enum_positions(y);
        if (!pos || RAY_IS_ERR(pos)) return pos ? pos : q_err(QE_OOM);
        w = q_enum_stamp(pos, q_enum_domain(y));             /* consumes pos */
    } else {
        ray_retain(y);
        w = ray_cow(y);                                      /* always copies (:29) */
    }
    if (!w || RAY_IS_ERR(w)) return w ? w : q_err(QE_OOM);
    if (ray_index_has(w)) ray_index_drop(&w);
    (void)q_enum_attr_set(w, letter == 's' ? 's' : 0);
    ray_t* e = letter && letter != 's' ? attr_build(&w, letter, false) : NULL;
    if (e) { ray_release(w); return attr_remap_err(e, letter); }
    return w;
}

/* Setting or unsetting `s` on a list "will not cause a copy to be made, and hence will affect the original list
 * in-place" (set-attribute.md:52) — except a list that must first lose its index, a view, and a file's mapped
 * column, whose letter is the file's word. */
static bool attr_copies(ray_t* y) {
    return ray_index_has(y) || y->mmod || (y->attrs & (RAY_ATTR_SLICE | RAY_ATTR_ARENA));
}

/* `` `#y `` on a list.  Borrows y. */
static ray_t* attr_clear(ray_t* y) {
    if (attr_copies(y)) return ray_attr_drop_fn(y);
    ray_retain(y);
    y->attrs &= (uint8_t)~RAY_ATTR_SORTED;
    return y;
}

/* `` `s#y `` on a list: the engine's verify orders a numeric or guid lane exactly; symbols order by string and a
 * general list by q's total order, which the composition and the order home read.  Borrows y. */
static ray_t* attr_sorted(ray_t* y) {
    if (y->type == RAY_ENUM) return q_attr_set_letter('s', y);
    int composed = y->type == RAY_SYM || y->type == RAY_LIST;
    if (!composed && !(ray_is_vec(y) && ray_attr_keyable(y->type))) return q_err(QE_TYPE);
    if (!(composed ? non_descending(y, 0, q_count(y)) : ray_attr_verify_ascending(y))) return q_err(QE_SFAIL);
    if (!attr_copies(y)) return q_attr_stamp_sorted(y);
    ray_t* w = ray_cow(ray_attr_drop_fn(y));
    if (!w || RAY_IS_ERR(w)) return w ? w : q_err(QE_OOM);
    w->attrs |= RAY_ATTR_SORTED;
    return w;
}

/* `x # y` is the set-attribute form when x is a symbol atom and y is a list (typed, general or enumerated), a
 * table or a dict.  Containers otherwise keep take's column meaning. */
bool q_attr_set_admits(ray_t* x, ray_t* y) {
    return x && x->type == -RAY_SYM && y &&
        (ray_is_vec(y) || y->type == RAY_ENUM || y->type == RAY_TABLE || y->type == RAY_DICT || y->type == RAY_LIST);
}

/* q `sym # vec` — set / clear a column attribute.  sym is a symbol ATOM: the
 * empty symbol clears (`.attr.drop`), `s`/`u`/`g`/`p` set the matching
 * attribute, any other letter is `'type` (the 5-symbol allow-list IS the guard —
 * a non-attribute symbol against a flat vector has no take meaning).  `s` is
 * verified and marked here; `u`/`g`/`p` are built in q (attr_build) so the kdb
 * accelerator policy stays out of the engine.  Borrows both args. */
ray_t* q_attr_set_dispatch(ray_t* n, ray_t* vec) {
    char letter = '?';                               /* unknown -> 'type */
    ray_t* s = ray_sym_str(n->i64);                  /* owned -RAY_STR */
    if (s) {
        size_t len = ray_str_len(s);
        if (len == 0) letter = 0;                    /* `#x -> clear */
        else if (len == 1) letter = ray_str_ptr(s)[0];
        ray_release(s);
    }
    if (vec && (vec->type == RAY_TABLE || vec->type == RAY_DICT)) {
        if (letter == 0)   return attr_clear_container(vec);
        if (letter == 's') return vec->type == RAY_TABLE ? attr_set_table_s(vec) : attr_set_dict_s(vec);
        return q_err(QE_TYPE);
    }
    if (vec && vec->type == RAY_ENUM)
        return letter && !strchr("supg", letter) ? q_err(QE_TYPE) : attr_set_enum(n, letter, vec);
    /* the empty general list holds no item to contradict a letter: `p`, which no general list carries, drops */
    if (letter == 'p' && vec && vec->type == RAY_LIST && q_count(vec) == 0) return ray_attr_drop_fn(vec);
    switch (letter) {
    case 0:   return attr_clear(vec);
    case 's': return attr_sorted(vec);
    case 'u': case 'p': case 'g': {
        ray_t* r = ray_attr_drop_fn(vec);            /* `` `x# `` REPLACES any prior attribute: cleared base, owned */
        if (!r || RAY_IS_ERR(r)) return r ? r : q_err(QE_OOM);
        ray_t* e = attr_build(&r, letter, false);
        if (e) { ray_release(r); return attr_remap_err(e, letter); }
        return r;
    }
    default:  return q_err(QE_TYPE);        /* `z#vec etc. */
    }
}

/* `.Q.c.parted` — asc's multi-column producer twin: p built on a column asc
 * just ordered; a carrier-less column passes through unattributed.  Borrows x. */
ray_t* q_attr_stamp_parted(ray_t* x) {
    if (!x || RAY_IS_ERR(x)) return x ? (ray_retain(x), x) : q_err(QE_TYPE);
    ray_retain(x);
    ray_t* w = ray_cow(x);
    if (!w || RAY_IS_ERR(w)) return w ? w : q_err(QE_OOM);
    return q_attr_rebuild(w, 'p');
}

/* Public (test-facing) entry over q_attr_set_dispatch: build the single-char
 * symbol the `#` set-attribute arm expects and dispatch.  letter 0 clears.
 * Borrows vec; returns owned.  Lets the acceleration C-unit exercise the real q
 * u#/p# compose path (find-hash + marker) rather than the reverted engine call. */
ray_t* q_attr_set_letter(char letter, ray_t* vec) {
    char s1[1]; s1[0] = letter;
    int64_t id = ray_sym_intern_runtime(letter ? s1 : "", letter ? 1 : 0);
    ray_t* n = ray_sym(id);                           /* owned -RAY_SYM */
    ray_t* r = q_attr_set_dispatch(n, vec);           /* borrows n, vec */
    ray_release(n);
    return r;
}

/* The gather is the scan's own key construction (builtins.c ray_group_fn): a fresh typed vector with its null flag,
 * a W64 sym vector adopting x's domain — so no attribute rides out on the result. */
ray_t* q_attr_index_keys(ray_t* x, ray_t** rows) {
    ray_t* r = ray_index_keys_rows(x);
    if (!r) return NULL;
    int64_t k = q_count(r);
    const int64_t* ri = (const int64_t*)ray_data(r);
    ray_t* keys;
    if (x->type == RAY_SYM) {
        keys = ray_sym_vec_new(RAY_SYM_W64, k);
        for (int64_t j = 0; j < k && !RAY_IS_ERR(keys); j++) {
            int64_t id = ray_read_sym(ray_data(x), ri[j], RAY_SYM, x->attrs);
            keys = ray_vec_append(keys, &id);
        }
        if (!RAY_IS_ERR(keys)) ray_sym_vec_adopt_domain(keys, x);
    } else if (x->type == RAY_ENUM || x->type == RAY_LIST) keys = q_index_at(x, &r, 1);   /* a key is an item: an enum's keeps its domain */
    else keys = ray_gather_by_idx(x, (int64_t*)ri, k);     /* carries HAS_NULLS, which `in` reads off its needles */
    if (!keys || RAY_IS_ERR(keys)) { ray_release(r); return keys ? keys : q_err(QE_OOM); }
    if (rows) *rows = r; else ray_release(r);
    return keys;
}
