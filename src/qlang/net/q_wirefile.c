// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* q_wirefile — kdb+ on-disk reader (see q_wirefile.h). */
#define _POSIX_C_SOURCE 200809L   /* lstat */
#include "qlang/q_count.h"
#include "qlang/net/q_wirefile.h"
#include "qlang/io/q_io.h"      /* the byte core: paths, the slice read, the write */
#include "qlang/io/q_log.h"     /* q_log_records — a tickerplant log's records */
#include "qlang/net/q_wire.h"
#include "qlang/base/q_err.h"
#include "qlang/base/q_type.h"  /* q_type_is_int_vec — the `.z.zd` triple */
#include "qlang/q_env.h"        /* q_env_get — `.z.zd` lives as a plain global */
#include "table/dict.h"          /* ray_dict_probe_sym_borrowed — a `(dir;dic) set t` column entry */
#include "qlang/q_prim.h"       /* q_str_text_bytes — nested CHAR rows; q_attr_* — the disk attribute byte; q_search_find */
#include "qlang/ops/q_index.h"  /* q_index_elem_at — nested row reads */
#include "qlang/ops/q_table.h"  /* the row law a splay append types its new rows by */
#include "qlang/eval/q_eval.h"  /* q_eval_apply_concrete, q_eval_apply_value */
#include "qlang/q_registry.h"   /* the `,` value the append fallback composes on; `distinct` for an anymap's `##`; a verb's row */
#include "qlang/q_ops.h"        /* q_ops_find — the `:` row a column amend writes whole by */
#include "store/fileio.h"     /* ray_file_rename — THE platform-armed replace-by-rename */
#include <stdio.h>
#include <fcntl.h>   /* open — a fresh binary descriptor for the header probe */
#include <stdlib.h>
#include <string.h>
#include <errno.h>   /* ENOENT — append's write-if-absent arm */
#include <limits.h>  /* INT_MAX — one read's ceiling */
#include <sys/stat.h>
#include <unistd.h>  /* read, close — probe and locked append */

#ifndef O_BINARY
#define O_BINARY 0   /* only Windows has a text mode to opt out of */
#endif

static int64_t wf_i64(const uint8_t* p) { int64_t v; memcpy(&v, p, 8); return v; }
static uint32_t wf_u32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }
static void wf_set_i64(uint8_t* p, int64_t v) { memcpy(p, &v, 8); }

static ray_t* wf_read_path(ray_t* path, int follow);
static ray_t* wf_write_a(ray_t* x);
static ray_t* wf_write_col(ray_t* cp, ray_t* col, ray_t* domsym, ray_t** dompath, int lbs, int alg, int lvl);

/* ---- the on-disk shapes ------------------------------------------------- */

#define WF_A_OFF   8   /* shape A: ff 01 + the -9! payload */
#define WF_B_OFF  16   /* shape B: fe 20 type attr + 4 pad + count(8) */
#define WF_L_OFF  16   /* legacy: ff 20 00 00 + u32 + type(4) + count(4) — 2009 writer */
#define WF_C_MIN  16   /* shape C: fe + domain name; the count never lands before this */
#define WF_D_NAME 16   /* shape D: fd 20 + a 4096-byte page, domain name at +16 */
#define WF_D_DESC 4080 /* ...whose last 16 bytes are a shape B header */
#define WF_D_OFF  4096
#define WF_ENUM_TYPE 20  /* kdb's enum — read enum-NATIVE as RAY_ENUM (20h) */
#define WF_NEST_BIAS 77  /* 77+n = mapped list of vectors of type n, elements in `<col>#` */
#define WF_NEST_HI   96

/* The first `n` bytes of `prefix` with `name` appended, as an owned RAY_STR —
 * NUL-terminated, so it is also the C path stat() and the readers want. */
static ray_t* wf_join(const char* prefix, size_t n, const char* name, size_t nn) {
    char* buf = (char*)malloc(n + nn + 1);
    if (!buf) return NULL;
    memcpy(buf, prefix, n);
    memcpy(buf + n, name, nn);
    buf[n + nn] = '\0';
    ray_t* s = ray_str(buf, n + nn);
    free(buf);
    return s;
}

/* asked of the byte reader, so a companion or a column on any transport is found where it is */
static int wf_is_file(ray_t* path) {
    ray_t* ls = q_io_list(path);
    if (ls && RAY_IS_ERR(ls)) { ray_error_free(ls); q_err_drop(); }
    else if (ls) ray_release(ls);
    return ls == NULL;
}

/* A `.d` entry and a shape C/D domain name are UNTRUSTED FILE CONTENT, so a
 * name is only ever a leaf: anything carrying a separator escapes the database
 * directory.  `\` is rejected alongside `/` on every platform — Windows takes
 * both, and the guard cannot depend on which host wrote the file. */
static int wf_leaf_name(const char* s, size_t n) {
    return n && !memchr(s, '/', n) && !memchr(s, '\\', n);
}

/* An ALLOWLIST, not a cast: peachq added a type kdb never writes (RAY_STR 21)
 * and RAY_SYM's width is adaptive, so raw disk bytes cannot carry it; disk 20
 * is the enum SHAPE marker, never a simple tag.  Width stays ray_type_sizes'
 * business — one source of truth. */
static int8_t wf_simple_tag(uint8_t disk) {
    switch (disk) {
    case RAY_BOOL: case RAY_GUID: case RAY_BYTE_ONLY: case RAY_I16:
    case RAY_I32: case RAY_I64: case RAY_F32: case RAY_F64: case RAY_CHARV:
    case RAY_TIMESTAMP: case RAY_MONTH: case RAY_DATE: case RAY_DATETIME:
    case RAY_TIMESPAN: case RAY_MINUTE: case RAY_SECOND: case RAY_TIME:
        return (int8_t)disk;
    default: return 0;
    }
}

typedef struct { size_t h, hdr1, keys, hash, hdr2, starts, len; } wf_parted_geom;

/* A p# column's index trailer, laid after the last element (docs/2026-07-27-kdb-ondisk-format.md § trailer): a lead,
 * a 16-byte header `m a t u r n`, the n distinct values padded out to half the hash, H hash slots, a second header,
 * then n group starts and the row count.  THE geometry, for the reader and the writer: byte offsets from the end of
 * the elements, for n distinct values over `count` cells of width w.  layout: 'B' after a 16-byte header, 'C' a
 * 32-bit enum, 'D' behind a shape-D page. */
static wf_parted_geom wf_parted_at(char layout, uint8_t w, int64_t count, int64_t n) {
    wf_parted_geom g = { .h = layout == 'C' ? 4 : 2 };
    while (g.h < 2 * (size_t)n) g.h <<= 1;
    g.hdr1 = layout == 'D' ? 8 : layout == 'C' ? 4 * (size_t)(count & 1) : 0;
    g.keys = g.hdr1 + 16;
    g.hash = g.keys + (g.h / 2) * w + (layout == 'D' ? w : 0);
    g.hdr2 = g.hash + 8 * g.h;
    g.starts = g.hdr2 + 16;
    g.len = g.starts + 8 * ((size_t)n + 1);
    return g;
}

/* Only the two headers are read: 1 with the values and starts located when the sizes account for `len` exactly. */
static int wf_parted(const uint8_t* tail, size_t len, char layout, uint8_t w, int64_t count,
                     const uint8_t** keys, const uint8_t** starts, int64_t* n) {
    wf_parted_geom g = wf_parted_at(layout, w, count, 0);
    if (len < g.keys) return 0;
    *n = wf_i64(tail + g.hdr1 + 8);
    if (tail[g.hdr1 + 3] != 2 || *n < 0 || (uint64_t)*n > len / 8) return 0;
    g = wf_parted_at(layout, w, count, *n);
    if (len != g.len || tail[g.hdr2 + 2] != RAY_I64 || wf_i64(tail + g.hdr2 + 8) != *n + 1) return 0;
    *keys = tail + g.keys;
    *starts = tail + g.starts;
    return 1;
}

void q_wirefile_parted_adopt(ray_t* v, const uint8_t* tail, size_t len, char layout, uint8_t w) {
    const uint8_t *keys = NULL, *starts = NULL;
    int64_t n = -1;
    if (!wf_parted(tail, len, layout, w, q_count(v), &keys, &starts, &n)) n = -1;   /* -1: the letter drops */
    q_attr_parted_adopt(v, keys, w, n, starts);
}

/* The kx byte off a DECODED column file (shapes B/C/D): `s` on the writer's word, as kdb trusts it; `p` with the
 * index its trailer carries, adopted while the bytes are in hand; u and g column files are unsampled and drop. */
static ray_t* wf_col_attr(ray_t* v, uint8_t byte, const uint8_t* tail, size_t len, char layout, uint8_t w) {
    if (byte == 1) return q_attr_stamp_trusted(v, 's');
    if (byte != 3 || !v || RAY_IS_ERR(v)) return v;
    v = q_attr_parted_pending(v);
    if (v && !RAY_IS_ERR(v)) q_wirefile_parted_adopt(v, tail, len, layout, w);
    return v;
}

static ray_t* wf_syms_to_eof(const uint8_t* p, size_t len) {
    ray_t* v = ray_sym_vec_new(RAY_SYM_W64, 0);
    if (!v || RAY_IS_ERR(v)) return v ? v : q_err(QE_OOM);
    for (size_t i = 0; i < len; ) {
        const uint8_t* nul = (const uint8_t*)memchr(p + i, 0, len - i);
        if (!nul) { ray_release(v); return q_err(QE_CORRUPT); }
        int64_t id = ray_sym_intern_runtime((const char*)(p + i), (size_t)(nul - (p + i)));
        v = ray_vec_append(v, &id);
        if (!v || RAY_IS_ERR(v)) return v ? v : q_err(QE_OOM);
        i = (size_t)(nul - p) + 1;
    }
    return v;
}

/* A general list's header count is a lower bound (a tickerplant log appends records and leaves it 0), so bytes after
 * the counted items are more items, read to the end by `-11!`'s own walker (kb/logging.md: `-11!` is "value each
 * get"). */
static ray_t* wf_read_a(const uint8_t* buf, size_t len) {
    /* only a vector carries the 8-byte header: an atom or a function (`1b`, `+`, `sums`) is shorter */
    if (len < 3 || (buf[2] == RAY_SYM && len < WF_A_OFF)) return q_err(QE_CORRUPT);
    /* The symbol count is advisory in BOTH directions (`.Q.en appends without
     * rewriting it: 10 declared for 16 names, 0 for 55), so type 11 scans
     * NUL-terminated names to EOF instead of reaching the wire decoder. */
    if (buf[2] == RAY_SYM)
        return q_attr_stamp_disk(wf_syms_to_eof(buf + WF_A_OFF, len - WF_A_OFF), buf[3]);
    size_t consumed = 0;
    ray_t* v = q_wire_read_obj_ex(buf + 2, len - 2, &consumed, 0, Q_WIRE_READ_DISK, NULL);
    if (v && !RAY_IS_ERR(v) && consumed != len - 2) {
        ray_release(v);
        return buf[2] == RAY_LIST ? q_log_records(buf, len) : q_err(QE_CORRUPT);
    }
    return v;
}

/* `*count` in is the header's, out the column's.  An unattributed column's payload length IS its count: kdb's append
 * leaves the header stale (3.5, peachq#70) and a current writer puts 0 there, so the header only bounds it from below.
 * `u#/`p#/`g# append an index the length would eat, so there the header rules, as kdb trusts it: kdb keeps an
 * attributed column's count true, compressed or not. */
static ray_t* wf_count(int64_t* count, size_t room, uint8_t esz, uint8_t attr) {
    int64_t fit = (int64_t)(room / esz);
    if (*count < 0 || *count > fit || (attr <= 1 && room % esz)) return q_err(QE_CORRUPT);
    if (attr <= 1) *count = fit;
    return NULL;
}

/* The `#` companion carries no header at all — it is raw element bytes, and
 * its SIZE is what closes the parent's last offset. */
static ray_t* wf_companion(ray_t* path) {
    ray_t* cp = wf_join(ray_str_ptr(path), ray_str_len(path), "#", 1);
    if (!cp) return q_err(QE_OOM);
    ray_t* b = q_io_read_slice(cp, 0, -1, NULL);
    ray_release(cp);
    return b ? b : q_err(QE_IO);
}

/* N cumulative END offsets counted in ELEMENTS of the companion, row i spanning elements [off[i-1], off[i]): kdb's
 * unit (char hides it at one byte an element).  `data` holds the elements [prev, prev + have): the whole companion,
 * or the span a row read fetched. */
static ray_t* wf_nested_rows(int8_t elem, const uint8_t* data, int64_t prev, int64_t have,
                             const uint8_t* off, int64_t count) {
    uint8_t w = ray_type_sizes[(uint8_t)elem];
    int64_t base = prev, size = prev + have;
    ray_t* out = ray_list_new(count);
    if (!out || RAY_IS_ERR(out)) return out ? out : q_err(QE_OOM);
    for (int64_t i = 0; i < count; i++) {
        int64_t end = wf_i64(off + i * 8);
        if (end < prev || end > size) { ray_release(out); return q_err(QE_CORRUPT); }
        ray_t* e = q_wire_fixed_vec(elem, data + (prev - base) * w, end - prev, 0);
        if (RAY_IS_ERR(e)) { ray_release(out); return e; }
        out = ray_list_append(out, e);
        ray_release(e);
        if (!out || RAY_IS_ERR(out)) return out ? out : q_err(QE_OOM);
        prev = end;
    }
    return out;
}

/* The offsets are the column; arena bytes past the last are not read. */
static ray_t* wf_read_nested(int8_t elem, ray_t* path, const uint8_t* off, int64_t count) {
    if (!path) return q_err(QE_TYPE);
    ray_t* comp = wf_companion(path);
    if (RAY_IS_ERR(comp)) return comp;
    ray_t* out = wf_nested_rows(elem, (const uint8_t*)ray_data(comp), 0,
                                q_count(comp) / ray_type_sizes[(uint8_t)elem], off, count);
    ray_release(comp);
    return out;
}

/* ---- anymap (type 77) ---------------------------------------------------
 * `<col>` holds one i64 slot per row, `(tag << 56) | offset` into the arena `<col>#` (a shape D page, then objects);
 * `<col>##` is the symbol table the arena's i32 symbol indices name.  Grammar (tools/kdbfix/kx.py is the same
 * reading): a long header `fb 00 type attr r(4) count(8)`, `r` the k0 refcount slot and never read (kdb wrote 2 in
 * peachq#141), a short header `0x80|(type-1)` + 1-byte count, or an atom `0x7f - type` + its bytes.  A list (type 0 or 77), a table (98: names, then the list of columns) and a dict
 * (99: keys, then values) hold slots of their own.  Slot tag 0 or 1 is an offset; tag 3 is not decoded and answers
 * 'nyi, as does any header this grammar does not name.  kdb's writer shares objects (ref/get.md: consecutive address-matching objects
 * and empty vectors are written once), so an offset decodes ONCE and every slot naming it holds the same value.  The
 * nesting cap stops a slot that leads back to itself.  `budget` bounds the LOGICAL size of what is built — the size
 * the value has once written out, each use of a shared list or table counted in full, each use of a shared vector
 * or atom counted as one — so neither overlapping objects nor a small chain of lists that each name the next twice
 * can make a value many times its arena.  An object's attr byte is bare, as in a serialized image, and trusted as one. */
typedef struct {
    const uint8_t* a;
    size_t    n;
    ray_t*    syms;     /* the `##` vector, NULL when the column has none */
    uint64_t* seen;     /* open addressing: offset + 1 (0 = free), its decoded value beside it in `got` */
    ray_t**   got;
    int64_t*  cost;     /* what decoding that offset charged the budget, children included */
    size_t    cap, used;
    int64_t   budget;
    int       depth;
} wf_any_t;

/* The memo index for `off`: its own if seen, else a free one. */
static size_t wf_any_probe(const uint64_t* seen, size_t cap, uint64_t off) {
    size_t i = (size_t)((off * 0x9E3779B97F4A7C15ULL) >> 32) & (cap - 1);
    while (seen[i] && seen[i] != off + 1) i = (i + 1) & (cap - 1);
    return i;
}

/* The same, growing the table first; NULL when it cannot grow. */
static ray_t** wf_any_memo(wf_any_t* c, uint64_t off) {
    if (2 * (c->used + 1) > c->cap) {
        size_t nc = c->cap ? 2 * c->cap : 64;
        uint64_t* ns = (uint64_t*)calloc(nc, sizeof *ns);
        ray_t** ng = (ray_t**)calloc(nc, sizeof *ng);
        int64_t* nk = (int64_t*)calloc(nc, sizeof *nk);
        if (!ns || !ng || !nk) { free(ns); free(ng); free(nk); return NULL; }
        for (size_t i = 0; i < c->cap; i++)
            if (c->seen[i]) {
                size_t j = wf_any_probe(ns, nc, c->seen[i] - 1);
                ns[j] = c->seen[i];
                ng[j] = c->got[i];
                nk[j] = c->cost[i];
            }
        free(c->seen);
        free(c->got);
        free(c->cost);
        c->seen = ns; c->got = ng; c->cost = nk; c->cap = nc;
    }
    return c->got + wf_any_probe(c->seen, c->cap, off);
}

static void wf_any_free(wf_any_t* c) {
    for (size_t i = 0; i < c->cap; i++)
        if (c->got[i]) ray_release(c->got[i]);
    free(c->seen);
    free(c->got);
    free(c->cost);
}

#define WF_ANY_LONG  0xfb
#define WF_ANY_OFF   (((uint64_t)1 << 56) - 1)
#define WF_ANY_TABLE 98
#define WF_ANY_DEPTH 64

static ray_t* wf_any_slot(wf_any_t* c, int64_t slot);

static int wf_any_sym(wf_any_t* c, const uint8_t* p, int64_t* id) {
    int32_t i;
    memcpy(&i, p, 4);
    if (!c->syms || i < 0 || i >= q_count(c->syms)) return 0;
    *id = ray_vec_get_sym_id(c->syms, i);
    return 1;
}

static ray_t* wf_any_syms(wf_any_t* c, const uint8_t* p, int64_t n) {
    ray_t* v = ray_sym_vec_new(RAY_SYM_W64, n);
    for (int64_t i = 0; i < n && v && !RAY_IS_ERR(v); i++) {
        int64_t id;
        if (!wf_any_sym(c, p + 4 * i, &id)) { ray_release(v); return q_err(QE_CORRUPT); }
        v = ray_vec_append(v, &id);
    }
    return v ? v : q_err(QE_OOM);
}

/* `n` slots at `p` as a general list: atoms stay boxed, never collapsed to a vector. */
static ray_t* wf_any_list(wf_any_t* c, const uint8_t* p, int64_t n) {
    ray_t* out = ray_list_new(n);
    for (int64_t i = 0; i < n && out && !RAY_IS_ERR(out); i++) {
        ray_t* e = wf_any_slot(c, wf_i64(p + 8 * i));
        if (!e || RAY_IS_ERR(e)) { ray_release(out); return e ? e : q_err(QE_OOM); }
        out = ray_list_append(out, e);
        ray_release(e);
    }
    return out ? out : q_err(QE_OOM);
}

static ray_t* wf_any_table(ray_t* pair) {
    ray_t** kv = (ray_t**)ray_data(pair);
    ray_t* names = kv[0];
    ray_t* cols = kv[1];
    if (names->type != RAY_SYM || cols->type != RAY_LIST || !q_count(names) || q_count(names) != q_count(cols))
        return q_err(QE_CORRUPT);
    int64_t nc = q_count(names), rows = -1;
    ray_t* t = ray_table_new(nc);
    for (int64_t i = 0; i < nc && t && !RAY_IS_ERR(t); i++) {
        ray_t* col = ((ray_t**)ray_data(cols))[i];
        if ((!ray_is_vec(col) && col->type != RAY_LIST) || (rows >= 0 && q_count(col) != rows)) {
            ray_release(t);
            return q_err(QE_CORRUPT);
        }
        rows = q_count(col);
        t = ray_table_add_col(t, ray_vec_get_sym_id(names, i), col);
    }
    return t ? t : q_err(QE_OOM);
}

/* A cell's width in the arena, for the reader and the writer: a symbol is its i32 position in `##`; 0 for a type
 * the grammar has not got. */
static size_t wf_any_width(int t) {
    int8_t tag = t == RAY_SYM ? 0 : wf_simple_tag((uint8_t)t);
    return t == RAY_SYM ? 4 : tag ? ray_type_sizes[(uint8_t)tag] : 0;
}

/* Inspect only a non-atom's header. A splay append can check the type and span without decoding the vector. */
static ray_t* wf_any_header(const uint8_t* a, size_t room, int* t, uint8_t* attr, int64_t* n, size_t* hdr) {
    if (a[0] == WF_ANY_LONG) {
        if (room < 16) return q_err(QE_CORRUPT);
        if (a[1]) return q_err(QE_NYI);
        *t = (int8_t)a[2]; *attr = a[3]; *n = wf_i64(a + 8); *hdr = 16;
    } else if (a[0] & 0x80) {
        if (room < 2) return q_err(QE_CORRUPT);
        *t = (a[0] & 0x7f) + 1; *attr = 0; *n = a[1]; *hdr = 2;
    } else return q_err(QE_NYI);
    return NULL;
}

static ray_t* wf_any_obj(wf_any_t* c, size_t o) {
    if (o >= c->n) return q_err(QE_CORRUPT);
    const uint8_t* a = c->a + o;
    size_t room = c->n - o, hdr;
    uint8_t lead = a[0], attr = 0;
    int t;
    int64_t n;
    if (lead >= 0x6c && lead <= 0x7e) {
        t = 0x7f - lead;
        size_t w = wf_any_width(t);
        if (!w) return q_err(QE_NYI);
        if (room < 1 + w) return q_err(QE_CORRUPT);
        if ((c->budget -= 1 + (int64_t)w) < 0) return q_err(QE_CORRUPT);
        if (t == RAY_SYM) {
            int64_t id;
            return wf_any_sym(c, a + 1, &id) ? ray_sym(id) : q_err(QE_CORRUPT);
        }
        ray_t* one = q_wire_fixed_vec(wf_simple_tag((uint8_t)t), a + 1, 1, 0);
        if (!one || RAY_IS_ERR(one)) return one ? one : q_err(QE_OOM);
        ray_t* atom = q_index_elem_at(one, 0);
        ray_release(one);
        return atom ? atom : q_err(QE_OOM);
    }
    ray_t* bad = wf_any_header(a, room, &t, &attr, &n, &hdr);
    if (bad) return bad;
    room -= hdr;
    int box = t == RAY_LIST || t == WF_NEST_BIAS || t == WF_ANY_TABLE || t == RAY_DICT;
    int8_t tag = box || t == RAY_SYM || t < 0 || t > 0xff ? 0 : wf_simple_tag((uint8_t)t);
    if (!box && t != RAY_SYM && !tag) return q_err(QE_NYI);
    size_t w = box ? 8 : t == RAY_SYM ? 4 : ray_type_sizes[(uint8_t)tag];
    if (n < 0 || (uint64_t)n > room / w) return q_err(QE_CORRUPT);
    if ((c->budget -= 1 + n * (int64_t)w) < 0) return q_err(QE_CORRUPT);
    if (t == WF_ANY_TABLE || t == RAY_DICT) {
        if (n != 2) return q_err(QE_CORRUPT);
        ray_t* pair = wf_any_list(c, a + hdr, 2);
        if (RAY_IS_ERR(pair)) return pair;
        ray_t** kv = (ray_t**)ray_data(pair);
        ray_t* r = t == WF_ANY_TABLE ? wf_any_table(pair)
                 : kv[0]->type < 0 || kv[1]->type < 0 || q_count(kv[0]) != q_count(kv[1]) ? q_err(QE_CORRUPT)
                 : (ray_retain(kv[0]), ray_retain(kv[1]), ray_dict_new(kv[0], kv[1]));
        ray_release(pair);
        return r;
    }
    if (box) return wf_any_list(c, a + hdr, n);      /* a list inside reads as 0h: only `1:` keeps it mapped */
    if (t == RAY_SYM) return q_attr_stamp_disk(wf_any_syms(c, a + hdr, n), attr);
    return q_attr_stamp_disk(q_wire_fixed_vec(tag, a + hdr, n, 0), attr);
}

static ray_t* wf_any_slot(wf_any_t* c, int64_t slot) {
    uint64_t tag = (uint64_t)slot >> 56, off = (uint64_t)slot & WF_ANY_OFF;
    if (tag > 1) return q_err(QE_NYI);
    if (off >= c->n || c->depth >= WF_ANY_DEPTH) return q_err(QE_CORRUPT);
    size_t h = c->cap ? wf_any_probe(c->seen, c->cap, off) : 0;
    if (c->cap && c->got[h]) {
        ray_t* v = c->got[h];
        int box = v->type == RAY_LIST || v->type == RAY_TABLE || v->type == RAY_DICT;
        if ((c->budget -= box ? c->cost[h] : 1) < 0) return q_err(QE_CORRUPT);
        ray_retain(v);
        return v;
    }
    int64_t before = c->budget;
    c->depth++;
    ray_t* r = wf_any_obj(c, (size_t)off);
    c->depth--;
    if (!r || RAY_IS_ERR(r)) return r;
    ray_t** at = wf_any_memo(c, off);              /* after the decode: the children may have grown the table */
    if (!at) { ray_release(r); return q_err(QE_OOM); }
    if (!*at) {
        c->seen[at - c->got] = off + 1;
        c->cost[at - c->got] = before - c->budget;
        c->used++;
        *at = r;
        ray_retain(r);
    }
    return r;
}

/* The head's header count is usually stale, so the slots are the file's length — for the reader and for the splay
 * probe alike. */
static ray_t* wf_any_count(int64_t* count, size_t room) {
    *count = (int64_t)(room / 8);
    return room % 8 ? q_err(QE_CORRUPT) : NULL;
}

static ray_t* wf_read_anymap(ray_t* path, const uint8_t* slots, size_t room) {
    int64_t n;
    if (!path) return q_err(QE_TYPE);
    ray_t* odd = wf_any_count(&n, room);
    if (odd) return odd;
    ray_t* arena = wf_companion(path);
    if (RAY_IS_ERR(arena)) return arena;
    const uint8_t* ab = (const uint8_t*)ray_data(arena);
    size_t alen = (size_t)q_count(arena);
    ray_t* out = alen >= WF_D_OFF && ab[0] == 0xfd && ab[1] == 0x20 ? NULL : q_err(QE_CORRUPT);
    ray_t* sp = out ? NULL : wf_join(ray_str_ptr(path), ray_str_len(path), "##", 2);
    if (!out && !sp) out = q_err(QE_OOM);
    ray_t* syms = sp && wf_is_file(sp) ? wf_read_path(sp, 0) : NULL;
    if (sp) ray_release(sp);
    if (syms && (RAY_IS_ERR(syms) || syms->type != RAY_SYM)) {
        if (RAY_IS_ERR(syms)) out = syms; else { ray_release(syms); out = q_err(QE_CORRUPT); }
        syms = NULL;
    }
    if (!out) {
        wf_any_t c = { .a = ab + WF_D_OFF, .n = alen - WF_D_OFF, .syms = syms, .budget = 4 * (int64_t)alen + 16 * n };
        out = wf_any_list(&c, slots, n);
        wf_any_free(&c);
    }
    if (syms) ray_release(syms);
    ray_release(arena);
    return out;
}

/* The 2009 32-bit layout (the format doc's `legacy` row; qspec fixtures are the
 * witnesses): 4-byte type and count where B has 1-byte type and count(8), no attr
 * byte, payload at 16 exactly like B — so the mmap lane serves it unchanged.
 * The u32 at offset 4 is the same opaque stamp in every exemplar; not validated. */
static ray_t* wf_legacy_hdr(const uint8_t* buf, size_t got, size_t fsz,
                            int8_t* tag, int64_t* count) {
    if (got < WF_L_OFF || fsz < WF_L_OFF || buf[2] || buf[3]) return q_err(QE_CORRUPT);
    uint32_t dt = wf_u32(buf + 8);
    *tag = dt <= 0xff ? wf_simple_tag((uint8_t)dt) : 0;
    if (!*tag) return q_err(QE_TYPE);
    *count = (int64_t)wf_u32(buf + 12);
    if ((uint64_t)*count > (fsz - WF_L_OFF) / ray_type_sizes[(uint8_t)*tag])
        return q_err(QE_CORRUPT);
    return NULL;
}

static ray_t* wf_read_legacy(const uint8_t* buf, size_t len) {
    int8_t tag = 0;
    int64_t count = 0;
    ray_t* e = wf_legacy_hdr(buf, len, len, &tag, &count);
    return e ? e : q_wire_fixed_vec(tag, buf + WF_L_OFF, count, 0);
}

static ray_t* wf_read_b(const uint8_t* buf, size_t len, ray_t* path, char layout) {
    if (len < WF_B_OFF) return q_err(QE_CORRUPT);
    uint8_t disk = buf[2];
    if (disk == WF_NEST_BIAS)
        return q_type_mapped_mark(wf_read_anymap(path, buf + WF_B_OFF, len - WF_B_OFF), WF_NEST_BIAS);
    int nested = disk > WF_NEST_BIAS && disk <= WF_NEST_HI;
    int8_t tag = wf_simple_tag(nested ? (uint8_t)(disk - WF_NEST_BIAS) : disk);
    if (!tag) return q_err(QE_TYPE);
    uint8_t esz = nested ? 8 : ray_type_sizes[(uint8_t)tag];   /* offsets, not elements */
    int64_t count = wf_i64(buf + 8);
    ray_t* e = wf_count(&count, len - WF_B_OFF, esz, buf[3]);
    if (e) return e;
    if (nested) return q_type_mapped_mark(wf_read_nested(tag, path, buf + WF_B_OFF, count), disk);
    size_t used = WF_B_OFF + (size_t)count * esz;
    return wf_col_attr(q_wire_fixed_vec(tag, buf + WF_B_OFF, count, 0), buf[3], buf + used, len - used, layout, esz);
}

static ray_t* wf_read_path(ray_t* path, int follow);

/* C and D agree from the count on: count(8) then `w`-byte indices.  The read
 * is ENUM-NATIVE (2026-08-22 plan): widen the indices to i64, stamp the
 * domain-NAME sym, return a 20h vector — the domain FILE is never touched
 * here; resolution is lazy through the env (the root `sym` binds at splay
 * registration, io/q_splay.c). */
static ray_t* wf_read_enum(const char* domain, const uint8_t* p, size_t room,
                           uint8_t w, uint8_t attr) {
    size_t nn = strlen(domain);
    if (!wf_leaf_name(domain, nn)) return q_err(QE_CORRUPT);
    int64_t count = wf_i64(p);
    ray_t* e = wf_count(&count, room, w, attr);
    if (e) return e;
    size_t used = (size_t)count * w;
    return wf_col_attr(q_enum_from_indices(ray_sym_intern_runtime(domain, nn), p + 8, count, w), attr,
                       p + 8 + used, room - used, w == 4 ? 'C' : 'D', w);
}

/* Two candidate count offsets: the terminator rounded up to the next 8-byte
 * boundary, and the format doc's single-sourced `16 + 8*((nul-3)/8)`.  They
 * disagree for domain names of 10 to 14 characters and no artifact holds one —
 * every name in the corpus is `sym`.  So try both and let the FILE decide: a
 * count that accounts for the payload exactly is unique (8 bytes of separation
 * put the two implied counts 2 apart); failing that, a stale one (peachq#70)
 * only bounds the payload from below, and zeroed padding meets that bound too,
 * so the weaker tier must still be unique.  Ambiguity errors rather than guesses.
 * Byte 11 is the attr byte where the count lands at 16 and the name ends before it — a domain of at most 9
 * characters; an attributed column's header count rules and
 * its index trailer follows the indices, so the width test is waived. */
#define WF_C_ATTR 11
static int wf_c_count_off(const uint8_t* buf, size_t avail, size_t len,
                          int derive, size_t* coff, uint8_t* attr) {
    const uint8_t* nul = avail > 1 ? (const uint8_t*)memchr(buf + 1, 0, avail - 1) : NULL;
    if (!nul || nul == buf + 1) return 0;
    int64_t idx = nul - buf;
    size_t rule = (size_t)((idx + 8) & ~(int64_t)7);
    if (rule < WF_C_MIN) rule = WF_C_MIN;
    const size_t cand[2] = { rule, (size_t)(WF_C_MIN + 8 * ((idx - 3) / 8)) };
    int hits = 0, best = 0;
    for (int k = 0; k < 2; k++) {
        size_t off = cand[k];
        if (k && off == cand[0]) continue;             /* one candidate, not two */
        if (len < 8 || off > len - 8 || off + 8 > avail) continue;   /* bounds first */
        size_t room = len - off - 8;
        uint8_t a = off == WF_C_MIN && idx < WF_C_ATTR ? buf[WF_C_ATTR] : 0;
        if (a <= 1 && room % 4) continue;
        int64_t c = wf_i64(buf + off);
        /* A decompressed image's count is ZEROED (the file-level count is not
         * rewritten), so there the width alone is the whole test. */
        int64_t fit = (int64_t)(room / 4);
        int tier = a > 1 ? 2 * (c >= 0 && c <= fit) : c == fit || (derive && c == 0) ? 2 : c >= 0 && c <= fit;
        if (tier > best) { best = tier; hits = 0; }
        if (tier && tier == best) { *coff = off; *attr = a; hits++; }
    }
    return hits == 1;
}

static ray_t* wf_read_c(const uint8_t* buf, size_t len, int derive) {
    size_t coff = 0;
    uint8_t attr = 0;
    if (!wf_c_count_off(buf, len, len, derive, &coff, &attr)) return q_err(QE_CORRUPT);
    return wf_read_enum((const char*)buf + 1, buf + coff, len - coff - 8, 4, attr);
}

static ray_t* wf_read_d(const uint8_t* buf, size_t len, ray_t* path) {
    if (len < WF_D_OFF) return q_err(QE_CORRUPT);
    const uint8_t* desc = buf + WF_D_DESC;
    if (desc[2] != WF_ENUM_TYPE) return wf_read_b(desc, len - WF_D_DESC, path, 'D');
    const uint8_t* nul = (const uint8_t*)memchr(buf + WF_D_NAME, 0, WF_D_DESC - WF_D_NAME);
    if (!nul || nul == buf + WF_D_NAME) return q_err(QE_CORRUPT);
    return wf_read_enum((const char*)buf + WF_D_NAME,
                        desc + 8, len - WF_D_OFF, 8, desc[3]);
}

/* An fd page that is not 20 stays deferred. */
typedef enum { WF_UNKNOWN, WF_A, WF_B, WF_C, WF_D, WF_LEGACY, WF_DEFER } wf_shape_t;

static wf_shape_t wf_sniff(const uint8_t* p, size_t n) {
    if (n < 2) return WF_UNKNOWN;
    if (p[0] == 0xff) return p[1] == 0x01 ? WF_A : p[1] == 0x20 ? WF_LEGACY : WF_DEFER;
    if (p[0] == 0xfe) return p[1] == 0x20 ? WF_B : WF_C;
    if (p[0] == 0xfd) return p[1] == 0x20 ? WF_D : WF_DEFER;
    return WF_UNKNOWN;
}

static ray_t* wf_read_image(const uint8_t* buf, size_t len, int unzipped, ray_t* path) {
    switch (wf_sniff(buf, len)) {
    case WF_A:      return wf_read_a(buf, len);
    case WF_B:      return wf_read_b(buf, len, path, 'B');
    case WF_C:      return wf_read_c(buf, len, unzipped);
    case WF_D:      return wf_read_d(buf, len, path);
    case WF_LEGACY: return wf_read_legacy(buf, len);
    case WF_DEFER:  return q_err(QE_NYI);
    case WF_UNKNOWN: break;
    }
    return q_err(QE_TYPE);
}

/* `.d` is the manifest — it fixes both membership and column order, and a file
 * on disk it does not name is not part of the table.  Every column then goes
 * through the flat reader, so compression, enums and nesting come along free. */
static ray_t* wf_read_splay(const char* dir, size_t n, ray_t* dotd) {
    int64_t ncols = q_count(dotd), rows = -1;
    ray_t* tbl = ray_table_new(ncols);
    if (!tbl || RAY_IS_ERR(tbl)) return tbl ? tbl : q_err(QE_OOM);
    ray_t* bad = NULL;
    for (int64_t i = 0; i < ncols; i++) {
        int64_t id = ray_vec_get_sym_id(dotd, i);
        ray_t* nm = ray_sym_str(id);                          /* borrowed */
        size_t cn = nm ? ray_str_len(nm) : 0;
        if (!nm || !wf_leaf_name(ray_str_ptr(nm), cn)) { bad = q_err(QE_CORRUPT); break; }
        ray_t* cp = wf_join(dir, n, ray_str_ptr(nm), cn);
        if (!cp) { bad = q_err(QE_OOM); break; }
        /* A name .d lists with no file behind it is a damaged table, not a
         * file someone asked for and missed. */
        ray_t* col = wf_is_file(cp) ? wf_read_path(cp, 1) : q_err(QE_CORRUPT);
        ray_release(cp);
        if (RAY_IS_ERR(col)) { bad = col; break; }
        if (rows < 0) rows = q_count(col);
        /* No artifact settles what kdb does with ragged columns; failing beats
         * truncating to the shortest and returning a plausible short table. */
        if (q_count(col) != rows) { ray_release(col); bad = q_err(QE_CORRUPT); break; }
        tbl = ray_table_add_col(tbl, id, col);
        ray_release(col);
        if (!tbl || RAY_IS_ERR(tbl)) return tbl ? tbl : q_err(QE_OOM);
    }
    if (!bad) return tbl;
    ray_release(tbl);
    return bad;
}

/* Only a folder holding a .d is a kdb+ data folder (ref/get.md's `type rule). */
static ray_t* wf_read_folder(const char* dir, size_t n) {
    ray_t* dp = wf_join(dir, n, ".d", 2);
    if (!dp) return q_err(QE_OOM);
    ray_t* dotd = wf_is_file(dp) ? wf_read_path(dp, 0) : q_err(QE_TYPE);
    ray_release(dp);
    if (RAY_IS_ERR(dotd)) return dotd;
    ray_t* r = dotd->type == RAY_SYM ? wf_read_splay(dir, n, dotd) : q_err(QE_CORRUPT);
    ray_release(dotd);
    return r;
}

/* Table or dictionary with a table key (including sorted dictionaries). Other shapes keep the image reader. */
static ray_t* wf_read_zip_table(int fd, size_t size) {
    q_io_zipfd_t zip;
    ray_t* r = q_io_zipfd_image(&zip, fd, size);
    if (r) goto done;
    size_t len = (size_t)zip.zm.uncompressed;
    uint8_t h[4];
    size_t n = len < sizeof h ? len : sizeof h;
    r = q_io_zipfd_read_all(&zip, fd, h, n, 0);
    if (r || n < 3 || wf_sniff(h, n) != WF_A) goto done;
    if (h[2] != RAY_TABLE && !(n == 4 && (h[2] == RAY_DICT || h[2] == Q_WIRE_SORTED_DICT) && h[3] == RAY_TABLE))
        goto done;

    size_t consumed = 0;
    r = q_wire_read_fd(fd, &zip, 2, len - 2, &consumed, Q_WIRE_READ_DISK, NULL);
    if (r && !RAY_IS_ERR(r) && consumed != len - 2) {
        ray_release(r);
        r = q_err(QE_CORRUPT);
    }
done:
    q_io_zipfd_close(&zip);
    return r;
}

/* NULL asks for the image reader, including on an inconclusive file error.
 * A plain shape-A table has no append grammar. Keep its structural error
 * or reject trailing bytes here to avoid reading the entire image again. */
static ray_t* wf_read_file(ray_t* path) {
    if (!q_io_resource_chunkable(path)) return NULL;
    ray_t* err;
    int64_t size = 0;
    int fd = q_io_open_local(path, &size, &err);
    if (fd < 0) { ray_error_free(err); q_err_drop(); return NULL; }
    if ((uint64_t)size > SIZE_MAX) { close(fd); return q_err(QE_OOM); }
    int malformed = 0;
    uint8_t h[Q_IO_ZIP_MAGIC_LEN];
    size_t consumed = 0, len = (size_t)size;
    size_t n = len < sizeof h ? len : sizeof h;
    if (len <= 3 || q_io_pread_all(fd, h, n, 0)) { close(fd); return NULL; }
    if (q_io_zip_magic(h, n)) {
        ray_t* r = wf_read_zip_table(fd, len);
        close(fd);
        return r;
    }
    ray_t* r = wf_sniff(h, n) == WF_A && h[2] != RAY_SYM
                   ? q_wire_read_fd(fd, NULL, 2, len - 2, &consumed, Q_WIRE_READ_DISK, &malformed) : NULL;
    if (r && !RAY_IS_ERR(r) && h[2] == RAY_LIST && consumed != len - 2) {
        ray_release(r);
        r = q_log_records_fd(fd, size, 0);
        close(fd);
        return r;
    }
    close(fd);
    if (r && RAY_IS_ERR(r)) {
        if (h[2] == RAY_TABLE && malformed) return r;
        ray_error_free(r);
        q_err_drop();
        return NULL;
    }
    if (r && consumed != len - 2) { ray_release(r); return h[2] == RAY_TABLE ? q_err(QE_CORRUPT) : NULL; }
    return r;
}

/* `follow` = may this read resolve REFERENCES to other files (the `#`
 * companion, nested arenas)?  A referenced file's own read says no and reaches
 * the readers with a NULL path, which is what keeps the walk flat. */
static ray_t* wf_read_path(ray_t* path, int follow) {
    const char* p = ray_str_ptr(path);
    size_t n = ray_str_len(path);
    /* The trailing slash asks for the folder form; without it the byte reader refuses a folder as it does a miss. */
    if (n && p[n - 1] == '/') {
        struct stat st;
        if (stat(p, &st) != 0) return q_err_os(p, n);
        return S_ISDIR(st.st_mode) ? wf_read_folder(p, n) : q_err(QE_IO);
    }

    /* A value spans its whole file, so the read is never partial; the byte core
     * resolves a kxzip container away and reports that it did, which is the one
     * thing the image cannot say for itself. */
    ray_t* r = wf_read_file(path);
    if (r) return r;
    int zipped = 0;
    ray_t* all = q_io_read_slice(path, 0, -1, &zipped);
    if (!all || RAY_IS_ERR(all)) return all ? all : q_err(QE_IO);
    r = wf_read_image((const uint8_t*)ray_data(all),
                             (size_t) q_count(all),
                             zipped, follow ? path : NULL);
    ray_release(all);
    return r;
}

ray_t* q_wirefile_read(ray_t* x) {
    ray_t* path = q_io_file_path(x);
    if (!path) return NULL;
    ray_t* r = q_io_guard(ray_str_ptr(path), ray_str_len(path));
    if (!r) r = wf_read_path(path, 1);
    ray_release(path);
    return r;
}

ray_t* q_wirefile_read_column(ray_t* pathstr) {
    return wf_read_path(pathstr, 1);
}

/* ---- the header probe (no payload read) --------------------------------- */

/* Shape B / embedded-B tag classification shared by the probe's two arms. */
static ray_t* wf_probe_b(const uint8_t* hdr, q_wf_colhdr* out) {
    uint8_t disk = hdr[2];
    int nested = disk > WF_NEST_BIAS && disk <= WF_NEST_HI;
    int8_t tag = wf_simple_tag(nested ? (uint8_t)(disk - WF_NEST_BIAS) : disk);
    out->anymap = disk == WF_NEST_BIAS;
    if (!tag && !out->anymap) return q_err(QE_TYPE);
    out->tag = tag;
    out->nested = (uint8_t)(nested || out->anymap);
    out->disk_attr = hdr[3];
    out->count = wf_i64(hdr + 8);
    return NULL;
}

/* Classify header bytes (raw file prefix, or a container's inflated block 0
 * with fsz = the plain length and derive set). */
static ray_t* wf_probe_classify(const uint8_t* buf, size_t got, size_t fsz,
                                int derive, q_wf_colhdr* out) {
    switch (wf_sniff(buf, got)) {
    case WF_A:                       /* full serialized value; count advisory */
        out->tag = wf_simple_tag(buf[2]) ? (int8_t)buf[2]
                 : buf[2] == RAY_SYM ? (int8_t)RAY_SYM : 0;
        if (buf[2] == 0 && got >= WF_A_OFF) out->count = (int32_t)wf_u32(buf + 4);   /* a general list's items */
        return NULL;
    case WF_B: {
        if (got < WF_B_OFF || fsz < WF_B_OFF) return q_err(QE_CORRUPT);
        ray_t* e = wf_probe_b(buf, out);
        if (e) return e;
        uint8_t esz = out->nested ? 8 : ray_type_sizes[(uint8_t)out->tag];
        e = out->anymap ? wf_any_count(&out->count, fsz - WF_B_OFF)
                        : wf_count(&out->count, fsz - WF_B_OFF, esz, out->disk_attr);
        if (e) return e;
        out->mappable = !out->nested;
        out->payload = WF_B_OFF;
        out->layout = 'B';
        if (out->mappable) out->tail = fsz - WF_B_OFF - (size_t)out->count * esz;
        return NULL;
    }
    case WF_C: {
        size_t coff = 0;
        if (!wf_c_count_off(buf, got, fsz, derive, &coff, &out->disk_attr)) return q_err(QE_CORRUPT);
        size_t nn = strlen((const char*)buf + 1);
        if (nn >= sizeof out->domain || !wf_leaf_name((const char*)buf + 1, nn)) return q_err(QE_CORRUPT);
        out->layout = 'C';
        memcpy(out->domain, buf + 1, nn);
        out->is_enum = 1;
        out->tag = RAY_SYM;
        out->payload = (uint16_t)(coff + 8);
        out->count = wf_i64(buf + coff);
        return wf_count(&out->count, fsz - coff - 8, 4, out->disk_attr);
    }
    case WF_D: {
        if (fsz < WF_D_OFF || got < WF_D_OFF) return q_err(QE_CORRUPT);
        const uint8_t* desc = buf + WF_D_DESC;
        if (desc[2] != WF_ENUM_TYPE) {
            ray_t* e = wf_probe_b(desc, out);           /* B header on a D page */
            if (e) return e;
            uint8_t esz = out->nested ? 8 : ray_type_sizes[(uint8_t)out->tag];
            out->mappable = !out->nested;
            out->payload = WF_D_OFF;
            out->layout = 'D';
            e = out->anymap ? wf_any_count(&out->count, fsz - WF_D_OFF)
                            : wf_count(&out->count, fsz - WF_D_OFF, esz, out->disk_attr);
            if (!e && out->mappable) out->tail = fsz - WF_D_OFF - (size_t)out->count * esz;
            return e;
        }
        const uint8_t* nul = (const uint8_t*)memchr(buf + WF_D_NAME, 0,
                                                    WF_D_DESC - WF_D_NAME);
        if (!nul || nul == buf + WF_D_NAME) return q_err(QE_CORRUPT);
        size_t nn = (size_t)(nul - (buf + WF_D_NAME));
        if (nn >= sizeof out->domain || !wf_leaf_name((const char*)buf + WF_D_NAME, nn)) return q_err(QE_CORRUPT);
        memcpy(out->domain, buf + WF_D_NAME, nn);
        out->is_enum = 1;
        out->mappable = 1;
        out->payload = WF_D_OFF;
        out->layout = 'D';
        out->tag = RAY_SYM;
        out->disk_attr = desc[3];
        out->count = wf_i64(desc + 8);
        ray_t* e = wf_count(&out->count, fsz - WF_D_OFF, 8, desc[3]);
        if (!e) out->tail = fsz - WF_D_OFF - (size_t)out->count * 8;
        return e;
    }
    case WF_LEGACY: {                       /* payload at 16 like B: mmap serves it */
        ray_t* e = wf_legacy_hdr(buf, got, fsz, &out->tag, &out->count);
        if (e) return e;
        out->mappable = 1;
        out->payload = WF_L_OFF;
        return NULL;
    }
    case WF_DEFER: return q_err(QE_NYI);
    case WF_UNKNOWN: break;
    }
    return q_err(QE_TYPE);
}

ray_t* q_wirefile_probe(ray_t* pathstr, q_wf_colhdr* out, int exact) {
    memset(out, 0, sizeof *out);
    out->count = -1;
    const char* p = ray_str_ptr(pathstr);
    ray_t* refused = q_io_guard(p, ray_str_len(pathstr));
    if (refused) return refused;
    struct stat st;
    if (stat(p, &st) != 0) return q_err_os(p, ray_str_len(pathstr));
    if (!S_ISREG(st.st_mode)) return q_err(QE_CORRUPT);
    size_t fsz = (size_t)st.st_size;
    uint8_t buf[WF_D_OFF];
    /* Read directly into the prefix buffer. As with fread, keep a short prefix on EOF or error.
     * Retain the separate read-only open: a later append rechecks the path and write access. */
    int fd = open(p, O_RDONLY | O_BINARY | O_CLOEXEC);
    if (fd < 0) return q_err_os(p, ray_str_len(pathstr));
    size_t got = 0;
    while (got < sizeof buf) {
        ssize_t r = read(fd, buf + got, sizeof buf - got);
        if (r <= 0) break;
        got += (size_t)r;
    }
    /* A populated zero-count list is a valid log. A splay needs its actual
     * length to validate sibling columns and avoid retyping it as empty. */
    if (exact && fsz > WF_A_OFF && got >= WF_A_OFF && wf_sniff(buf, got) == WF_A &&
        buf[2] == RAY_LIST && !wf_u32(buf + 4)) {
        ray_t* items = q_log_records_fd(fd, (int64_t)fsz, 1);
        close(fd);
        if (!items || RAY_IS_ERR(items)) return items ? items : q_err(QE_OOM);
        out->count = items->i64;
        ray_release(items);
        return NULL;
    }
    close(fd);
    if (got < 2) return q_err(QE_CORRUPT);
    if (q_io_zip_magic(buf, got)) {
        /* container: inflate BLOCK 0 alone — the inner header (its zeroed
         * counts derived back from the plain length) costs one block */
        out->zipped = 1;
        q_io_zipmap_t zm;
        ray_t* e = q_io_zip_open(pathstr, &zm);
        if (e) return e;
        if ((uint64_t)zm.uncompressed > SIZE_MAX) { q_io_zipmap_free(&zm); return q_err(QE_OOM); }
        size_t b0 = (size_t)(zm.uncompressed < zm.block_size ? zm.uncompressed
                                                             : zm.block_size);
        uint8_t* plain = (uint8_t*)malloc(b0 ? b0 : 1);
        if (!plain) { q_io_zipmap_free(&zm); return q_err(QE_OOM); }
        e = q_io_zip_block(pathstr, &zm, 0, plain, b0);
        if (!e)
            e = wf_probe_classify(plain, b0, (size_t)zm.uncompressed, 1, out);
        free(plain);
        q_io_zipmap_free(&zm);
        return e;
    }
    return wf_probe_classify(buf, got, fsz, 0, out);
}

/* exactly `len` bytes at `off`, or 'corrupt: a header that promised them */
static ray_t* wf_exact(ray_t* path, int64_t off, int64_t len) {
    ray_t* b = q_io_read_slice(path, off, len, NULL);
    if (b && !RAY_IS_ERR(b) && q_count(b) != len) { ray_release(b); return q_err(QE_CORRUPT); }
    return b ? b : q_err(QE_IO);
}

static ray_t* wf_nested_slice(ray_t* path, const q_wf_colhdr* h, int64_t lo, int64_t n) {
    int64_t first = lo ? lo - 1 : 0;                    /* row lo starts where row lo-1 ends */
    ray_t* off = wf_exact(path, h->payload + 8 * first, 8 * (lo + n - first));
    if (RAY_IS_ERR(off)) return off;
    const uint8_t* o = (const uint8_t*)ray_data(off);
    int64_t prev = lo ? wf_i64(o) : 0, end = wf_i64(o + 8 * (lo + n - first - 1));
    uint8_t w = ray_type_sizes[(uint8_t)h->tag];
    int sane = prev >= 0 && end >= prev && end <= INT64_MAX / w;
    ray_t* cp = sane ? wf_join(ray_str_ptr(path), ray_str_len(path), "#", 1) : NULL;
    ray_t* data = cp ? wf_exact(cp, prev * w, (end - prev) * w) : q_err(QE_CORRUPT);
    if (cp) ray_release(cp);
    ray_t* out = RAY_IS_ERR(data) ? data
               : wf_nested_rows(h->tag, (const uint8_t*)ray_data(data), prev, end - prev, o + 8 * (lo - first), n);
    if (!RAY_IS_ERR(data)) ray_release(data);
    ray_release(off);
    return out;
}

/* Rows [lo, lo+n) of the column file the probe described as *h, reading those rows' bytes and no others: a nested
 * column's offsets for them and the companion span they name, a fixed-width or enum column's cells; of a container,
 * the blocks those bytes lie in.  NULL where a row has no address the header gives — an anymap, a file written as one
 * serialized value, an attributed column (its letter is the whole column's) — or the rows are not all there: the
 * caller reads the column whole.  Else an owned plain heap value (no map mark, no attribute), or a RAY_ERROR. */
ray_t* q_wirefile_read_rows(ray_t* pathstr, const q_wf_colhdr* h, int64_t lo, int64_t n) {
    if (h->anymap || h->disk_attr || !h->payload || lo < 0 || n < 0 || h->count < 0 || lo > h->count - n) return NULL;
    if (h->nested) return n ? wf_nested_slice(pathstr, h, lo, n) : ray_list_new(0);
    uint8_t w = h->is_enum ? (h->mappable ? 8 : 4) : ray_type_sizes[(uint8_t)h->tag];
    ray_t* b = wf_exact(pathstr, h->payload + lo * w, n * w);
    if (RAY_IS_ERR(b)) return b;
    const uint8_t* p = (const uint8_t*)ray_data(b);
    ray_t* out = h->is_enum ? q_enum_from_indices(ray_sym_intern_runtime(h->domain, strlen(h->domain)), p, n, w)
                            : q_wire_fixed_vec(h->tag, p, n, 0);
    ray_release(b);
    return out;
}

/* Through the byte core, so a kxzip container is judged by the header it holds. */
int q_wirefile_is_data(const char* path) {
    ray_t* ps = ray_str(path, strlen(path));
    if (!ps || RAY_IS_ERR(ps)) { if (ps) ray_error_free(ps); return 0; }
    ray_t* head = q_io_read_slice(ps, 0, 2, NULL);
    ray_release(ps);
    if (!head) return 0;
    if (RAY_IS_ERR(head)) { ray_error_free(head); return 0; }
    int r = wf_sniff((const uint8_t*)ray_data(head), (size_t)q_count(head)) != WF_UNKNOWN;
    ray_release(head);
    return r;
}

/* ---- the writer --------------------------------------------------------- */

#define WF_A_MAGIC 2   /* the `ff 01` before the -8! payload */

#define WF_PART_MUL  0x9E3779B1u
#define WF_PART_HMAX ((size_t)1 << 21)

/* THE p# write gate: the cases whose trailer bytes follow from kdb's own files without a guess
 * (git show b3cb3bcae:actionable-plans/2026-11-09-kdb-format-findings.md Q1).  Past 2^21 slots a 32-bit and
 * a 64-bit product pick different slots, and outside 0..2^32 a value's high word may enter the hash; every sampled
 * value is small and non-negative.  kdb trusts the trailer, so an unproven one is not written.  Widening by element
 * type is this predicate alone. */
static int wf_parted_proven(uint8_t disk, size_t h, int64_t lo, int64_t hi) {
    return (disk == RAY_I64 || disk == WF_ENUM_TYPE) && h <= WF_PART_HMAX && lo >= 0 && hi <= (int64_t)UINT32_MAX;
}

/* Signed as the reader's adopt takes a trailer key (q_attr_parted_adopt). */
static int64_t wf_cell(const uint8_t* cells, uint8_t w, int64_t i) {
    int64_t k = 0;
    memcpy(&k, cells + (size_t)i * w, w);
    return w == 2 ? (int16_t)k : w == 4 ? (int32_t)k : k;
}

/* kdb's allocator size class of an embedded vector: the power of two that holds it, less 4. */
static uint8_t wf_size_class(size_t bytes) {
    uint8_t m = 0;
    while (((size_t)16 << m) < bytes) m++;
    return m;
}

/* A p# column's index trailer (wf_parted_at): the distinct values in first-occurrence order, kdb's hash over them
 * (linear probe, -1 empty), the group starts and the row count.  The bytes kdb leaves unwritten are zero, as most of
 * its writers leave them.  *out stays NULL where the gate declines, or a value returns after its run ended: the column is
 * then written unattributed. */
static ray_t* wf_parted_build(const uint8_t* cells, uint8_t w, int64_t count, char layout, uint8_t disk,
                              uint8_t** out, size_t* len) {
    int64_t n = 0, lo = 0, hi = 0;
    if (!wf_parted_proven(disk, 0, 0, 0)) return NULL;   /* the type alone: no scan of a column it cannot pass */
    for (int64_t i = 0; i < count; i++) {
        int64_t k = wf_cell(cells, w, i);
        if (i && k == wf_cell(cells, w, i - 1)) continue;
        if (!n || k < lo) lo = k;
        if (!n || k > hi) hi = k;
        n++;
    }
    wf_parted_geom g = wf_parted_at(layout, w, count, n);
    if (!wf_parted_proven(disk, g.h, lo, hi)) return NULL;
    uint8_t* t = (uint8_t*)calloc(1, g.len);
    if (!t) return q_err(QE_OOM);
    memset(t + g.hash, 0xff, 8 * g.h);
    int64_t j = 0;
    for (int64_t i = 0; i < count; i++) {
        int64_t k = wf_cell(cells, w, i);
        if (i && k == wf_cell(cells, w, i - 1)) continue;
        size_t s = (size_t)(((uint64_t)k * WF_PART_MUL) >> 11) & (g.h - 1);
        for (int64_t at; (at = wf_i64(t + g.hash + 8 * s)) >= 0; s = (s + 1) & (g.h - 1))
            if (wf_cell(t + g.keys, w, at) == k) { free(t); return NULL; }
        wf_set_i64(t + g.hash + 8 * s, j);
        memcpy(t + g.keys + (size_t)j * w, cells + (size_t)i * w, w);
        wf_set_i64(t + g.starts + 8 * j++, i);
    }
    wf_set_i64(t + g.starts + 8 * n, count);
    t[g.hdr1] = wf_size_class(g.hdr2 - g.hdr1);
    t[g.hdr1 + 2] = disk;
    t[g.hdr1 + 3] = 2;
    wf_set_i64(t + g.hdr1 + 8, n);
    t[g.hdr2] = wf_size_class(g.len - g.hdr2);
    t[g.hdr2 + 2] = RAY_I64;
    wf_set_i64(t + g.hdr2 + 8, n + 1);
    *out = t;
    *len = g.len;
    return NULL;
}

/* A column file's image in *img (malloc'd): `off` header bytes, zero but for the 16-byte descriptor that ends them
 * (type, attribute, count), then v's cells, then a p# column's index trailer where the gate proves it.  The
 * attribute byte is TRANSLATED from the letter, never copied: rayforce's `attrs` bits collide with kdb's disk
 * encoding (0=none 1=s 2=u 3=p 4=g).  `s` is the byte alone; u and g carry an index no kdb file has shown, and drop.
 * THE COUNT LAW (every image builder here): a column file with attr 0 or 1 carries header count 0, as a current kdb
 * writes it — the reader takes the count from the payload length.  A p# column keeps its true count, which is what
 * tells its elements from its trailer; so do a nested column's offsets (disk 77+n): every kdb-written one does
 * (74/74). */
static ray_t* wf_col_image(ray_t* v, uint8_t disk, size_t off, char letter, uint8_t** img, size_t* total) {
    int64_t n = q_count(v);
    int nested = disk > WF_NEST_BIAS;
    size_t esz = nested || disk == WF_ENUM_TYPE ? 8 : ray_type_sizes[disk], tlen = 0;
    if (n < 0 || (uint64_t)n > (SIZE_MAX - off) / esz) return q_err(QE_LIMIT);
    uint8_t* trail = NULL;
    ray_t* e = letter != 'p' ? NULL : wf_parted_build((const uint8_t*)ray_data(v), (uint8_t)esz, n,
                                                      off == WF_D_OFF ? 'D' : 'B', disk, &trail, &tlen);
    if (e) return e;
    *total = off + (size_t)n * esz + tlen;
    uint8_t* buf = (uint8_t*)calloc(1, *total);
    if (!buf) { free(trail); return q_err(QE_OOM); }
    uint8_t* desc = buf + off - 16;
    desc[2] = disk;
    desc[3] = trail ? 3 : letter == 's' ? 1 : 0;
    if (nested || trail) wf_set_i64(desc + 8, n);
    if (n) memcpy(buf + off, ray_data(v), (size_t)n * esz);
    if (trail) memcpy(buf + *total - tlen, trail, tlen);
    free(trail);
    *img = buf;
    return NULL;
}

static ray_t* wf_write_b(ray_t* x, uint8_t disk) {
    uint8_t* buf = NULL;
    size_t total = 0;
    ray_t* e = wf_col_image(x, disk, WF_B_OFF, disk > WF_NEST_BIAS ? 0 : q_attr_letter(x), &buf, &total);
    if (e) return e;
    buf[0] = 0xfe;
    buf[1] = 0x20;
    ray_t* s = ray_str((const char*)buf, total);
    free(buf);
    return s ? s : q_err(QE_OOM);
}

/* `ff 01` then the -8! body — the grammar q_wire.c puts on a socket, with two departures.  A symbol vector AS THE
 * FILE (`.d`, a db `sym`, a top-level `set`) is a column file under the count law; one nested in an object keeps its
 * wire count.  A table's enum column keeps its domain — only a table: kdb's bytes for an enum in any other image are
 * unwitnessed, and a shape A list file is a log that `-11!` replays as messages. */
static ray_t* wf_write_a(ray_t* x) {
    q_wire_wbuf_t b = { .disk = x->type == RAY_TABLE || q_type_is_keyed(x) };
    if (q_wire_write_obj(&b, x)) {
        ray_t* e = q_wire_wbuf_take_err(&b);
        q_wire_wbuf_free(&b);
        return e;
    }
    uint8_t* buf = (uint8_t*)malloc(WF_A_MAGIC + b.len);
    if (!buf) { q_wire_wbuf_free(&b); return q_err(QE_OOM); }
    buf[0] = 0xff;
    buf[1] = 0x01;
    memcpy(buf + WF_A_MAGIC, b.p, b.len);
    if (b.len >= WF_A_OFF - WF_A_MAGIC && buf[2] == RAY_SYM && buf[3] <= 1) memset(buf + 4, 0, 4);
    ray_t* s = ray_str((const char*)buf, WF_A_MAGIC + b.len);
    free(buf);
    q_wire_wbuf_free(&b);
    return s ? s : q_err(QE_OOM);
}

/* Shape B is for FIXED-WIDTH SIMPLE VECTORS and nothing else, so the choice is
 * exactly wf_simple_tag's allowlist read backwards — one table, both
 * directions.  A tag it declines (RAY_SYM's adaptive width, RAY_SEL/RAY_STR
 * which kdb has no byte for, atoms, lists, dicts, tables) takes shape A. */
static ray_t* wf_write_enum_img(ray_t* pos, const char* dn, size_t dnl, char letter);

/* A shape D page: `fd 20`, and the descriptor `fd flag type` in its last 16 bytes (flag 1 marks an anymap head). */
static void wf_page_d(uint8_t* p, uint8_t flag, uint8_t type) {
    p[0] = 0xfd;
    p[1] = 0x20;
    p[WF_D_DESC] = 0xfd;
    p[WF_D_DESC + 1] = flag;
    p[WF_D_DESC + 2] = type;
}

/* Image for a REFERENCE-shaped column — a 20h enum whose domain is anything
 * but a bound SYMLIST (kb/linking-columns.md; FK enums, links, unbound alike):
 * i64 positions + target-NAME header, no domain file.  The reader stamps the
 * name back and deref/resolution stay lazy.  NULL = symlist-domain (the splay
 * writer decays those into its auto-enumerate arm) or not an enum. */
static ray_t* wf_ref_image(ray_t* x) {
    if (x->type != RAY_ENUM) return NULL;
    int64_t dom = q_enum_domain(x);
    if (q_enum_domain_kind(dom, NULL) == Q_EDOM_SYMLIST) return NULL;
    ray_t* nm = ray_sym_str(dom);
    if (!nm || RAY_IS_ERR(nm)) return nm ? nm : q_err(QE_TYPE);
    ray_t* pos = q_enum_positions(x);
    if (!pos || RAY_IS_ERR(pos)) { ray_release(nm); return pos ? pos : q_err(QE_OOM); }
    ray_t* img = wf_write_enum_img(pos, ray_str_ptr(nm), ray_str_len(nm), q_attr_letter(x));
    ray_release(pos);
    ray_release(nm);
    return img;
}

static ray_t* wf_write_image(ray_t* x) {
    ray_t* ref = wf_ref_image(x);
    if (ref) return ref;
    if (x->type == RAY_ENUM) {
        /* a FLAT write of a symlist-domain 20h keeps the enum SHAPE (positions
         * + domain name) — kx's own on-disk-attribute idiom rewrites a splay
         * column in place ({x set `g#get x}`:t/s, owner speed-trick guide) and
         * a decay to shape-A syms would break the splay it belongs to.  Only
         * the splay DIRECTORY writer re-enumerates (the copy-a-splay idiom). */
        ray_t* nm = ray_sym_str(q_enum_domain(x));           /* borrowed */
        ray_t* pos = q_enum_positions(x);
        if (!pos || RAY_IS_ERR(pos)) return pos ? pos : q_err(QE_OOM);
        ray_t* img = nm ? wf_write_enum_img(pos, ray_str_ptr(nm), ray_str_len(nm), q_attr_letter(x))
                        : q_err(QE_TYPE);
        ray_release(pos);
        return img;
    }
    uint8_t disk = x->type > 0 ? (uint8_t)wf_simple_tag((uint8_t)x->type) : 0;
    return disk ? wf_write_b(x, disk) : wf_write_a(x);
}

/* `.z.zd` (ref/dotz.md): the (lbs;alg;lvl) default `set` applies when no
 * explicit triple names one.  1 when set and 3 int cells, 0 when unset or a dictionary (borrowed into *dic, which a
 * splay reads per column, kdbx ref/dotz.md .z.zd), -1 when malformed: uqf, attested on KDB-X, sees `.z.zd:17 2`
 * refused, never ignored (test_compression_primitives.q:176). */
static int wf_zd(int* lbs, int* alg, int* lvl, ray_t** dic) {
    ray_t* zd = q_env_get(ray_sym_intern_runtime(".z.zd", 5));   /* borrowed */
    if (zd && q_type_is_dict(zd) && dic) *dic = zd;
    if (!zd || Q_IS_GENERIC_NULL(zd) || q_type_is_dict(zd) || !q_count(zd)) return 0;
    if (!q_type_is_int_vec(zd) || q_count(zd) != 3) return -1;
    *lbs = q_io_zip_param(q_type_ivec_get(zd, 0));
    *alg = q_io_zip_param(q_type_ivec_get(zd, 1));
    *lvl = q_io_zip_param(q_type_ivec_get(zd, 2));
    return *alg != 0;
}

#ifdef RAY_OS_WINDOWS
#define wf_lstat stat     /* no symlink to tell apart */
#else
#define wf_lstat lstat
#endif

/* One data file: the image bytes, plain or through the container.  An EXISTING plain file
 * (never a link) with BYTES IN IT is replaced by `ray_file_rename` from a staging name no other writer uses: a
 * live mapping keeps its inode where a truncate-in-place would SIGBUS it, and a
 * failed move leaves the old file whole.  An EMPTY file has no mapped page to
 * protect, so it keeps the direct write with every non-regular target — which is
 * what lets `hopen`'s pre-created 0-byte file take its first append while the
 * handle still holds it.  Windows refuses the move while the target is MAPPED
 * (ref/hdel.md:44); that `'io` is the platform's limit, not ours. */
static ray_t* wf_put(ray_t* path, ray_t* img, int lbs, int alg, int lvl) {
    struct stat st;
    int over = wf_lstat(ray_str_ptr(path), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0;
    ray_t* tmp = NULL;
    if (over) {
        char* nm = q_io_stage_name(ray_str_ptr(path));
        tmp = nm ? ray_str(nm, strlen(nm)) : NULL;
        free(nm);
        if (!tmp) return q_err(QE_OOM);
    }
    ray_t* dst = over ? tmp : path;
    ray_t* bad;
    if (alg > 0)
        bad = q_io_zip_write(dst, (const uint8_t*)ray_str_ptr(img), ray_str_len(img), lbs, alg, lvl);
    else
        bad = q_io_write_all(dst, ray_str_ptr(img), ray_str_len(img));
    if (over) {
        if (!bad && ray_file_rename(ray_str_ptr(tmp), ray_str_ptr(path)) != RAY_OK) bad = q_err(QE_IO);
        if (bad) remove(ray_str_ptr(tmp));
        ray_release(tmp);
    }
    return bad;
}

/* ---- the anymap writer: `set` of a general list (releases/ChangesIn3.6.md#anymap) ----------------------------
 * The reader's grammar written back, transcoded from the value's -8! body so every leaf's bytes are the wire's own.
 * Objects go depth first, a box's slots before its children; a box (list, table, dict) or an attributed or 256+ long
 * vector takes the long header on a 16-byte boundary, any other vector the short one.  A list is arena type 77 under
 * slot tag 0, everything else tag 1.  A symbol is its i32 position in `##`, first use first.  A top-level vector or
 * atom at the same address as the item before it is written once (ref/get.md:130); a box is written again, since
 * the reader charges each reuse of one in full. */
typedef struct {
    const uint8_t* p;
    size_t   n, at;             /* the -8! body, read front to back */
    uint8_t* a;
    size_t   len, cap;          /* arena bytes being written */
    int64_t  base;              /* offset of a[0] relative to the first byte AFTER the arena page */
    int64_t* slots;             /* one slot for each new row */
    int64_t* sym;               /* each symbol's id in arena order, and where its position goes */
    size_t*  symat;
    size_t   nsym, symcap;
    int      depth, oom;
} wf_am_t;

static size_t wf_am_room(wf_am_t* c, size_t k) {
    if (c->len + k > c->cap) {
        size_t nc = c->cap ? 2 * c->cap : 2 * WF_D_OFF;
        while (nc < c->len + k) nc *= 2;
        uint8_t* na = (uint8_t*)realloc(c->a, nc);
        if (!na) { c->oom = 1; return SIZE_MAX; }
        c->a = na;
        c->cap = nc;
    }
    if (k) memset(c->a + c->len, 0, k);
    c->len += k;
    return c->len - k;
}

/* A NUL-terminated name off the body, recorded and left as a zero i32 at `o` until the domain is known. */
static int wf_am_name(wf_am_t* c, size_t o) {
    const uint8_t* s = c->p + c->at;
    const uint8_t* nul = (const uint8_t*)memchr(s, 0, c->n - c->at);
    if (!nul) return 1;
    c->at += (size_t)(nul - s) + 1;
    if (c->nsym == c->symcap) {
        size_t nc = c->symcap ? 2 * c->symcap : 64;
        int64_t* ns = (int64_t*)realloc(c->sym, nc * sizeof *ns);
        if (ns) c->sym = ns;
        size_t* na = ns ? (size_t*)realloc(c->symat, nc * sizeof *na) : NULL;
        if (na) c->symat = na;
        if (!ns || !na) { c->oom = 1; return 1; }
        c->symcap = nc;
    }
    c->sym[c->nsym] = ray_sym_intern_runtime((const char*)s, (size_t)(nul - s));
    c->symat[c->nsym++] = o;
    return 0;
}

static size_t wf_am_long(wf_am_t* c, int t, uint8_t attr, int64_t n, size_t body) {
    size_t pad = (16 - (c->base + (int64_t)c->len) % 16) % 16;
    if (wf_am_room(c, pad) == SIZE_MAX) return SIZE_MAX;
    size_t o = wf_am_room(c, 16 + body);
    if (o == SIZE_MAX) return o;
    c->a[o] = WF_ANY_LONG;
    c->a[o + 2] = (uint8_t)t;
    c->a[o + 3] = attr;
    c->a[o + 4] = 1;
    wf_set_i64(c->a + o + 8, n);
    return o;
}

static int wf_am_obj(wf_am_t* c, int64_t* slot);

/* No deeper than the reader descends; a table's second slot must be its column list (tag 0), which a splay the wire
 * sends by name has not got. */
static int wf_am_box(wf_am_t* c, int t, int64_t n, int64_t* slot) {
    size_t o = ++c->depth < WF_ANY_DEPTH ? wf_am_long(c, t, 0, n, 8 * (size_t)n) : SIZE_MAX;
    if (o == SIZE_MAX) return 1;
    for (int64_t i = 0; i < n; i++) {
        int64_t s;
        if (wf_am_obj(c, &s) || (t == WF_ANY_TABLE && i && s >> 56)) return 1;
        wf_set_i64(c->a + o + 16 + 8 * i, s);
    }
    c->depth--;
    *slot = ((int64_t)(t != WF_NEST_BIAS) << 56) | (c->base + (int64_t)o);
    return 0;
}

/* n cells of type t off the body to arena offset d: the wire's own bytes, a symbol's name recorded for `##`. */
static int wf_am_cells(wf_am_t* c, size_t d, int t, int64_t n, size_t w) {
    for (int64_t i = 0; t == RAY_SYM && i < n; i++)
        if (wf_am_name(c, d + 4 * (size_t)i)) return 1;
    if (t == RAY_SYM) return 0;
    if ((size_t)n * w > c->n - c->at) return 1;
    memcpy(c->a + d, c->p + c->at, (size_t)n * w);
    c->at += (size_t)n * w;
    return 0;
}

static int wf_am_vec(wf_am_t* c, int t, uint8_t attr, int64_t n, int64_t* slot) {
    size_t w = wf_any_width(t);
    int sh = n < 256 && !attr;
    size_t o = !w ? SIZE_MAX : sh ? wf_am_room(c, 2 + (size_t)n * w) : wf_am_long(c, t, attr, n, (size_t)n * w);
    if (o == SIZE_MAX) return 1;
    if (sh) {
        c->a[o] = (uint8_t)(0x80 | (t - 1));
        c->a[o + 1] = (uint8_t)n;
    }
    *slot = ((int64_t)1 << 56) | (c->base + (int64_t)o);
    return wf_am_cells(c, o + (sh ? 2 : 16), t, n, w);
}

static int wf_am_atom(wf_am_t* c, int t, int64_t* slot) {
    size_t w = wf_any_width(t);
    size_t o = w ? wf_am_room(c, 1 + w) : SIZE_MAX;
    if (o == SIZE_MAX) return 1;
    c->a[o] = (uint8_t)(0x7f - t);
    *slot = ((int64_t)1 << 56) | (c->base + (int64_t)o);
    return wf_am_cells(c, o + 1, t, 1, w);
}

/* 1 for a form the grammar has not got (an enum, a function, a sorted dict ...), or out of memory (c->oom). */
static int wf_am_obj(wf_am_t* c, int64_t* slot) {
    if (c->at >= c->n) return 1;
    int t = (int8_t)c->p[c->at++];
    if (t < 0) return wf_am_atom(c, -t, slot);
    if (t == WF_ANY_TABLE) {     /* 98 attr, then the column dict: its two halves, at least one name, are the slots */
        int32_t nc = 0;
        if (c->n - c->at >= 8) memcpy(&nc, c->p + c->at + 4, 4);
        if (nc <= 0 || c->p[c->at] || c->p[c->at + 1] != RAY_DICT || c->p[c->at + 2] != RAY_SYM) return 1;
        c->at += 2;
    }
    if (t == WF_ANY_TABLE || t == RAY_DICT) return wf_am_box(c, t, 2, slot);
    if (c->n - c->at < 5) return 1;
    uint8_t attr = c->p[c->at];
    int32_t n;
    memcpy(&n, c->p + c->at + 1, 4);
    c->at += 5;
    if (n < 0) return 1;
    if (t == RAY_LIST) return attr ? 1 : wf_am_box(c, WF_NEST_BIAS, n, slot);
    return wf_am_vec(c, t, attr, n, slot);
}

/* The symbols' `##` domain, first use first, and each one's position patched into the arena. */
static ray_t* wf_am_domain(wf_am_t* c, ray_t** dom) {
    ray_t* ids = ray_sym_vec_new(RAY_SYM_W64, (int64_t)c->nsym);
    for (size_t i = 0; i < c->nsym && ids && !RAY_IS_ERR(ids); i++) ids = ray_vec_append(ids, &c->sym[i]);
    if (!ids || RAY_IS_ERR(ids)) return ids ? ids : q_err(QE_OOM);
    ray_t* distinct = q_registry_lookup_name("distinct", 8, Q_MONADIC);
    ray_t* d = distinct ? q_eval_apply_value(distinct, &ids, 1) : q_err(QE_TYPE);
    ray_t* pos = d && !RAY_IS_ERR(d) ? q_search_find(d, ids) : NULL;
    ray_release(ids);
    if (!d || RAY_IS_ERR(d)) return d ? d : q_err(QE_OOM);
    if (!pos || RAY_IS_ERR(pos)) { ray_release(d); return pos ? pos : q_err(QE_OOM); }
    for (size_t i = 0; i < c->nsym; i++) {
        int32_t k = (int32_t)((const int64_t*)ray_data(pos))[i];
        memcpy(c->a + c->symat[i], &k, 4);
    }
    ray_release(pos);
    *dom = d;
    return NULL;
}

static void wf_am_free(wf_am_t* c) {
    free(c->slots);
    free(c->a);
    free(c->sym);
    free(c->symat);
}

/* Encode a new arena (base = -page size) or just its suffix (base = old payload length).
 * A suffix accepts fixed-width vectors only. It never needs to touch the ## symbol domain. */
static int wf_am_encode(ray_t* x, int64_t base, wf_am_t* out, ray_t** bad) {
    int64_t n = q_count(x);
    q_wire_wbuf_t b = { 0 };
    int32_t cnt = -1;
    if (q_wire_write_obj(&b, x)) {
        *bad = q_wire_wbuf_take_err(&b);
        q_wire_wbuf_free(&b);
        return 0;
    }
    if (b.len >= 6 && b.p[0] == RAY_LIST && !b.p[1]) memcpy(&cnt, b.p + 2, 4);
    wf_am_t c = { .base = base, .p = b.p, .n = b.len, .at = 6 };
    int64_t* slots = cnt == n ? (int64_t*)malloc((size_t)n * sizeof *slots) : NULL;
    c.slots = slots;
    c.oom = cnt == n && !slots;
    int suffix = base >= 0;
    int skip = !slots || (!suffix && wf_am_room(&c, WF_D_OFF) == SIZE_MAX);
    ray_t** items = x->type == RAY_LIST ? (ray_t**)ray_data(x) : NULL;
    for (int64_t i = 0; i < n && !skip; i++) {
        if (suffix && (c.at >= c.n || !wf_simple_tag(c.p[c.at]))) { skip = 1; break; }
        size_t len = c.len, nsym = c.nsym;
        if ((skip = wf_am_obj(&c, &slots[i])) || !i || !items || items[i] != items[i - 1]) continue;
        if (!suffix) {
            const uint8_t* o = c.a + WF_D_OFF + (slots[i] & WF_ANY_OFF);
            if (o[0] == WF_ANY_LONG && o[2] >= WF_NEST_BIAS) continue;
        }
        c.len = len;
        c.nsym = nsym;
        slots[i] = slots[i - 1];
    }
    q_wire_wbuf_free(&b);
    c.p = NULL;
    *out = c;
    *bad = c.oom ? q_err(QE_OOM) : NULL;
    return !skip;
}

/* The trio for a non-empty general list x: 1 when it is written (or *bad), 0 when x is not one or holds a form the
 * grammar has not got — the caller writes shape A, as for an empty list (a tickerplant log starts as one). */
static int wf_write_anymap(ray_t* path, ray_t* x, int lbs, int alg, int lvl, ray_t** bad) {
    int64_t n = q_count(x);
    if ((x->type != RAY_LIST && x->type != RAY_STR) || n <= 0) return 0;
    wf_am_t c = { 0 };
    int ok = wf_am_encode(x, -(int64_t)WF_D_OFF, &c, bad);
    ray_t* dom = NULL;
    struct stat st;
    if (ok && c.nsym) *bad = wf_am_domain(&c, &dom);
    if (ok && !*bad) {
        wf_page_d(c.a, 0, RAY_BYTE_ONLY);
        uint8_t* h = (uint8_t*)calloc(1, WF_D_OFF + (size_t)n * 8);
        if (h) {
            wf_page_d(h, 1, WF_NEST_BIAS);
            memcpy(h + WF_D_OFF, c.slots, (size_t)n * 8);
        }
        ray_t* head = h ? ray_str((const char*)h, WF_D_OFF + (size_t)n * 8) : NULL;
        ray_t* arena = ray_str((const char*)c.a, c.len);
        ray_t* sp = wf_join(ray_str_ptr(path), ray_str_len(path), "##", 2);
        ray_t* ap = wf_join(ray_str_ptr(path), ray_str_len(path), "#", 1);
        ray_t* syms = dom ? wf_write_image(dom) : NULL;
        if (syms && RAY_IS_ERR(syms)) { *bad = syms; syms = NULL; }
        else if (!head || RAY_IS_ERR(head) || !arena || RAY_IS_ERR(arena) || !sp || !ap) *bad = q_err(QE_OOM);
        else if (syms) *bad = wf_put(sp, syms, lbs, alg, lvl);
        else if (wf_lstat(ray_str_ptr(sp), &st) == 0 && S_ISREG(st.st_mode))
            remove(ray_str_ptr(sp));                 /* a stale domain would outlive the arena it named */
        if (!*bad) *bad = wf_put(ap, arena, lbs, alg, lvl);
        if (!*bad) *bad = wf_put(path, head, lbs, alg, lvl);   /* the head last: it names the arena */
        ray_t* own[] = { head, arena, sp, ap, syms };
        for (size_t i = 0; i < sizeof own / sizeof *own; i++)
            if (own[i] && !RAY_IS_ERR(own[i])) ray_release(own[i]);
        free(h);
    }
    if (dom) ray_release(dom);
    wf_am_free(&c);
    return ok || *bad;
}

static ray_t* wf_write_flat_path(ray_t* path, ray_t* y, int lbs, int alg, int lvl) {
    ray_retain(y);
    y = q_eval_apply_concrete(y);              /* storage boundary: no lazy on disk */
    int zd = alg < 0 ? wf_zd(&lbs, &alg, &lvl, NULL) : 1;
    if (zd < 0) { ray_release(y); return q_err(QE_TYPE); }
    if (!zd) alg = 0;
    ray_t* bad = NULL;
    ray_t* img = wf_write_anymap(path, y, lbs, alg, lvl, &bad) ? NULL : wf_write_image(y);
    ray_release(y);
    if (bad || !img) return bad;
    if (RAY_IS_ERR(img)) return img;
    bad = wf_put(path, img, lbs, alg, lvl);
    ray_release(img);
    return bad;
}

static ray_t* wf_write_flat(ray_t* x, ray_t* y, int lbs, int alg, int lvl) {
    ray_t* path = q_io_file_path(x);
    if (!path) return NULL;
    ray_t* bad = q_io_guard_write(ray_str_ptr(path), ray_str_len(path));
    if (!bad) bad = wf_write_flat_path(path, y, lbs, alg, lvl);
    ray_release(path);
    if (bad) return bad;
    ray_retain(x);
    return x;
}

/* ---- the flat-append primitive (one kernel, three doors) ----------------
 * `:f upsert y, .[`:f;();,;y] and file-handle apply all land here (the
 * ref/amend.md Amend Entire law: .[d;();v;y] <=> v[d;y], so append is read
 * -> `,` -> write, with the shape-B in-place arm as its optimization —
 * kb/performance-tips.md:151).  A typed target takes only its own element
 * type; only an untyped shape-A list/atom file delegates to the join home. */

/* Bytes at EOF followed by an optional header patch: a general list's count, a nested column's count
 * or a cleared attribute. A tear leaves a partial element ('corrupt on read) or a shape-A tail -11!(-2;x)
 * names. Best-effort ordering, like every writer here (no fsync). */
static ray_t* wf_append_bytes(ray_t* path, const void* p, size_t n, long coff, const void* cnt, size_t cw) {
    FILE* fp = q_io_fopen(ray_str_ptr(path), "r+b");
    if (!fp) return q_err_os(ray_str_ptr(path), ray_str_len(path));
#ifdef __GLIBC__
    /* glibc's buffered seeks to EOF and the shape-A count can read both pages for each record.
     * If setvbuf fails the original buffered write still works. */
    if (cw == sizeof(int32_t)) setvbuf(fp, NULL, _IONBF, 0);
#endif
    int bad = fseek(fp, 0, SEEK_END) != 0 || q_io_fwrite(fp, p, n) != 0;
    if (!bad && cw) bad = fflush(fp) != 0 || fseek(fp, coff, SEEK_SET) != 0 || fwrite(cnt, cw, 1, fp) != 1;
    if (fclose(fp) != 0) bad = 1;
    return bad ? q_err(QE_IO) : NULL;
}

#ifndef RAY_OS_WINDOWS
static int wf_log_header(int fd) {
    uint8_t hdr[WF_A_OFF];
    return !q_io_pread_all(fd, hdr, sizeof hdr, 0) && wf_sniff(hdr, sizeof hdr) == WF_A &&
           hdr[2] == RAY_LIST && !hdr[3] && !wf_u32(hdr + 4);
}

#endif

/* A descriptor may still name a retired file. Check after serialization,
 * at the point where a path append would reopen the file. */
static int wf_log_current(int fd, const char* path) {
#ifdef RAY_OS_WINDOWS
    return 0;   /* CRT st_ino cannot distinguish files */
#else
    struct stat a, b;
    return fstat(fd, &a) == 0 && stat(path, &b) == 0 && S_ISREG(a.st_mode) &&
           a.st_dev == b.st_dev && a.st_ino == b.st_ino && !access(path, R_OK | W_OK) && wf_log_header(fd);
#endif
}

/* Append serialized items at EOF. A handle to a zero-count plain list
 * leaves that count alone (test/data/kdb/tplog.tsv, uqfTradeLog). Path
 * appends and counted files keep the four-byte patch. */
static ray_t* wf_append_a_list(ray_t* path, ray_t* y, int64_t count, int* fd) {
    int items = y->type == RAY_LIST || ray_is_vec(y) || y->type == RAY_ENUM;
    int64_t n = items ? q_count(y) : 1;
    ray_t* bad = count < 0 || n > INT32_MAX - count ? q_err(QE_LIMIT) : NULL;
    q_wire_wbuf_t b = {0};
    for (int64_t i = 0; !bad && i < n; i++) {
        ray_t* it = items ? q_index_elem_at(y, i) : (ray_retain(y), y);
        if (!it || RAY_IS_ERR(it)) { bad = it ? it : q_err(QE_OOM); break; }
        int rc = q_wire_write_obj(&b, it);
        ray_release(it);
        if (rc) bad = q_wire_wbuf_take_err(&b);
    }
    if (fd && !wf_log_current(*fd, ray_str_ptr(path))) {
        /* Even a serialization error belongs to the old file's format.
         * Decline before the first write. Never retry a partial write. */
        if (bad) { ray_error_free(bad); q_err_drop(); bad = NULL; }
        *fd = -1;
    } else if (!bad && fd) {
        if (q_io_write_fd(*fd, b.p, b.len) < 0) bad = q_err(QE_IO);
    } else if (!bad) {
        int32_t nc = (int32_t)(count + n);
        bad = wf_append_bytes(path, b.p, b.len, 4, &nc, 4);
    }
    q_wire_wbuf_free(&b);
    return bad;
}

/* y's names (a symbol atom or vector), each NUL-terminated, as one owned buffer: what a shape-A symbol file holds
 * after its header.  NULL on OOM. */
static uint8_t* wf_sym_bytes(ray_t* y, size_t* total) {
    int64_t n = y->type == -RAY_SYM ? 1 : q_count(y);
    *total = 0;
    for (int64_t i = 0; i < n; i++) {
        ray_t* nm = ray_sym_str(y->type == -RAY_SYM ? y->i64 : ray_vec_get_sym_id(y, i));   /* borrowed */
        *total += (nm ? ray_str_len(nm) : 0) + 1;
    }
    uint8_t* buf = (uint8_t*)malloc(*total ? *total : 1);
    uint8_t* w = buf;
    for (int64_t i = 0; buf && i < n; i++) {
        ray_t* nm = ray_sym_str(y->type == -RAY_SYM ? y->i64 : ray_vec_get_sym_id(y, i));
        size_t l = nm ? ray_str_len(nm) : 0;
        memcpy(w, nm ? ray_str_ptr(nm) : "", l);
        w += l;
        *w++ = 0;
    }
    return buf;
}

/* Shape-A sym file: the names at EOF, ONE buffer/ONE write (no torn
 * half-symbol), header count untouched — advisory, the reader scans to EOF. */
static ray_t* wf_append_syms(ray_t* path, ray_t* y) {
    size_t total = 0;
    uint8_t* buf = wf_sym_bytes(y, &total);
    if (!buf) return q_err(QE_OOM);
    FILE* fp = q_io_fopen(ray_str_ptr(path), "ab");
    int bad = !fp || fwrite(buf, 1, total, fp) != total;
    if (fp && fclose(fp) != 0) bad = 1;
    free(buf);
    return bad ? q_err(QE_IO) : NULL;
}

/* read -> join -> rewrite (`,` on a vector, `upsert` on a serialized table: the row law, ref/upsert.md:32); a
 * container is rewritten with its own parameters
 * (alg 0 goes through (2;0), whose never-paying deflate re-emits the alg-0
 * wrapper), a plain file stays plain — `.z.zd` never applies to a rewrite.  A nested column stays a nested column,
 * its `#` arena rewritten beside it. */
static ray_t* wf_append_rewrite(ray_t* path, ray_t* y, const q_wf_colhdr* h) {
    ray_t* old = wf_read_path(path, 1);
    if (!old || RAY_IS_ERR(old)) return old ? old : q_err(QE_IO);
    if (old->type == RAY_DICT && !q_type_is_keyed(old)) { ray_release(old); return q_err(QE_TYPE); }
    int tbl = old->type == RAY_TABLE || q_type_is_keyed(old);
    ray_t* join = tbl ? q_registry_lookup_name("upsert", 6, Q_DYADIC) : q_registry_lookup_name(",", 1, Q_DYADIC);
    if (!join) { ray_release(old); return q_err(QE_TYPE); }
    ray_t* args[2] = { old, y };
    ray_t* joined = q_eval_apply_concrete(q_eval_apply_value(join, args, 2));
    ray_release(old);
    if (!joined || RAY_IS_ERR(joined)) return joined ? joined : q_err(QE_TYPE);
    char jl = q_attr_letter(joined);   /* the in-memory law may keep u/g — disk keeps only s */
    if (jl && jl != 's') {
        ray_t* stripped = q_attr_set_letter(0, joined);   /* `#x — borrows, owned out */
        ray_release(joined);
        if (!stripped || RAY_IS_ERR(stripped)) return stripped ? stripped : q_err(QE_OOM);
        joined = stripped;
    }
    int lbs = 0, alg = 0, lvl = 0;
    if (h->zipped) {
        q_io_zipmap_t zm;
        ray_t* e = q_io_zip_open(path, &zm);
        if (e) { ray_release(joined); return e; }
        int keep = q_io_zip_supported(zm.algorithm);
        alg = keep ? (int)zm.algorithm : 2;
        lvl = keep ? (int)zm.level : 0;
        while ((1LL << lbs) < zm.block_size) lbs++;
        q_io_zipmap_free(&zm);
    }
    ray_t* dompath = NULL;
    ray_t* bad = h->nested && !h->anymap ? wf_write_col(path, joined, NULL, &dompath, lbs, alg, lvl)
                                         : wf_write_flat_path(path, joined, lbs, alg, lvl);
    ray_release(joined);
    return bad;
}

/* Shape C: only a short domain leaves the attribute byte unambiguous (format doc, trap 6).
 * A rewrite would silently promote the column to D. */
static int wf_enum_appendable(const q_wf_colhdr* h) {
    return h->layout == 'D' || (h->layout == 'C' && !h->disk_attr && !h->zipped &&
                                strlen(h->domain) + 1 < WF_C_ATTR);
}

/* The earlier probe chose the append path. Check again under the lock: even the file itself
 * may have changed. Roll back a partial write on this descriptor. A splay has its own multi-column undo. */
static ray_t* wf_append_c(ray_t* path, const char* domain, const q_wire_wbuf_t* b) {
    int fd = q_io_open_locked(ray_str_ptr(path), 0);
    if (fd < 0) return q_err_os(ray_str_ptr(path), ray_str_len(path));
    struct stat st;
    uint8_t head[WF_C_MIN + 8];
    q_wf_colhdr h = {0};
    ray_t* bad = NULL;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || q_io_pread_all(fd, head, sizeof head, 0))
        bad = q_err(QE_IO);
    else if (wf_sniff(head, sizeof head) != WF_C)
        bad = q_err(QE_TYPE);
    else
        bad = wf_probe_classify(head, sizeof head, (size_t)st.st_size, 0, &h);
    if (!bad && (!wf_enum_appendable(&h) || strcmp(domain, h.domain))) bad = q_err(QE_TYPE);
    if (!bad && q_io_write_fd(fd, b->p, b->len))
        bad = q_io_truncate_fd(fd, st.st_size) ? q_err_os(ray_str_ptr(path), ray_str_len(path)) : q_err(QE_IO);
    if (close(fd) && !bad) bad = q_err(QE_IO);
    return bad;
}

/* An enum column file takes positions at EOF and nothing else (ref/upsert.md:135-148) — its domain was extended
 * first, by `?` on the sym file.  An attributed one is read and rewritten whole (kb/file-compression.md:130), and so
 * is a compressed one, with its codec (kdbx file-compression.md:193: the file stays compressed; the user-reported
 * kdb 4.1 differential suite appends to one, where the 3.0 block of kb/file-compression.md:134 is gone).  Only an
 * enum over the file's own domain is taken: a plain symbol or another domain has no evidence either way, and 'type
 * beats writing intern ids. Plain shape C keeps its existing 32-bit width. */
static ray_t* wf_append_enum(ray_t* path, ray_t* y, const q_wf_colhdr* h) {
    if (!wf_enum_appendable(h)) return q_err(QE_NYI);
    if (!q_enum_is(y) || q_enum_domain(y) != ray_sym_intern_runtime(h->domain, strlen(h->domain)))
        return q_err(QE_TYPE);
    if (h->disk_attr || h->zipped) return wf_append_rewrite(path, y, h);
    if (h->layout == 'C') {
        q_wire_wbuf_t b = {0};
        ray_t* bad = q_wire_write_enum32(&b, y) ? q_wire_wbuf_take_err(&b) : wf_append_c(path, h->domain, &b);
        q_wire_wbuf_free(&b);
        return bad;
    }
    ray_t* pos = q_enum_positions(y);
    if (!pos || RAY_IS_ERR(pos)) return pos ? pos : q_err(QE_OOM);
    ray_t* bad = pos->type < 0 ? wf_append_bytes(path, &pos->i64, 8, 0, NULL, 0)
                               : wf_append_bytes(path, ray_data(pos), (size_t)q_count(pos) * 8, 0, NULL, 0);
    ray_release(pos);
    return bad;
}

static ray_t* wf_append_path(ray_t* path, ray_t* y, int fd) {
    if (!y) return q_err(QE_TYPE);
    ray_retain(y);
    y = q_eval_apply_concrete(y);
    if (!y || RAY_IS_ERR(y)) return y ? y : q_err(QE_TYPE);
    /* The append fd is borrowed. Path replacement, an unsupported format
     * or revoked permissions fall through to the usual probe and errors. */
#ifndef RAY_OS_WINDOWS
    if (fd >= 0 && !q_enum_is(y) && wf_log_header(fd)) {
        ray_t* err = wf_append_a_list(path, y, 0, &fd);
        if (err || fd >= 0) { ray_release(y); return err; }
    }
#endif
    struct stat st;
    errno = 0;
    int have = stat(ray_str_ptr(path), &st) == 0;
    if (!have && errno != ENOENT) { ray_release(y); return q_err(QE_IO); }
    if (have && !S_ISREG(st.st_mode)) { ray_release(y); return q_err(QE_TYPE); }
    ray_t* bad;
    if (!have || st.st_size == 0) {   /* write-if-absent, ref/upsert.md:32 (hopen
                                       * pre-creates a 0-byte file); atoms enlist */
        ray_t* v = y->type < 0 ? q_enlist_wrap(&y, 1) : (ray_retain(y), y);
        bad = !v || RAY_IS_ERR(v) ? (v ? v : q_err(QE_OOM))
                                  : wf_write_flat_path(path, v, -1, -1, -1);
        if (v && !RAY_IS_ERR(v) && v != bad) ray_release(v);
        ray_release(y);
        return bad;
    }
    q_wf_colhdr h;
    ray_t* e = q_wirefile_probe(path, &h, 1);
    if (e) { ray_release(y); return e; }
    if (h.anymap || h.is_enum) {                     /* a standalone anymap rewrites its trio */
        bad = h.anymap ? wf_append_rewrite(path, y, &h) : wf_append_enum(path, y, &h);
        ray_release(y);
        return bad;
    }
    if (q_enum_is(y)) {                              /* onto anything else an enum joins as its symbols */
        ray_t* dec = q_enum_decay(y);
        ray_release(y);
        if (!dec || RAY_IS_ERR(dec)) return dec ? dec : q_err(QE_TYPE);
        y = dec;
    }
    if (h.tag && y->type != h.tag && y->type != -h.tag) {
        ray_release(y);
        return q_err(QE_TYPE);        /* a typed file keeps its element type */
    }
    if (!h.zipped && h.tag == RAY_SYM) {
        uint8_t hd[4] = {0};
        FILE* fp = q_io_fopen(ray_str_ptr(path), "rb");
        int plain = fp && fread(hd, 1, 4, fp) == 4 && hd[3] == 0;
        if (fp) fclose(fp);
        bad = plain ? wf_append_syms(path, y) : wf_append_rewrite(path, y, &h);
    } else if (!h.zipped && h.tag == 0 && h.count >= 0) {
        bad = wf_append_a_list(path, y, h.count, NULL);
    } else if (!h.zipped && h.mappable && h.layout == 'B' && !h.is_enum && h.disk_attr == 0 &&
               (int64_t)st.st_size ==
                   WF_B_OFF + h.count * (int64_t)ray_type_sizes[(uint8_t)h.tag]) {
        ray_t* v = y->type < 0 ? q_enlist_wrap(&y, 1) : (ray_retain(y), y);
        bad = !v || RAY_IS_ERR(v) ? (v ? v : q_err(QE_OOM))
                                  : wf_append_bytes(path, ray_data(v),
                                                    (size_t)q_count(v) * ray_type_sizes[(uint8_t)v->type], 0, NULL, 0);
        if (v && !RAY_IS_ERR(v) && v != bad) ray_release(v);
    } else {
        bad = wf_append_rewrite(path, y, &h);
    }
    ray_release(y);
    return bad;
}

ray_t* q_wirefile_append(ray_t* x, ray_t* y) {
    if (q_io_names_dir(x)) {   /* a splay appends per column file (ref/upsert.md:135-150; kdbx intraday-writedown:43) */
        int64_t before, added;
        ray_t* bad = q_wirefile_splay_append(x, y, Q_ROWS_JOIN, 1, &before, &added);
        if (bad) return bad;
        ray_retain(x);
        return x;
    }
    ray_t* path = q_io_file_path(x);
    if (!path) return q_err(QE_TYPE);
    ray_t* bad = q_io_guard_write(ray_str_ptr(path), ray_str_len(path));
    if (!bad) bad = wf_append_path(path, y, -1);
    ray_release(path);
    if (bad) return bad;
    ray_retain(x);
    return x;
}

ray_t* q_wirefile_append_path(ray_t* pathstr, ray_t* y, int fd) {
    ray_t* bad = q_io_guard_write(ray_str_ptr(pathstr), ray_str_len(pathstr));
    return bad ? bad : wf_append_path(pathstr, y, fd);
}

/* ---- the domain-append primitive (enumeration's only trace) ------------- */

/* What the locked descriptor holds: the domain as it is on disk NOW (another process may have grown it), or NULL
 * for an empty file.  A compressed sym file still reads (wp/symfiles.md:360-366); *zipped says it must not grow. */
static ray_t* wf_domain_read(int fd, ray_t** dom, int* zipped) {
    struct stat st;
    *dom = NULL;
    *zipped = 0;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) return q_err(QE_IO);
    size_t len = (size_t)st.st_size, got = 0;
    if (!len) return NULL;
    uint8_t* buf = (uint8_t*)malloc(len);
    if (!buf) return q_err(QE_OOM);
    while (got < len) {
        ssize_t r = read(fd, buf + got, len - got < INT_MAX ? len - got : INT_MAX);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) { free(buf); return q_err(QE_IO); }
        got += (size_t)r;
    }
    ray_t* plain = q_io_unzip(buf, len);             /* NULL: no container */
    *zipped = plain != NULL;
    ray_t* v = !plain ? wf_read_image(buf, len, 0, NULL)
             : RAY_IS_ERR(plain) ? plain
             : wf_read_image((const uint8_t*)ray_data(plain), (size_t)q_count(plain), 1, NULL);
    if (plain && !RAY_IS_ERR(plain)) ray_release(plain);
    free(buf);
    if (RAY_IS_ERR(v)) return v;
    if (v->type != RAY_SYM) { ray_release(v); return q_err(QE_TYPE); }
    *dom = v;
    return NULL;
}

/* symv's positions in `dom` (NULL = empty), and in *fresh the names it lacks, in first-seen order; ` stays out of
 * *fresh (owner 2026-11-15, TorQ intpartbyenum on KDB-X). */
static ray_t* wf_domain_place(ray_t* dom, ray_t* symv, ray_t** fresh, ray_t** positions) {
    int64_t nold = dom ? q_count(dom) : 0;
    int64_t n = q_count(symv);
    /* open-addressed id->position map over the runtime sym ids both sides carry */
    int64_t hcap = 16;
    while (hcap < (nold + n) * 2) hcap <<= 1;
    int64_t* hid = (int64_t*)malloc((size_t)hcap * sizeof(int64_t));
    int64_t* hpos = (int64_t*)malloc((size_t)hcap * sizeof(int64_t));
    ray_t* fr = ray_sym_vec_new(RAY_SYM_W64, n > 0 ? n : 1);
    ray_t* pos = ray_vec_new(RAY_I64, n > 0 ? n : 1);
    int ok = hid && hpos && fr && !RAY_IS_ERR(fr) && pos && !RAY_IS_ERR(pos);
    if (ok) memset(hid, 0xff, (size_t)hcap * sizeof(int64_t));   /* -1 = empty slot */
    for (int64_t i = 0; ok && i < nold; i++) {
        int64_t id = ray_vec_get_sym_id(dom, i);
        int64_t h = (int64_t)((uint64_t)id * 0x9e3779b97f4a7c15ULL >> 1) & (hcap - 1);
        while (hid[h] != -1 && hid[h] != id) h = (h + 1) & (hcap - 1);
        if (hid[h] == -1) { hid[h] = id; hpos[h] = i; }  /* first occurrence wins */
    }
    int64_t next = nold;
    for (int64_t i = 0; ok && i < n; i++) {
        int64_t id = ray_vec_get_sym_id(symv, i);
        int64_t h = (int64_t)((uint64_t)id * 0x9e3779b97f4a7c15ULL >> 1) & (hcap - 1);
        while (hid[h] != -1 && hid[h] != id) h = (h + 1) & (hcap - 1);
        if (hid[h] == -1 && id == 0) {              /* a null the domain lacks is the null position, never a name */
            hid[h] = id; hpos[h] = NULL_I64;
        } else if (hid[h] == -1) {
            hid[h] = id; hpos[h] = next++;
            fr = ray_vec_append(fr, &id);
            if (!fr || RAY_IS_ERR(fr)) { ok = 0; break; }
        }
        pos = ray_vec_append(pos, &hpos[h]);
        ok = pos && !RAY_IS_ERR(pos);
    }
    free(hid); free(hpos);
    if (!ok) {
        if (fr && !RAY_IS_ERR(fr)) ray_release(fr);
        if (pos && !RAY_IS_ERR(pos)) ray_release(pos);
        return q_err(QE_OOM);
    }
    *fresh = fr;
    *positions = pos;
    return NULL;
}

/* Positions of symv's cells in the domain FILE at dompathstr, which grows by the new names alone, appended: no
 * existing byte is rewritten (the advisory header count included — kdb's own appends leave it stale, torq-hdb/sym
 * proves it), so positions already on disk stay true.  ref/enum-extend.md:67-71: open and lock, read, enumerate,
 * append, close — one descriptor throughout.  A file found empty under the lock is written whole, so two creators
 * cannot both lay down a header. */
ray_t* q_wirefile_domain_extend(ray_t* dompathstr, ray_t* symv, ray_t** positions) {
    if (positions) *positions = NULL;
    if (!symv || symv->type != RAY_SYM) return q_err(QE_TYPE);
    ray_t* refused = q_io_guard_write(ray_str_ptr(dompathstr), ray_str_len(dompathstr));
    if (refused) return refused;
    int fd = q_io_open_locked(ray_str_ptr(dompathstr), 1);
    if (fd < 0 && errno == ENOENT) {                 /* a new db root: its directories first */
        q_io_mkdir_parents(ray_str_ptr(dompathstr), ray_str_len(dompathstr));
        fd = q_io_open_locked(ray_str_ptr(dompathstr), 1);
    }
    if (fd < 0) return q_err_os(ray_str_ptr(dompathstr), ray_str_len(dompathstr));
    ray_t *dom = NULL, *fresh = NULL, *pos = NULL;
    int zipped = 0;
    ray_t* bad = wf_domain_read(fd, &dom, &zipped);
    if (!bad) bad = wf_domain_place(dom, symv, &fresh, &pos);
    if (!bad && zipped && q_count(fresh) > 0) {      /* wp/symfiles.md:374, the doc's text */
        char msg[512];
        int m = snprintf(msg, sizeof msg, "no append to zipped enums: %.*s",
                         (int)ray_str_len(dompathstr), ray_str_ptr(dompathstr));
        bad = q_err_from_text(msg, m < (int)sizeof msg ? (size_t)m : sizeof msg - 1);
    } else if (!bad && !dom) {                              /* an empty file: the whole image */
        ray_t* img = wf_write_image(fresh);
        bad = RAY_IS_ERR(img) ? img : q_io_write_fd(fd, ray_str_ptr(img), ray_str_len(img)) ? q_err(QE_IO) : NULL;
        if (!RAY_IS_ERR(img)) ray_release(img);
    } else if (!bad && q_count(fresh) > 0) {
        size_t add = 0;
        uint8_t* names = wf_sym_bytes(fresh, &add);
        bad = !names ? q_err(QE_OOM) : q_io_write_fd(fd, names, add) ? q_err(QE_IO) : NULL;
        free(names);
    }
    if (close(fd) != 0 && !bad) bad = q_err(QE_IO);
    if (dom) ray_release(dom);
    if (fresh) ray_release(fresh);
    if (bad) { if (pos) ray_release(pos); return bad; }
    if (positions) *positions = pos;
    else ray_release(pos);
    return NULL;
}

/* ---- the splay writer (kb/splayed-tables.md guards) --------------------- */

/* Shape D enum column against domain basename `dn`: fd20 page, name at +16, descriptor at 4080
 * (fd 00 14 attr, count i64 — the count law), i64 positions from 4096, a p# index trailer after them. */
static ray_t* wf_write_enum_img(ray_t* pos, const char* dn, size_t dnl, char letter) {
    if (!wf_leaf_name(dn, dnl) || dnl > 255)   /* the probe's q_wf_colhdr.domain
                                                * cap — never write a name the
                                                * reader must refuse (codex r3) */
        return q_err(QE_DOMAIN);
    uint8_t* buf = NULL;
    size_t total = 0;
    /* `s` is not written on an enum: no kdb file shows one, and whether kdb searches it by position is unknown */
    ray_t* e = wf_col_image(pos, WF_ENUM_TYPE, WF_D_OFF, letter == 'p' ? 'p' : 0, &buf, &total);
    if (e) return e;
    wf_page_d(buf, 0, WF_ENUM_TYPE);
    memcpy(buf + WF_D_NAME, dn, dnl);
    ray_t* s = ray_str((const char*)buf, total);
    free(buf);
    return s ? s : q_err(QE_OOM);
}

/* One row's raw bytes for a nested write: char rows through the text accessor
 * (charv/-STR/-charv alike), any other element type as its vector's payload. */
static int wf_row_bytes(ray_t* e, int8_t elem, const char** p, int64_t* nbytes) {
    if (!e || RAY_IS_ERR(e)) return 0;
    if (elem == RAY_CHARV) return q_str_text_bytes(e, p, nbytes) ? 1 : 0;
    if (e->type != elem) return 0;
    *p = (const char*)ray_data(e);
    *nbytes = q_count(e) * (int64_t)ray_type_sizes[(uint8_t)elem];
    return 1;
}

static int64_t wf_size(const char* path) {
    struct stat st;
    return stat(path, &st) == 0 ? (int64_t)st.st_size : -1;
}

/* A nested column's two parts from the rows of `col`: the END offsets in elements, counted on from `base`, and the
 * element bytes (*body malloc'd, *total long).  'type for a row that is not a vector of `elem`. */
static ray_t* wf_nested_parts(ray_t* col, int8_t elem, int64_t base, ray_t** offs, uint8_t** body, size_t* total) {
    int64_t n = q_count(col);
    ray_t* o = ray_vec_new(RAY_I64, n > 0 ? n : 1);
    size_t sum = 0;
    ray_t* bad = NULL;
    for (int64_t i = 0; i < n && o && !RAY_IS_ERR(o) && !bad; i++) {
        ray_t* e = q_index_elem_at(col, i);
        const char* ep; int64_t el;
        if (!wf_row_bytes(e, elem, &ep, &el)) bad = q_err(QE_TYPE);
        else {
            sum += (size_t)el;
            int64_t end = base + (int64_t)(sum / ray_type_sizes[(uint8_t)elem]);
            o = ray_vec_append(o, &end);
        }
        if (e && !RAY_IS_ERR(e)) ray_release(e);
    }
    if (!o || RAY_IS_ERR(o)) bad = o ? o : q_err(QE_OOM);
    if (bad) { if (o && !RAY_IS_ERR(o) && o != bad) ray_release(o); return bad; }
    uint8_t* buf = (uint8_t*)malloc(sum ? sum : 1);
    if (!buf) { ray_release(o); return q_err(QE_OOM); }
    size_t w = 0;
    for (int64_t i = 0; i < n; i++) {
        ray_t* e = q_index_elem_at(col, i);
        const char* ep; int64_t el;
        if (wf_row_bytes(e, elem, &ep, &el)) {
            memcpy(buf + w, ep, (size_t)el);
            w += (size_t)el;
        }
        if (e && !RAY_IS_ERR(e)) ray_release(e);
    }
    *offs = o;
    *body = buf;
    *total = sum;
    return NULL;
}

/* Nested column pair: `<col>` = fe20 (77+elem) + cumulative END offsets in elements,
 * `<col>#` = the raw element bytes (headerless) — the read format, reversed. */
static ray_t* wf_write_nested(ray_t* path, ray_t* col, int8_t elem,
                              int lbs, int alg, int lvl) {
    ray_t* offs = NULL;
    uint8_t* body = NULL;
    size_t total = 0;
    ray_t* bad = wf_nested_parts(col, elem, 0, &offs, &body, &total);
    if (bad) return bad;
    ray_t* img = wf_write_b(offs, (uint8_t)(WF_NEST_BIAS + elem));
    ray_release(offs);
    if (RAY_IS_ERR(img)) { free(body); return img; }
    /* the offsets go first: should the elements then fail, the old offsets come back to the old elements */
    ray_t* old = wf_size(ray_str_ptr(path)) > 0 ? q_io_stored_read(path, 0, -1) : NULL;
    if (old && RAY_IS_ERR(old)) { ray_release(img); free(body); return old; }
    bad = wf_put(path, img, lbs, alg, lvl);
    ray_release(img);
    if (!bad) {
        ray_t* cp = wf_join(ray_str_ptr(path), ray_str_len(path), "#", 1);
        if (!cp) bad = q_err(QE_OOM);
        else {
            ray_t* bimg = ray_str((const char*)body, total);
            if (!bimg) bad = q_err(QE_OOM);
            else {
                bad = wf_put(cp, bimg, lbs, alg, lvl);
                ray_release(bimg);
            }
            ray_release(cp);
        }
        ray_t* e = !bad ? NULL : old ? q_io_write_all(path, ray_data(old), (size_t)q_count(old))
                                     : (remove(ray_str_ptr(path)), NULL);
        if (e) { ray_error_free(e); q_err_drop(); }
    }
    if (old) ray_release(old);
    free(body);
    return bad;
}

/* The compound-form classifier (kb/splayed-tables.md:80 — EVERY row a simple
 * vector of ONE element type; never first-item, whose law belongs to meta and
 * would corrupt a later divergent row).  Returns the element tag, 0 for not
 * compound: sym rows and mixed rows are the anymap lane's. */
static int8_t wf_col_nested_tag(ray_t* col) {
    if (!col) return 0;
    if (!q_count(col)) {                         /* only an empty column read from a nested file stays nested */
        uint8_t k = q_type_mapped_type(col);
        return k > WF_NEST_BIAS && k <= WF_NEST_HI ? (int8_t)(k - WF_NEST_BIAS) : 0;
    }
    if (col->type == RAY_STR) return (int8_t)RAY_CHARV;
    if (col->type != RAY_LIST) return 0;
    int64_t n = q_count(col);
    ray_t** e = (ray_t**)ray_data(col);
    int8_t t0 = 0;
    for (int64_t i = 0; i < n; i++) {
        ray_t* ei = e[i];
        int8_t ti;
        if (!ei) return 0;
        if (ei->type == RAY_CHARV || ei->type == -RAY_STR || ei->type == -RAY_CHARV)
            ti = (int8_t)RAY_CHARV;
        else if (ei->type > 0 && wf_simple_tag((uint8_t)ei->type))
            ti = (int8_t)ei->type;
        else return 0;
        if (i == 0) t0 = ti; else if (ti != t0) return 0;
    }
    return t0;
}

/* One column file as the splay writer writes it: an enumerated or reference column as it is, a symbol column
 * enumerated against the named domain (*dompath resolved from domsym on first use, the caller's to release), a
 * compound column as its nested pair, an empty string column as the empty general list, a simple vector as itself,
 * any other general list as `set` writes one (the anymap trio); anything else 'type. */
static ray_t* wf_write_col(ray_t* cp, ray_t* col, ray_t* domsym, ray_t** dompath, int lbs, int alg, int lvl) {
    int8_t nt;
    ray_t* bad = NULL;
    ray_t* dec = NULL;                               /* under a NAMED domain a 20h column re-enumerates against it */
    char letter = q_attr_letter(col);
    /* an enumerated column is written as it is: its domain is the database root's, and a partition directory
     * holds none (kb/partition.md:13-31) */
    ray_t* rimg = col->type == RAY_ENUM && !domsym ? wf_write_image(col) : wf_ref_image(col);
    if (rimg && RAY_IS_ERR(rimg)) return rimg;
    if (!rimg && col->type == RAY_ENUM) {
        dec = q_enum_decay(col);
        if (!dec || RAY_IS_ERR(dec)) return dec ? dec : q_err(QE_TYPE);
        col = dec;
    }
    if (rimg) {
        bad = wf_put(cp, rimg, lbs, alg, lvl);
        if (rimg != bad) ray_release(rimg);
    } else if (col->type == RAY_SYM) {               /* auto-enumerate (fused) */
        if (!*dompath) {
            *dompath = domsym ? q_io_file_path(domsym) : NULL;
            if (!*dompath) bad = q_err(QE_TYPE);
        }
        ray_t* pos = NULL;
        if (!bad) bad = q_wirefile_domain_extend(*dompath, col, &pos);
        if (!bad) {
            const char* dp = ray_str_ptr(*dompath);
            size_t dn = ray_str_len(*dompath), base = dn;
            while (base && dp[base - 1] != '/') base--;
            ray_t* img = wf_write_enum_img(pos, dp + base, dn - base, letter);
            bad = RAY_IS_ERR(img) ? img : wf_put(cp, img, lbs, alg, lvl);
            if (!RAY_IS_ERR(img) && img != bad) ray_release(img);
        }
        if (pos) ray_release(pos);
    } else if ((nt = wf_col_nested_tag(col))) {
        bad = wf_write_nested(cp, col, nt, lbs, alg, lvl);
    } else if (!q_count(col) && (col->type == RAY_LIST || col->type == RAY_STR)) {
        /* kdb writes an empty string column as the empty general list (torq-hdb packets/flags) */
        ray_t* none = ray_list_new(0);
        ray_t* img = none ? wf_write_a(none) : q_err(QE_OOM);
        bad = RAY_IS_ERR(img) ? img : wf_put(cp, img, lbs, alg, lvl);
        if (!RAY_IS_ERR(img) && img != bad) ray_release(img);
        if (none) ray_release(none);
    } else if (col->type > 0 && wf_simple_tag((uint8_t)col->type)) {
        ray_t* img = wf_write_b(col, (uint8_t)col->type);
        bad = RAY_IS_ERR(img) ? img : wf_put(cp, img, lbs, alg, lvl);
        if (!RAY_IS_ERR(img) && img != bad) ray_release(img);
    } else if (!wf_write_anymap(cp, col, lbs, alg, lvl, &bad)) {
        bad = q_err(QE_TYPE);
    }
    if (dec) ray_release(dec);
    return bad;
}

/* A column's (lbs;alg;lvl) in a `(dir;dic) set t` dictionary: its own entry, else the null symbol's (ref/get.md:203).
 * 1 with the cells read, 0 with none for it (the caller's default stands), -1 when the entry is no int triple. */
static int wf_dic_triple(ray_t* dic, int64_t col, int* lbs, int* alg, int* lvl) {
    if (ray_dict_vals(dic)->type != RAY_LIST) return -1;
    ray_t* e = ray_dict_probe_sym_borrowed(dic, col);
    if (!e) e = ray_dict_probe_sym_borrowed(dic, ray_sym_intern_runtime("", 0));
    if (!e) return 0;
    if (!q_type_is_int_vec(e) || q_count(e) != 3) return -1;
    *lbs = q_io_zip_param(q_type_ivec_get(e, 0));
    *alg = q_io_zip_param(q_type_ivec_get(e, 1));
    *lvl = q_io_zip_param(q_type_ivec_get(e, 2));
    return 1;
}

static ray_t* wf_write_splay_dir(ray_t* dirstr, ray_t* domsym, ray_t* y, ray_t* dic,
                                 int lbs, int alg, int lvl) {
    if (!y || y->type != RAY_TABLE)
        return q_err(QE_TYPE);                   /* keyed/dict/atom: kb guard */
    int64_t nc = ray_table_ncols(y);
    if (nc <= 0) return q_err(QE_TYPE);
    /* kb/splayed-tables.md:100: a symbol column must arrive enumerated; the form that NAMES a domain enumerates it */
    for (int64_t c = 0; c < nc && !domsym; c++) {
        ray_t* col = ray_table_get_col_idx(y, c);
        if (col && col->type == RAY_SYM) return q_err(QE_TYPE);
    }
    int zd = alg < 0 ? wf_zd(&lbs, &alg, &lvl, dic ? NULL : &dic) : 1;
    if (zd < 0) return q_err(QE_TYPE);
    if (!zd) alg = 0;
    for (int64_t c = 0; dic && c < nc; c++) {        /* every entry is judged before any column file is replaced */
        int cl, ca = 0, cv;
        if (wf_dic_triple(dic, ray_table_col_name(y, c), &cl, &ca, &cv) < 0) return q_err(QE_TYPE);
        ray_t* refused = ca ? q_io_zip_refuse(cl, ca, cv) : NULL;
        if (refused) return refused;
    }
    ray_t* dompath = NULL;
    ray_t* names = ray_sym_vec_new(RAY_SYM_W64, nc);
    ray_t* bad = !names || RAY_IS_ERR(names) ? q_err(QE_OOM) : NULL;
    for (int64_t c = 0; c < nc && !bad; c++) {
        int64_t id = ray_table_col_name(y, c);
        ray_t* col = ray_table_get_col_idx(y, c);    /* borrowed */
        ray_t* nm = ray_sym_str(id);
        if (!col || !nm || !wf_leaf_name(ray_str_ptr(nm), ray_str_len(nm))) {
            bad = q_err(QE_TYPE);
            break;
        }
        ray_t* cp = wf_join(ray_str_ptr(dirstr), ray_str_len(dirstr),
                            ray_str_ptr(nm), ray_str_len(nm));
        if (!cp) { bad = q_err(QE_OOM); break; }
        int cl = lbs, ca = alg, cv = lvl;
        if (dic) wf_dic_triple(dic, id, &cl, &ca, &cv);
        bad = wf_write_col(cp, col, domsym, &dompath, cl, ca, cv);
        ray_release(cp);
        if (!bad) {
            names = ray_vec_append(names, &id);
            if (!names || RAY_IS_ERR(names)) bad = q_err(QE_OOM);
        }
    }
    if (dompath) ray_release(dompath);
    if (!bad) {                                      /* .d LAST: a torn write is
                                                      * detectably incomplete */
        ray_t* dp = wf_join(ray_str_ptr(dirstr), ray_str_len(dirstr), ".d", 2);
        ray_t* img = dp ? wf_write_image(names) : NULL;
        if (!dp || !img) bad = q_err(QE_OOM);
        else bad = RAY_IS_ERR(img) ? img
                 : q_io_write_all(dp, ray_str_ptr(img), ray_str_len(img));
        if (img && !RAY_IS_ERR(img) && img != bad) ray_release(img);
        if (dp) ray_release(dp);
    }
    if (names && !RAY_IS_ERR(names)) ray_release(names);
    return bad;
}

static ray_t* wf_write_splay(ray_t* dirsym, ray_t* domsym, ray_t* y, ray_t* dic, int lbs, int alg, int lvl) {
    ray_t* dir = q_io_file_path(dirsym);
    if (!dir) return q_err(QE_TYPE);
    ray_t* refused = q_io_guard_write(ray_str_ptr(dir), ray_str_len(dir));
    if (refused) { ray_release(dir); return refused; }
    size_t n = ray_str_len(dir);
    if (!n || ray_str_ptr(dir)[n - 1] != '/') { ray_release(dir); return q_err(QE_TYPE); }
    ray_retain(y);
    y = q_eval_apply_concrete(y);
    ray_t* bad = wf_write_splay_dir(dir, domsym, y, dic, lbs, alg, lvl);
    ray_release(y);
    ray_release(dir);
    if (bad) return bad;
    ray_retain(dirsym);
    return dirsym;
}

ray_t* q_wirefile_write_splay(ray_t* dirsym, ray_t* domsym, ray_t* y,
                              int lbs, int alg, int lvl) {
    return wf_write_splay(dirsym, domsym, y, NULL, lbs, alg, lvl);
}

ray_t* q_wirefile_write_splay_dic(ray_t* dirsym, ray_t* dic, ray_t* y) {
    return wf_write_splay(dirsym, NULL, y, dic, -1, -1, -1);
}

/* ---- the splay append (ref/upsert.md:135-150) --------------------------- */

/* One column of a splay append and what its file held, so a failure part-way can put it back. */
typedef struct {
    ray_t*      path;
    ray_t*      arena;    /* `<col>#`, where a nested column (or a rewrite to one) keeps its elements */
    ray_t*      arena_saved;   /* a compressed nested column's arena as stored, for the undo of its rewrite */
    q_wf_colhdr h;
    q_wire_wbuf_t pos32; /* shape C positions prepared before any column changes */
    wf_am_t     am;      /* new slots and arena bytes prepared before any column changes */
    char        kind;     /* 'B' fixed width, 'E' enum, 'N' nested, 'M' anymap, 'A' general list; rewritten: 'R' an empty
                           * general list, 'Z' a container */
    int64_t     size;
    int64_t     asize;    /* the arena's bytes, -1 when there was none */
    int64_t     end;      /* where the elements end; an index trailer after them is cut */
    uint8_t*    saved;    /* the header [0, hlen), then the trailer [end, size) */
    size_t      hlen;
    int         attr_at;  /* the attribute byte, -1 for none */
} wf_sa_col;

static ray_t* wf_sa_probe(wf_sa_col* c) {
    ray_t* e = q_wirefile_probe(c->path, &c->h, 1);
    if (e) return e;
    const q_wf_colhdr* h = &c->h;
    c->size = c->end = wf_size(ray_str_ptr(c->path));
    c->attr_at = -1;
    c->hlen = h->payload;
    if (h->is_enum && !wf_enum_appendable(h)) return q_err(QE_NYI);   /* Dvvddq */
    if (h->anymap) {
        if (h->zipped || h->layout != 'D' || h->disk_attr || !h->count) return q_err(QE_NYI);   /* Dlwoab */
        c->kind = 'M';
    } else if (h->zipped) c->kind = 'Z';
    else if (h->nested) c->kind = 'N';
    else if (h->is_enum && (h->mappable || h->layout == 'C')) c->kind = 'E';
    else if (h->mappable && h->layout) c->kind = 'B';
    else if (!h->payload && !h->tag && h->count >= 0) c->kind = h->count ? 'A' : 'R';
    else return q_err(QE_NYI);                       /* a legacy or typed shape-A file */
    if (c->kind == 'A') c->hlen = 8;
    if (c->kind == 'R' || c->kind == 'Z') c->hlen = (size_t)c->size;
    if (c->kind == 'B' || c->kind == 'E') c->end -= (int64_t)h->tail;
    if (h->disk_attr && h->layout && c->kind != 'Z') c->attr_at = (h->layout == 'D' ? WF_D_DESC : 0) + 3;
    if (c->kind == 'R' || h->nested) {
        c->arena = wf_join(ray_str_ptr(c->path), ray_str_len(c->path), "#", 1);
        if (!c->arena) return q_err(QE_OOM);
        if (c->kind != 'M') c->asize = wf_size(ray_str_ptr(c->arena));
    }
    if (c->kind == 'M') {
        q_wf_colhdr a;
        e = q_wirefile_probe(c->arena, &a, 0);
        if (e) return e;
        if (a.zipped || a.layout != 'D' || !a.mappable || a.tag != RAY_BYTE_ONLY || a.disk_attr) return q_err(QE_NYI);
        if (a.count > (int64_t)WF_ANY_OFF) return q_err(QE_LIMIT);
        c->asize = a.payload + a.count;
        return NULL;
    }
    int zipped = 0;
    ray_t* head = c->kind == 'N' && c->asize > 0 ? q_io_read_slice(c->arena, 0, 1, &zipped) : NULL;
    if (head && RAY_IS_ERR(head)) return head;
    if (head) ray_release(head);
    return zipped ? q_err(QE_NYI) : NULL;            /* a compressed `<col>#` beside plain offsets */
}

/* Type 77 has no uniformity requirement (releases/ChangesIn3.6.md#anymap). The row law needs
 * the last vector's rank and null fill, not its contents or a type constraint on the new rows. */
static ray_t* wf_sa_any_last(wf_sa_col* c) {
    ray_t* b = wf_exact(c->path, c->size - 8, 8);
    if (RAY_IS_ERR(b)) return b;
    uint64_t slot = (uint64_t)wf_i64(ray_data(b));
    ray_release(b);
    if ((slot >> 56) > 1) return q_err(QE_NYI);
    int64_t pos = WF_D_OFF + (int64_t)(slot & WF_ANY_OFF);
    int64_t room = c->asize - pos;
    if (room < 2) return q_err(QE_CORRUPT);
    b = wf_exact(c->arena, pos, room < 16 ? room : 16);
    if (RAY_IS_ERR(b)) return b;
    int t;
    uint8_t attr;
    int64_t n;
    size_t hdr;
    ray_t* bad = wf_any_header(ray_data(b), (size_t)q_count(b), &t, &attr, &n, &hdr);
    ray_release(b);
    if (bad) return bad;
    int8_t tag = wf_simple_tag((uint8_t)t);
    if (!tag) return q_err(QE_NYI);
    if (n < 0 || n > (room - (int64_t)hdr) / ray_type_sizes[(uint8_t)tag]) return q_err(QE_CORRUPT);
    ray_t* empty = q_type_empty(tag);
    if (!empty || RAY_IS_ERR(empty)) return empty ? empty : q_err(QE_OOM);
    ray_t* col = q_table_bcast_col(empty, 1);
    ray_release(empty);
    return col;
}

/* The row law's template: the last cell (none when empty) for the sorted check,
 * or a typed empty vector for an unattributed anymap. */
static ray_t* wf_sa_last(wf_sa_col* c) {
    q_wf_colhdr h = c->h;
    h.disk_attr = 0;
    int64_t n = h.count > 0;
    if (c->kind == 'R') return ray_list_new(0);
    if (c->kind == 'M') return wf_sa_any_last(c);
    ray_t* r = q_wirefile_read_rows(c->path, &h, h.count - n, n);
    if (r) return r;
    ray_t* all = wf_read_path(c->path, 1);
    if (RAY_IS_ERR(all)) return all;
    ray_t* take = q_registry_lookup_name("#", 1, Q_DYADIC);
    ray_t* k = ray_i64(-n);
    ray_t* args[2] = { k, all };
    r = take ? q_eval_apply_value(take, args, 2) : q_err(QE_TYPE);
    ray_release(k);
    ray_release(all);
    return r;
}

static int wf_sa_sorted(ray_t* last, ray_t* cells) {
    ray_t* cat = q_registry_lookup_name(",", 1, Q_DYADIC);
    ray_t* args[2] = { last, cells };
    ray_t* v = cat ? q_eval_apply_value(cat, args, 2) : NULL;
    ray_t* s = v && !RAY_IS_ERR(v) ? q_attr_set_letter('s', v) : v;
    int ok = s && !RAY_IS_ERR(s);
    if (v && v != s) ray_release(v);
    if (s && RAY_IS_ERR(s)) { ray_error_free(s); q_err_drop(); }
    else if (s) ray_release(s);
    return ok;
}

/* Can `cells` go on the end of this column as they are?  Decides the attribute too: `s` stays while the column is
 * still sorted (the stored last cell and the new ones, owner 2026-11-15), every other letter is dropped. */
static ray_t* wf_sa_prepare(wf_sa_col* c, ray_t* last, ray_t* cells) {
    const q_wf_colhdr* h = &c->h;
    if (c->kind == 'M') {
        ray_t* bad = NULL;
        int64_t base = c->asize - WF_D_OFF;
        if (!wf_am_encode(cells, base, &c->am, &bad)) return bad ? bad : q_err(QE_TYPE);
        return c->am.len > WF_ANY_OFF - (uint64_t)base ? q_err(QE_LIMIT) : NULL;
    }
    int ok = 1;
    if (h->is_enum) ok = q_enum_is(cells) && q_enum_domain(cells) == ray_sym_intern_runtime(h->domain, strlen(h->domain));
    else if (c->kind == 'B' || (c->kind == 'Z' && !h->nested)) ok = cells->type == h->tag;
    if (c->kind == 'R') ok = cells->type == RAY_ENUM || wf_col_nested_tag(cells) ||
                             (cells->type > 0 && wf_simple_tag((uint8_t)cells->type));
    for (int64_t i = 0, n = h->nested ? q_count(cells) : 0; ok && i < n; i++) {
        ray_t* e = q_index_elem_at(cells, i);
        const char* p; int64_t len;
        ok = wf_row_bytes(e, h->tag, &p, &len);
        if (e && !RAY_IS_ERR(e)) ray_release(e);
    }
    if (!ok) return q_err(QE_TYPE);
    if (h->layout == 'C' && q_wire_write_enum32(&c->pos32, cells)) return q_wire_wbuf_take_err(&c->pos32);
    if (c->attr_at >= 0 && h->disk_attr == 1 && wf_sa_sorted(last, cells)) c->attr_at = -1;
    return NULL;
}

static ray_t* wf_sa_save(wf_sa_col* c) {
    if (c->kind == 'M') return NULL;   /* Both files only grow. Their old lengths suffice for undo. */
    size_t tail = (size_t)(c->size - c->end);
    c->saved = (uint8_t*)malloc(c->hlen + tail + 1);
    if (!c->saved) return q_err(QE_OOM);
    FILE* fp = q_io_fopen(ray_str_ptr(c->path), "rb");
    int bad = !fp || fread(c->saved, 1, c->hlen, fp) != c->hlen ||
              (tail && (fseek(fp, (long)c->end, SEEK_SET) != 0 || fread(c->saved + c->hlen, 1, tail, fp) != tail));
    if (fp) fclose(fp);
    if (bad) return q_err(QE_IO);
    if (c->kind != 'Z' || !c->arena || c->asize < 0) return NULL;
    c->arena_saved = q_io_stored_read(c->arena, 0, -1);
    if (!c->arena_saved || RAY_IS_ERR(c->arena_saved)) return c->arena_saved ? c->arena_saved : q_err(QE_IO);
    return q_count(c->arena_saved) == c->asize ? NULL : q_err(QE_IO);
}

/* A nested column: the elements onto `<col>#`, then their END offsets onto `<col>` and its count, which a nested
 * offsets file keeps true. */
static ray_t* wf_sa_nested(wf_sa_col* c, ray_t* cells) {
    int64_t base = 0, cnt = c->h.count + q_count(cells);
    if (c->h.count > 0) {
        ray_t* b = wf_exact(c->path, c->h.payload + 8 * (c->h.count - 1), 8);
        if (RAY_IS_ERR(b)) return b;
        base = wf_i64((const uint8_t*)ray_data(b));
        ray_release(b);
    }
    ray_t* offs = NULL;
    uint8_t* body = NULL;
    size_t total = 0;
    ray_t* bad = wf_nested_parts(cells, c->h.tag, base, &offs, &body, &total);
    if (bad) return bad;
    FILE* fp = q_io_fopen(ray_str_ptr(c->arena), "ab");
    int fail = !fp || q_io_fwrite(fp, body, total) != 0;
    if (fp && fclose(fp) != 0) fail = 1;
    free(body);
    bad = fail ? q_err(QE_IO)
               : wf_append_bytes(c->path, ray_data(offs), (size_t)q_count(offs) * 8,
                                 (c->h.layout == 'D' ? WF_D_DESC : 0) + 8, &cnt, 8);
    ray_release(offs);
    return bad;
}

static ray_t* wf_sa_write(wf_sa_col* c, ray_t* cells) {
    if (c->kind == 'R') {
        ray_t* dompath = NULL;
        return wf_write_col(c->path, cells, NULL, &dompath, 0, 0, 0);
    }
    if (c->kind == 'M') {
        ray_t* bad = wf_append_bytes(c->arena, c->am.a, c->am.len, 0, NULL, 0);
        return bad ? bad : wf_append_bytes(c->path, c->am.slots, (size_t)q_count(cells) * 8, 0, NULL, 0);
    }
    if (c->h.layout == 'C') return wf_append_bytes(c->path, c->pos32.p, c->pos32.len, 0, NULL, 0);
    if (c->kind == 'A') return wf_append_a_list(c->path, cells, c->h.count, NULL);
    if (c->kind == 'Z') return wf_append_rewrite(c->path, cells, &c->h);   /* a container is rewritten with its codec */
    ray_t* bad = c->end < c->size ? q_io_truncate(ray_str_ptr(c->path), c->end) : NULL;
    if (!bad && c->kind == 'N') bad = wf_sa_nested(c, cells);
    if (!bad && c->kind == 'E') {
        ray_t* pos = q_enum_positions(cells);
        bad = !pos || RAY_IS_ERR(pos) ? (pos ? pos : q_err(QE_OOM))
                                      : wf_append_bytes(c->path, ray_data(pos), (size_t)q_count(pos) * 8, 0, NULL, 0);
        if (pos && !RAY_IS_ERR(pos)) ray_release(pos);
    }
    if (!bad && c->kind == 'B')
        bad = wf_append_bytes(c->path, ray_data(cells), (size_t)q_count(cells) * ray_type_sizes[(uint8_t)c->h.tag],
                              0, NULL, 0);
    uint8_t none = 0;
    if (!bad && c->attr_at >= 0) bad = wf_append_bytes(c->path, NULL, 0, c->attr_at, &none, 1);
    return bad;
}

/* Best effort, as every writer here: the saved header and trailer back in place, the file cut to its old length; a
 * rewritten file and its arena back whole. */
static void wf_sa_undo(wf_sa_col* c) {
    const char* p = ray_str_ptr(c->path);
    if (c->kind == 'R' || c->kind == 'Z') {
        ray_t* e = q_io_write_all(c->path, c->saved, c->hlen);
        if (e) { ray_error_free(e); q_err_drop(); }
    } else {
        FILE* fp = c->saved ? q_io_fopen(p, "r+b") : NULL;
        if (fp) {
            if (fwrite(c->saved, 1, c->hlen, fp) == c->hlen && c->end < c->size && fseek(fp, (long)c->end, SEEK_SET) == 0)
                (void)!fwrite(c->saved + c->hlen, 1, (size_t)(c->size - c->end), fp);
            fclose(fp);
        }
        ray_t* e = q_io_truncate(p, c->size);
        if (e) { ray_error_free(e); q_err_drop(); }
    }
    if (c->arena && c->asize < 0) remove(ray_str_ptr(c->arena));
    else if (c->arena_saved) {
        ray_t* e = q_io_write_all(c->arena, ray_data(c->arena_saved), (size_t)q_count(c->arena_saved));
        if (e) { ray_error_free(e); q_err_drop(); }
    } else if (c->arena) {
        ray_t* e = q_io_truncate(ray_str_ptr(c->arena), c->asize);
        if (e) { ray_error_free(e); q_err_drop(); }
    }
}

/* The splay at `dir` (its slash on) as a table of each column's last cell, `cols` probed for the append. */
static ray_t* wf_sa_open(ray_t* dir, ray_t* names, wf_sa_col* cols, ray_t** tmpl) {
    int64_t nc = q_count(names);
    *tmpl = ray_table_new(nc);
    for (int64_t i = 0; i < nc; i++) {
        if (!*tmpl || RAY_IS_ERR(*tmpl)) return *tmpl ? *tmpl : q_err(QE_OOM);
        int64_t id = ray_vec_get_sym_id(names, i);
        ray_t* nm = ray_sym_str(id);                  /* borrowed */
        if (!nm || !wf_leaf_name(ray_str_ptr(nm), ray_str_len(nm))) return q_err(QE_CORRUPT);
        cols[i].path = wf_join(ray_str_ptr(dir), ray_str_len(dir), ray_str_ptr(nm), ray_str_len(nm));
        if (!cols[i].path) return q_err(QE_OOM);
        ray_t* e = wf_sa_probe(&cols[i]);
        if (e) return e;
        if (cols[i].h.count != cols[0].h.count) return q_err(QE_CORRUPT);
        ray_t* last = wf_sa_last(&cols[i]);
        if (!last || RAY_IS_ERR(last)) return last ? last : q_err(QE_OOM);
        *tmpl = ray_table_add_col(*tmpl, id, last);
        ray_release(last);
    }
    return !*tmpl ? q_err(QE_OOM) : RAY_IS_ERR(*tmpl) ? *tmpl : NULL;
}

/* The new rows of y under the row law of the door (Q_ROWS_INSERT / Q_ROWS_JOIN), typed by the template.  An enum
 * column takes only values enumerated over its own domain (ref/upsert.md:24-28): the in-memory law would enumerate a
 * plain symbol or another domain's. */
static ray_t* wf_sa_rows(ray_t* tmpl, ray_t* y, int law) {
    if (q_type_is_keyed(y)) return q_err(QE_TYPE);
    ray_t* rows = q_table_rows_normalize(tmpl, y, law);
    if (!rows || RAY_IS_ERR(rows)) return rows ? rows : q_err(QE_TYPE);
    for (int64_t i = 0, nc = ray_table_ncols(tmpl); i < nc && q_count(rows); i++) {
        ray_t* col = ray_table_get_col_idx(rows, i);
        ray_t* oc = ray_table_get_col_idx(tmpl, i);
        if (oc->type == RAY_ENUM && (!q_enum_is(col) || q_enum_domain(col) != q_enum_domain(oc))) {
            ray_release(rows);
            return q_err(QE_TYPE);
        }
    }
    ray_t* typed = q_table_rows_typed(tmpl, rows);
    ray_release(rows);
    return typed;
}

static ray_t* wf_splay_append_dir(ray_t* dir, ray_t* y, int law, int create, int64_t* before, int64_t* added) {
    ray_t* dp = wf_join(ray_str_ptr(dir), ray_str_len(dir), ".d", 2);
    if (!dp) return q_err(QE_OOM);
    if (wf_size(ray_str_ptr(dp)) < 0) {
        ray_release(dp);
        ray_t* ls = q_io_list(dir);
        int fresh = !ls || RAY_IS_ERR(ls) || q_count(ls) == 0;
        if (ls && RAY_IS_ERR(ls)) { ray_error_free(ls); q_err_drop(); }
        else if (ls) ray_release(ls);
        if (!fresh) return q_err(QE_TYPE);
        if (!create) return q_err(QE_IO);
        *added = q_count(y);
        return wf_write_splay_dir(dir, NULL, y, NULL, -1, -1, -1);
    }
    ray_t* names = wf_read_path(dp, 0);
    ray_release(dp);
    if (RAY_IS_ERR(names)) return names;
    int64_t nc = names->type == RAY_SYM ? q_count(names) : 0;
    wf_sa_col* cols = nc ? (wf_sa_col*)calloc((size_t)nc, sizeof *cols) : NULL;
    ray_t* tmpl = NULL;
    ray_t* add = NULL;
    ray_t* bad = !nc ? q_err(QE_CORRUPT) : !cols ? q_err(QE_OOM) : wf_sa_open(dir, names, cols, &tmpl);
    if (!bad) {
        *before = cols[0].h.count;
        add = wf_sa_rows(tmpl, y, law);
        if (!add || RAY_IS_ERR(add)) { bad = add ? add : q_err(QE_TYPE); add = NULL; }
    }
    int64_t k = add ? q_count(add) : 0;
    for (int64_t i = 0; !bad && k && i < nc; i++)
        bad = wf_sa_prepare(&cols[i], ray_table_get_col_idx(tmpl, i), ray_table_get_col_idx(add, i));
    for (int64_t i = 0; !bad && k && i < nc; i++) bad = wf_sa_save(&cols[i]);
    for (int64_t i = 0; !bad && k && i < nc; i++) {
        bad = wf_sa_write(&cols[i], ray_table_get_col_idx(add, i));
        for (int64_t j = i; bad && j >= 0; j--) wf_sa_undo(&cols[j]);
    }
    if (!bad) *added = k;
    for (int64_t i = 0; i < nc && cols; i++) {
        if (cols[i].path) ray_release(cols[i].path);
        if (cols[i].arena) ray_release(cols[i].arena);
        if (cols[i].arena_saved && !RAY_IS_ERR(cols[i].arena_saved)) ray_release(cols[i].arena_saved);
        wf_am_free(&cols[i].am);
        q_wire_wbuf_free(&cols[i].pos32);
        free(cols[i].saved);
    }
    free(cols);
    if (tmpl && !RAY_IS_ERR(tmpl)) ray_release(tmpl);
    if (add) ray_release(add);
    ray_release(names);
    return bad;
}

ray_t* q_wirefile_splay_append(ray_t* x, ray_t* y, int law, int create, int64_t* before, int64_t* added) {
    *before = *added = 0;
    ray_t* dir = y ? q_io_dir_path(x, NULL, 0) : NULL;
    if (!dir) return q_err(QE_TYPE);
    ray_t* bad = q_io_guard_write(ray_str_ptr(dir), ray_str_len(dir));
    if (!bad) {
        ray_retain(y);
        y = q_eval_apply_concrete(y);
        bad = !y || RAY_IS_ERR(y) ? (y ? y : q_err(QE_TYPE)) : wf_splay_append_dir(dir, y, law, create, before, added);
        if (y && y != bad) ray_release(y);
    }
    ray_release(dir);
    return bad;
}

ray_t* q_wirefile_amend(ray_t** args, int64_t n, int dot) {
    ray_t* x = args[0];
    ray_t* i = args[1];
    ray_t* y = n == 4 ? args[3] : NULL;
    ray_t* path;
    int put = 0;
    if (!dot && i && i->type == -RAY_SYM && q_io_names_dir(x)) {   /* one column of the splay (ref/amend.md:258-263) */
        ray_t* nm = ray_sym_str(i->i64);                            /* borrowed */
        if (!nm || !wf_leaf_name(ray_str_ptr(nm), ray_str_len(nm))) return q_err(QE_TYPE);
        path = q_io_dir_path(x, ray_str_ptr(nm), ray_str_len(nm));
        i = NULL;
        /* `:` writes the column file whole, so a new column needs no old file (kdbx splayed-tables.md:563-566) */
        put = y && q_registry_row_of(args[2], Q_DYADIC) == q_ops_find(":", 1);
    } else {
        path = q_io_file_path(x);
        if (dot && i && i->type == RAY_LIST && !q_count(i)) i = NULL;
    }
    if (!path) return q_err(QE_TYPE);
    ray_t* bad = q_io_guard_write(ray_str_ptr(path), ray_str_len(path));
    ray_t* v = bad || put ? NULL : wf_read_path(path, 1);
    if (v && RAY_IS_ERR(v)) { bad = v; v = NULL; }
    ray_t* r = NULL;
    if (put && !bad) {
        ray_retain(y);
        r = q_eval_apply_concrete(y);
    } else if (v && i) {
        r = dot ? q_index_amend_dot(v, i, args[2], y) : q_index_amend_at(v, i, args[2], y);
        if (!r || RAY_IS_ERR(r)) ray_release(v);
    } else if (v) {
        ray_t* av[2] = { v, y };
        r = q_eval_apply_concrete(q_eval_apply_value(args[2], av, y ? 2 : 1));
        ray_release(v);
    }
    if (!bad && (!r || RAY_IS_ERR(r))) bad = r ? r : q_err(QE_TYPE);
    if (!bad) {
        q_wf_colhdr h;
        ray_t* e = q_wirefile_probe(path, &h, 0);
        if (e) { ray_error_free(e); q_err_drop(); }
        ray_t* dompath = NULL;
        bad = !e && h.nested && !h.anymap ? wf_write_col(path, r, NULL, &dompath, 0, 0, 0)
                                          : wf_write_flat_path(path, r, -1, -1, -1);
    }
    if (r && !RAY_IS_ERR(r)) ray_release(r);
    ray_release(path);
    if (bad) return bad;
    ray_retain(x);
    return x;
}

ray_t* q_wirefile_write_zip(ray_t* x, ray_t* y, int lbs, int alg, int lvl) {
    if (!y) return q_err(QE_TYPE);
    ray_t* path = q_io_file_path(x);
    if (!path) return q_err(QE_TYPE);
    size_t n = ray_str_len(path);
    int splay = n && ray_str_ptr(path)[n - 1] == '/';
    ray_release(path);
    if (splay) return q_wirefile_write_splay(x, NULL, y, lbs, alg, lvl);
    ray_t* r = wf_write_flat(x, y, lbs, alg, lvl);
    return r ? r : q_err(QE_TYPE);
}

ray_t* q_wirefile_write(ray_t* x, ray_t* y) {
    if (!y) return q_err(QE_TYPE);
    ray_t* path = q_io_file_path(x);
    if (!path) return NULL;
    size_t n = ray_str_len(path);
    int splay = n && ray_str_ptr(path)[n - 1] == '/';
    ray_release(path);
    if (splay) return q_wirefile_write_splay(x, NULL, y, -1, -1, -1);
    return wf_write_flat(x, y, -1, -1, -1);          /* .z.zd may compress */
}

