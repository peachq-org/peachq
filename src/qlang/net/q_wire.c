// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* q_wire — kdb IPC wire-format codec.  Format contract + clean-room
 * provenance: see q_wire.h.  The `!` wrapper in q_registry.c dispatches
 * `-8!` and `-9!`. */
#include "qlang/q_count.h"
#include "qlang/net/q_wire.h"
#include "qlang/q_prim.h"
#include "qlang/base/q_err.h"      /* q_err / q_err_text — full error text on the wire */
#include "qlang/base/q_type.h"     /* Q_HOLE_OBJ — the projection hole, 101h 0xff */
#include "qlang/eval/q_eval.h"  /* q_eval_apply_lambda_src / q_eval — lambda serialization;
                                 * q_eval_apply_concrete — the IPC boundary force */
#include "qlang/q_registry.h"   /* the kdb_op identity pair, provenance and lookup by name — keyword wire forms */
#include "qlang/io/q_splay.h"   /* a mapped splay travels as 98 over (99: cols; `:dir/) and re-opens */
#include "qlang/io/q_provider.h" /* a provider pointer travels the same shape and rebinds */
#include "qlang/io/q_kapi.h"    /* q_dl_loaded — a function a `2:` already resolved */
#include "qlang/parse/q_parse.h"      /* q_parse — lambda decode (RUNTIME only) */
#include "table/sym.h"          /* ray_sym_vec_cell */
#include "mem/heap.h"           /* RAY_ATTR_HAS_NULLS */
#include "qlang/q_env.h"        /* the native table — wire fn names resolve in q, never rayfall */
#include "qlang/io/q_io.h"       /* q_io_pread_all, q_io_zipfd_pread */
#include "core/platform.h"       /* ray_vm_release */
#include "core/pardbg.h"
#include "core/runner.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Shared nesting limit for writing values and reading frames on each thread. */
#define Q_WIRE_MAX_DEPTH 512
static _Thread_local int g_wire_depth = 0;

/* ==========================================================================
 * Writer
 * ========================================================================== */

static int wbuf_fail(q_wire_wbuf_t* b, ray_t* err) {
    if (!b->err) b->err = err;
    else if (err) ray_error_free(err);
    return -1;
}

/* A frame outgrowing a 64 MB block (the most it holds past its header) is measured once and written into one block of
 * its exact length: growing it by copies would hold up to twice the frame. */
#define Q_WIRE_MEASURE_PAST (((size_t)64 << 20) - sizeof(ray_t))

/* x's frame length, header included, or the owned error the writer would meet first ('limit past max). */
static ray_t* wire_frame_len(ray_t* x, uint64_t max, uint64_t* len) {
    q_wire_wbuf_t m = { .measure = 1, .len = Q_WIRE_HDR_LEN, .max = max };
    int depth = g_wire_depth;
    g_wire_depth = 0;   /* a writer mid-frame measures from the root, however deep it is */
    int rc = q_wire_write_obj(&m, x);
    g_wire_depth = depth;
    *len = m.len;
    return rc ? q_wire_wbuf_take_err(&m) : NULL;
}

/* Out of line: the measure's locals would otherwise give every small append a larger frame. */
static __attribute__((noinline)) int wbuf_size_to_root(q_wire_wbuf_t* b) {
    uint64_t len;
    ray_t* err = wire_frame_len(b->root, b->max, &len);
    b->root = NULL;
    if (err) return wbuf_fail(b, err);
    b->max = len;
    return 0;
}

static int wbuf_reserve(q_wire_wbuf_t* b, size_t need) {
    if (need <= b->cap - b->len) return 0;
    if (need > SIZE_MAX - b->len) return wbuf_fail(b, q_err(QE_WSFULL));
    size_t cap = b->len + need;
    if (b->root && cap > Q_WIRE_MEASURE_PAST) {
        if (wbuf_size_to_root(b)) return -1;
        cap = b->max > b->len + need ? b->max : b->len + need;   /* recomputed: nothing held across the call */
    }
    if (b->max && cap > b->max) return wbuf_fail(b, q_err(QE_LIMIT));
    uint8_t* p = (uint8_t*)ray_realloc_raw(b->p, cap);
    if (!p) return wbuf_fail(b, q_err(QE_WSFULL));
    b->p = p;
    b->cap = ray_raw_capacity(p);
    return 0;
}

ray_t* q_wire_wbuf_take_err(q_wire_wbuf_t* b) {
    ray_t* err = b->err;
    b->err = NULL;
    return err ? err : q_err(QE_TYPE);
}

void q_wire_wbuf_free(q_wire_wbuf_t* b) {
    if (b->p) ray_free_raw(b->p);
    if (b->err) ray_error_free(b->err);
    b->p = NULL; b->len = b->cap = 0; b->err = NULL;
}

/* Measure mode (`-22!`) counts here and nowhere else, which is what keeps it
 * honest: it is the writer, not a mirror of it.  Sound only while the writer
 * stays append-only — an emitter that reserved space and back-patched it would
 * measure right and serialize wrong. */
static int w_raw(q_wire_wbuf_t* b, const void* src, size_t n) {
    if (b->measure) {
        if (b->max && n > b->max - b->len) return wbuf_fail(b, q_err(QE_LIMIT));
        b->len += n;
        return 0;
    }
    if (wbuf_reserve(b, n)) return -1;
    memcpy(b->p + b->len, src, n);
    b->len += n;
    return 0;
}

/* Little-endian scalar emitters (byte-shift: host-endianness independent). */
static int w_u8(q_wire_wbuf_t* b, uint8_t v) { return w_raw(b, &v, 1); }
static int w_i16(q_wire_wbuf_t* b, int16_t v) {
    uint8_t d[2] = { (uint8_t)v, (uint8_t)((uint16_t)v >> 8) };
    return w_raw(b, d, 2);
}
static int w_i32(q_wire_wbuf_t* b, int32_t v) {
    uint32_t u = (uint32_t)v;
    uint8_t d[4] = { (uint8_t)u, (uint8_t)(u >> 8), (uint8_t)(u >> 16), (uint8_t)(u >> 24) };
    return w_raw(b, d, 4);
}
static int w_i64(q_wire_wbuf_t* b, int64_t v) {
    uint64_t u = (uint64_t)v;
    uint8_t d[8];
    for (int i = 0; i < 8; i++) d[i] = (uint8_t)(u >> (8 * i));
    return w_raw(b, d, 8);
}
static int w_f64(q_wire_wbuf_t* b, double v) {
    uint64_t u; memcpy(&u, &v, 8);
    return w_i64(b, (int64_t)u);
}
static int w_f32(q_wire_wbuf_t* b, float v) {
    uint32_t u; memcpy(&u, &v, 4);
    return w_i32(b, (int32_t)u);
}
/* NUL-terminated string (kdb sym / error / lambda-context encoding). */
static int w_cstr(q_wire_wbuf_t* b, const char* s, size_t n) {
    if (w_raw(b, s, n)) return -1;
    return w_u8(b, 0);
}

/* Vector length as the wire's int32 count ('limit beyond 2^31-1). */
static int w_count(q_wire_wbuf_t* b, int64_t len) {
    if (len < 0 || len > INT32_MAX)
        return wbuf_fail(b, q_err(QE_LIMIT));
    return w_i32(b, (int32_t)len);
}

/* char vector object: 0x0a attrs count bytes.  Callers holding raw bytes rather than a value pass
 * attrs 0 — there is nothing to read an attribute off. */
static int w_charvec(q_wire_wbuf_t* b, const char* s, int64_t n, uint8_t attrs) {
    if (w_u8(b, 10) || w_u8(b, attrs) || w_count(b, n)) return -1;
    return w_raw(b, s, (size_t)n);
}

/* ray_arena_str_at stores the trailing NUL for both short and long symbols,
 * so one append writes the whole wire spelling. Unknown ids encode as empty. */
static int w_sym(q_wire_wbuf_t* b, ray_t* s) {
    if (!s || RAY_IS_ERR(s)) return w_u8(b, 0);
    return w_raw(b, ray_str_ptr(s), ray_str_len(s) + 1);
}

/* A repeat in a long vector can reuse both the pointer and wire length.
 * The spelling stays valid across symbol table growth. */
#define Q_WIRE_SYM_MEMO_SLOTS 16384     /* at 256, 1,000 distinct symbols collided enough to undo the gain */

static int w_sym_vec(q_wire_wbuf_t* b, ray_t* x) {
    typedef struct { int64_t pos; const char* s; size_t n; } slot_t;
    int64_t n = q_count(x);
    slot_t* memo = n > Q_WIRE_SYM_MEMO_SLOTS ? (slot_t*)ray_alloc_raw(Q_WIRE_SYM_MEMO_SLOTS * sizeof *memo) : NULL;
    if (!memo) {
        for (int64_t i = 0; i < n; i++)
            if (w_sym(b, ray_sym_vec_cell(x, i))) return -1;
        return 0;
    }
    for (int k = 0; k < Q_WIRE_SYM_MEMO_SLOTS; k++)    /* empty: a position that maps to another slot, so no cell hits it */
        memo[k] = (slot_t){ k + 1, NULL, 0 };
    int rc = 0;
    for (int64_t i = 0; i < n && rc == 0; i++) {
        int64_t pos = ray_read_sym(ray_data(x), i, RAY_SYM, x->attrs);
        slot_t* m = &memo[(uint64_t)pos % Q_WIRE_SYM_MEMO_SLOTS];
        if (m->pos == pos) { rc = w_raw(b, m->s, m->n); continue; }
        ray_t* s = ray_sym_vec_cell(x, i);
        if (s && !RAY_IS_ERR(s)) *m = (slot_t){ pos, ray_str_ptr(s), ray_str_len(s) + 1 };
        rc = w_sym(b, s);
    }
    ray_free_raw(memo);
    return rc;
}

/* Primitives kdb sends as the calling lambda in context Q "for IPC compatibility" (ref/hopen.md:51), and reads
 * back by code: kdb 5 wrote these bytes beside the names it prints (kdb-q-ext-vscode corpus.ipc.json:304-305). */
static const struct { uint8_t cls, code; const char* src; } KDB_LAMBDA_CODES[] = {
    { 101, 42, "{var x}" }, { 101, 43, "{dev x}" }, { 101, 44, "{hopen x}" },
    { 102, 35, "{cov[x;y]}" }, { 102, 36, "{cor[x;y]}" },
};
#define KDB_LAMBDA_N (sizeof KDB_LAMBDA_CODES / sizeof KDB_LAMBDA_CODES[0])

/* kdb primitive: class byte (101 unary / 102 binary / 103 iterator) + code. */
static int w_prim(q_wire_wbuf_t* b, uint8_t cls, uint8_t code) {
    for (size_t i = 0; i < KDB_LAMBDA_N; i++)
        if (KDB_LAMBDA_CODES[i].cls == cls && KDB_LAMBDA_CODES[i].code == code)
            return (w_u8(b, 100) || w_cstr(b, "Q", 1) ||
                    w_charvec(b, KDB_LAMBDA_CODES[i].src, (int64_t)strlen(KDB_LAMBDA_CODES[i].src), 0)) ? -1 : 0;
    return (w_u8(b, cls) || w_u8(b, code)) ? -1 : 0;
}

/* lambda 100h context: the carrier's defining `\d` namespace, dotless like
 * kdb's lambda structure spells it (eval/value.qcmd: `test`, not `.test`);
 * NUL alone for root. */
static int w_lambda_ctx(q_wire_wbuf_t* b, ray_t* ctx) {
    ray_t* s = ctx ? ray_sym_str(ctx->i64) : NULL;    /* borrowed */
    if (!s || RAY_IS_ERR(s)) return w_u8(b, 0);
    const char* p = ray_str_ptr(s);
    size_t n = ray_str_len(s);
    if (n && p[0] == '.') { p++; n--; }
    return w_cstr(b, p, n);
}

/* A C function on the wire is its closed `2:` call as a root 100h lambda, `{[x;y] (`LIB 2:(`FN;2))[x;y]}` (D501a):
 * any kdb peer decodes it, and it fails honestly there only when called.  LIB `pq` names this process's own library
 * natives.
 * w_dl_call and dl_call_scan own the template together; a byte changed in one must change in the other. */
#define DL_PARAMS "xyzabcde"
#define DL_PARAM_LIST "x;y;z;a;b;c;d;e"   /* DL_PARAMS as a lambda's parameter list: rank r is its first 2r-1 bytes */

/* the leading run of p a name in the template may hold — a library name also takes a path's `:` and `/` */
static size_t dl_name_len(const char* p, size_t n, int lib) {
    size_t i = 0;
    for (; i < n; i++) {
        char c = p[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '.' ||
              (lib && (c == ':' || c == '/'))))
            break;
    }
    return i;
}

/* A library native is bound under a namespace path (`.ffi.c.bind`); a root name (`aj`, `show`, `parse`) is a q
 * keyword, which is the language rather than our library, so it never travels as a `pq` function (owner 2026-09-26). */
static int dl_library_native(const char* p, size_t n) { return n > 1 && p[0] == '.'; }

static int w_dl_call(q_wire_wbuf_t* b, int64_t lib_sym, int64_t fn_sym, int64_t rank) {
    ray_t* ls = ray_sym_str(lib_sym);                 /* borrowed, both */
    ray_t* fs = fn_sym ? ray_sym_str(fn_sym) : NULL;
    if (!ls || RAY_IS_ERR(ls) || !fs || RAY_IS_ERR(fs)) return wbuf_fail(b, q_err(QE_NYI));
    const char* lib = ray_str_ptr(ls);
    const char* fn  = ray_str_ptr(fs);
    size_t ln = ray_str_len(ls), fnn = ray_str_len(fs);
    if (rank < 1 || rank > (int64_t)strlen(DL_PARAMS) || !ln || !fnn ||
        dl_name_len(lib, ln, 1) != ln || dl_name_len(fn, fnn, 0) != fnn)
        return wbuf_fail(b, q_err(QE_NYI));
    int pn = (int)(2 * rank - 1);
    size_t cap = ln + fnn + 2 * (size_t)pn + 32;
    char* s = (char*)ray_alloc_raw(cap);
    if (!s) return wbuf_fail(b, q_err(QE_WSFULL));
    int n = snprintf(s, cap, "{[%.*s] (`%.*s 2:(`%.*s;%d))[%.*s]}", pn, DL_PARAM_LIST, (int)ln, lib, (int)fnn, fn,
                     (int)rank, pn, DL_PARAM_LIST);
    int rc = (w_u8(b, 100) || w_u8(b, 0) || w_charvec(b, s, n, 0)) ? -1 : 0;
    ray_free_raw(s);
    return rc;
}

/* A keyword native kdb writes as no primitive travels as the root lambda that calls it, spelled by rank (owner
 * 2026-11-07), which the decoder maps back to the native, so `(-9!-8!mod)~mod`.  A keyword kdb writes as a
 * structure needs nothing here: its value IS that structure.  Past z, implicit parameters run out: the lambda names
 * its own */
static int kw_lambda_text(const char* nm, size_t n, int rank, char* out, size_t cap) {
    if (!n || !((nm[0] >= 'a' && nm[0] <= 'z') || (nm[0] >= 'A' && nm[0] <= 'Z')) || dl_name_len(nm, n, 0) != n ||
        memchr(nm, '.', n) || rank < 1 || rank > (int)strlen(DL_PARAMS))
        return 0;
    int pn = 2 * rank - 1;
    int k = rank == 1 ? snprintf(out, cap, "{%.*s x}", (int)n, nm)
          : rank == 2 ? snprintf(out, cap, "{x %.*s y}", (int)n, nm)
          : rank == 3 ? snprintf(out, cap, "{%.*s[%.*s]}", (int)n, nm, pn, DL_PARAM_LIST)
                      : snprintf(out, cap, "{[%.*s] %.*s[%.*s]}", pn, DL_PARAM_LIST, (int)n, nm, pn, DL_PARAM_LIST);
    return k > 0 && (size_t)k < cap ? k : 0;
}

/* a VARY native's rank is the one it was bound at */
static int kw_name(ray_t* x, const char** nm, size_t* n, int* rank) {
    q_provenance_t pv;
    int nrank = 0;
    int64_t nat = q_env_native_name(x, &nrank);
    *rank = x->type == RAY_VARY ? nrank : (int)q_eval_apply_rank(x);
    if (q_registry_provenance(x, &pv) && pv.spelling) {
        *nm = pv.spelling;
        *n = strlen(pv.spelling);
        return 1;
    }
    ray_t* s = nat ? ray_sym_str(nat) : NULL;         /* borrowed */
    if (!s || RAY_IS_ERR(s)) return 0;
    *nm = ray_str_ptr(s);
    *n = ray_str_len(s);
    return 1;
}

/* The one classification of a keyword native with no primitive code: `type` and `value` answer through it too, so
 * wire, type and value never disagree (Dffqch) */
int q_wire_keyword_lambda(ray_t* x, char* out, size_t cap) {
    if (!x || (x->type != RAY_UNARY && x->type != RAY_BINARY && x->type != RAY_VARY) || q_registry_kdb_op_of(x, NULL) >= 0)
        return 0;
    int rank = 0;
    int64_t nat = q_env_native_name(x, &rank);
    ray_t* ns = nat ? ray_sym_str(nat) : NULL;    /* borrowed */
    if (ns && !RAY_IS_ERR(ns) && dl_library_native(ray_str_ptr(ns), ray_str_len(ns))) return 0;
    const char* nm;
    size_t n;
    return kw_name(x, &nm, &n, &rank) ? kw_lambda_text(nm, n, rank, out, cap) : 0;
}

/* A 20h vector inside an image bound for disk keeps its domain: tag 21, the domain name, then 32-bit positions —
 * the bytes kdb gives a flat table's enum column (the data-file-viewer corpus `enumerated.kdb`; 21..76 is the 32-bit
 * enum space, releases/ChangesIn3.6.md:39).  A position that needs more than 32 bits has no encoding here. */
#define Q_WIRE_DISK_ENUM      21
#define Q_WIRE_DISK_ENUM_LAST 76
static int w_disk_enum(q_wire_wbuf_t* b, ray_t* x) {
    ray_t* nm = ray_sym_str(q_enum_domain(x));        /* borrowed */
    int64_t n = q_count(x);
    if (!nm) return wbuf_fail(b, q_err(QE_TYPE));
    if (n > INT32_MAX) return wbuf_fail(b, q_err(QE_LIMIT));
    if (w_u8(b, Q_WIRE_DISK_ENUM) || w_raw(b, ray_str_ptr(nm), ray_str_len(nm)) || w_u8(b, 0) ||
        w_u8(b, q_attr_byte(x)) || w_i32(b, (int32_t)n))
        return -1;
    return q_wire_write_enum32(b, x);
}

int q_wire_write_enum32(q_wire_wbuf_t* b, ray_t* x) {
    const int64_t* pos = x->type == -RAY_ENUM ? &x->i64 : (const int64_t*)ray_data(x);
    for (int64_t i = 0, n = q_count(x); i < n; i++) {
        if (pos[i] != NULL_I64 && (pos[i] < 0 || pos[i] > INT32_MAX)) return wbuf_fail(b, q_err(QE_LIMIT));
        if (w_i32(b, pos[i] == NULL_I64 ? NULL_I32 : (int32_t)pos[i])) return -1;
    }
    return 0;
}

int q_wire_write_obj(q_wire_wbuf_t* b, ray_t* x) {
    if (b->err) return -1;
    if (!x) return wbuf_fail(b, q_err(QE_TYPE));
    if (g_wire_depth >= Q_WIRE_MAX_DEPTH)
        return wbuf_fail(b, q_err(QE_LIMIT));
    /* IPC sends enum values (basics/ipc.md:391). An unbound domain sends positions. */
    if (b->disk && x->type == RAY_ENUM) return w_disk_enum(b, x);
    if (q_enum_is(x)) {
        ray_t* r = q_enum_val_image(x);
        if (!r || RAY_IS_ERR(r)) return wbuf_fail(b, r ? r : q_err(QE_TYPE));
        int rrc = q_wire_write_obj(b, r);
        ray_release(r);
        return rrc;
    }
    g_wire_depth++;
    int rc = -1;

    /* error -128h — kdb sends the FULL error text (q_err_text: signal/name
     * payload, else the untruncated class name, e.g. 'mismatch' not 'mismatc'). */
    if (RAY_IS_ERR(x)) {
        int64_t tn = 0;
        const char* text = q_err_text(x, &tn);
        rc = (w_u8(b, 0x80) || w_cstr(b, text ? text : "", (size_t)tn)) ? -1 : 0;
        goto out;
    }
    /* (::) is kdb's unary primitive 0 (the identity); the projection hole is its 0xff (lodash.q:72) */
    if (RAY_IS_NULL(x) || Q_IS_HOLE(x)) {
        rc = w_prim(b, 101, Q_IS_HOLE(x) ? 0xff : 0);
        goto out;
    }
    /* RAY_QFN carriers — iterators are kdb 103h by adverb id (q_registry.h's
     * canonical 0=' .. 5=\: order IS c.java's IterationOperator table);
     * lambdas serialize BY SOURCE as kdb 100h (context + source text; decode
     * re-evaluates through q_parse -> q_eval); projection 104h carries its
     * head and every WRITTEN slot, a hole as 101h 0xff (`+[1;]` is three items
     * as c.java reads it, `+[1]` two), composition 105h and derived function
     * 106h+adv ref/value.md's read-out, framed as K.java's KArrayBase writes
     * it — a BARE int32 count, no attrs byte — with an Adverb's lone operand
     * needing no count at all. */
    if (x->type == RAY_QFN) {
        q_valence_t pval = Q_DYADIC;
        int pcode = q_registry_kdb_op_of(x, &pval);   /* a q.q-hosted primitive (`wsum`) */
        if (pcode >= 0) {
            rc = w_prim(b, pval == Q_MONADIC ? 101 : 102, (uint8_t)pcode);
            goto out;
        }
        int adv = q_eval_apply_iter_id(x);
        if (adv >= 0) {
            rc = w_prim(b, 103, (uint8_t)adv);
            goto out;
        }
        ray_t* src = q_eval_apply_lambda_src(x);      /* borrowed */
        if (src) {
            ray_t* lctx = NULL;
            q_eval_apply_lambda_parts(x, NULL, NULL, &lctx);
            rc = (w_u8(b, 100) || w_lambda_ctx(b, lctx) ||
                  w_charvec(b, ray_str_ptr(src), (int64_t)ray_str_len(src), 0)) ? -1 : 0;
            goto out;
        }
        q_car_kind_t kind = q_eval_apply_carrier_kind(x);
        switch (kind) {
        case Q_EVAL_CAR_PROJ: {
            int64_t n = q_eval_apply_proj_nslots(x);
            while (n > 0 && !q_eval_apply_proj_arg(x, n - 1)) n--;
            rc = (w_u8(b, 104) || w_i32(b, (int32_t)(n + 1)) || q_wire_write_obj(b, q_eval_apply_car_head(x))) ? -1 : 0;
            for (int64_t i = 0; i < n && !rc; i++)
                rc = q_wire_write_obj(b, q_eval_apply_proj_arg(x, i));
            goto out;
        }
        case Q_EVAL_CAR_COMP: case Q_EVAL_CAR_DERIV: {
            ray_t* body = q_eval_carrier_value(x);    /* owned */
            if (!body) { rc = wbuf_fail(b, q_err(QE_WSFULL)); goto out; }
            if (kind == Q_EVAL_CAR_DERIV) {
                rc = (w_u8(b, (uint8_t)(106 + q_eval_apply_deriv_adv(x))) ||
                      q_wire_write_obj(b, body)) ? -1 : 0;
            } else {
                int64_t n = q_count(body);
                rc = (w_u8(b, 105) || w_i32(b, (int32_t)n)) ? -1 : 0;
                for (int64_t i = 0; i < n && !rc; i++)
                    rc = q_wire_write_obj(b, ray_list_get(body, i));
            }
            ray_release(body);
            goto out;
        }
        case Q_EVAL_CAR_KFN: {
            int64_t rank = 0, lib = 0, sym = 0;
            q_eval_apply_kfn_parts(x, NULL, &rank, &lib, &sym);
            rc = w_dl_call(b, lib, sym, rank);
            goto out;
        }
        case Q_EVAL_CAR_NONE: case Q_EVAL_CAR_LAMBDA: case Q_EVAL_CAR_ITER:
        case Q_EVAL_CAR_VIEW: case Q_EVAL_CAR_FOREIGN: break;
        }
        rc = wbuf_fail(b, q_err(QE_NYI));
        goto out;
    }

    int8_t t = x->type;

    /* fn values, wire mode: 101h/102h from the manifest row's kdb_op column; a library native with no code travels
     * as its `2:` call, a keyword native as kdb writes it (q_wire_keyword_lambda). */
    if (t == RAY_UNARY || t == RAY_BINARY || t == RAY_VARY) {
        q_valence_t val = Q_DYADIC;
        int code = q_registry_kdb_op_of(x, &val);
        char kt[Q_WIRE_KW_LAMBDA_CAP];
        int tl = code < 0 ? q_wire_keyword_lambda(x, kt, sizeof kt) : 0;
        int rank = 0;
        int64_t nat = code < 0 && !tl ? q_env_native_name(x, &rank) : 0;
        ray_t* ns = nat ? ray_sym_str(nat) : NULL;    /* borrowed */
        if (!ns || RAY_IS_ERR(ns) || !dl_library_native(ray_str_ptr(ns), ray_str_len(ns))) nat = 0;
        rc = code >= 0 ? w_prim(b, val == Q_MONADIC ? 101 : 102, (uint8_t)code)
           : tl        ? ((w_u8(b, 100) || w_u8(b, 0) || w_charvec(b, kt, tl, 0)) ? -1 : 0)
           : nat       ? w_dl_call(b, ray_sym_intern_runtime("pq", 2), nat, rank)
                       : wbuf_fail(b, q_err(QE_NYI));
        goto out;
    }

    /* ---- atoms (negative type; no attrs byte) ---- */
    if (t < 0) {
        /* -Wswitch is inert on negative tags; switch the recovered POSITIVE
         * tag so it is exhaustive over the value enum (#209 — a new datatype
         * must name its wire tag).  Out-of-band negatives fall to the nyi below. */
        switch ((ray_type_e)-t) {
        case RAY_ENUM: break;   /* unreachable: decayed to syms at entry */
        case RAY_BOOL: rc = (w_u8(b, (uint8_t)-RAY_BOOL) || w_u8(b, x->b8 ? 1 : 0)) ? -1 : 0; goto out;
        case RAY_GUID: rc = (w_u8(b, (uint8_t)-RAY_GUID) || w_raw(b, ray_guid_bytes(x), 16)) ? -1 : 0; goto out;
        case RAY_BYTE_ONLY: rc = (w_u8(b, (uint8_t)-RAY_BYTE_ONLY)  || w_u8(b, x->u8))   ? -1 : 0; goto out;
        case RAY_I16: rc = (w_u8(b, (uint8_t)-RAY_I16) || w_i16(b, x->i16)) ? -1 : 0; goto out;
        case RAY_I32: rc = (w_u8(b, (uint8_t)-RAY_I32) || w_i32(b, x->i32)) ? -1 : 0; goto out;
        case RAY_I64: rc = (w_u8(b, (uint8_t)-RAY_I64) || w_i64(b, x->i64)) ? -1 : 0; goto out;
        case RAY_F32: rc = (w_u8(b, (uint8_t)-RAY_F32) || w_f32(b, (float)x->f64)) ? -1 : 0; goto out;
        case RAY_F64: rc = (w_u8(b, (uint8_t)-RAY_F64) || w_f64(b, x->f64)) ? -1 : 0; goto out;
        case RAY_STR: {
            size_t n = ray_str_len(x);
            const char* p = ray_str_ptr(x);
            /* wire: len 1 -> char atom (kdb "a"); else char vector.  q_wire.h. */
            if (n == 1) rc = (w_u8(b, 0xf6) || w_u8(b, (uint8_t)p[0])) ? -1 : 0;
            else        rc = w_charvec(b, p, (int64_t)n, 0);
            goto out;
        }
        case RAY_SYM: rc = (w_u8(b, (uint8_t)-RAY_SYM) || w_sym(b, ray_sym_str(x->i64))) ? -1 : 0; goto out;
        case RAY_TIMESTAMP: rc = (w_u8(b, (uint8_t)-RAY_TIMESTAMP) || w_i64(b, x->i64)) ? -1 : 0; goto out;
        /* f64-backed temporal: payload is days since 2000.01.01 (kdb 15h).
         * Null is the in-band NaN; 0Wz cannot exist (float canon), so no
         * infinity handling on the write side. */
        case RAY_DATETIME: rc = (w_u8(b, (uint8_t)-RAY_DATETIME) || w_f64(b, x->f64)) ? -1 : 0; goto out;
        /* i32-class temporal atom payloads are read via the i32 union field:
         * producers are mixed (constructors store i64, ray_typed_null stores
         * i32) and only agree through LE aliasing — x->i32 matches the null
         * producer and every other q-layer reader (internal.h). */
        case RAY_DATE: rc = (w_u8(b, (uint8_t)-RAY_DATE) || w_i32(b, x->i32)) ? -1 : 0; goto out;
        case RAY_TIME: rc = (w_u8(b, (uint8_t)-RAY_TIME) || w_i32(b, x->i32)) ? -1 : 0; goto out;
        case RAY_MONTH: rc = (w_u8(b, (uint8_t)-RAY_MONTH) || w_i32(b, x->i32)) ? -1 : 0; goto out;
        case RAY_TIMESPAN: rc = (w_u8(b, (uint8_t)-RAY_TIMESPAN) || w_i64(b, x->i64)) ? -1 : 0; goto out;
        case RAY_MINUTE: rc = (w_u8(b, (uint8_t)-RAY_MINUTE) || w_i32(b, x->i32)) ? -1 : 0; goto out;
        case RAY_SECOND: rc = (w_u8(b, (uint8_t)-RAY_SECOND) || w_i32(b, x->i32)) ? -1 : 0; goto out;
        case RAY_LIST: break;   /* dead: -t >= 1, so tag 0 is never an atom — named for totality */
        case RAY_CHARV:         /* char atom: kdb -10 (0xf6) + payload byte */
            rc = (w_u8(b, 0xf6) || w_u8(b, x->u8)) ? -1 : 0;
            goto out;
        }
        rc = wbuf_fail(b, q_err(QE_NYI));
        goto out;
    }

    /* ---- structural containers (recurse) — kept out of the value-enum switch ---- */
    if (t == RAY_DICT) {
        /* generic recursion — keyed tables (dict of two tables) fall out.  A provider POINTER is a table to its
         * peer, so it takes the mapped-splay envelope (98 over the same pair); the unmarked pair stays a dict.
         * A sorted dict is a TAG, not an attribute byte: 127 (kb/serialization.md:118). */
        ray_t** slots = (ray_t**)ray_data(x);
        if (q_provider_carrier_is(x)) {
            if (w_u8(b, 98) || w_u8(b, 0) || w_u8(b, 99)) goto out;
        } else if (w_u8(b, q_attr_letter(x) == 's' ? Q_WIRE_SORTED_DICT : 99))
            goto out;
        rc = (q_wire_write_obj(b, slots[0]) || q_wire_write_obj(b, slots[1])) ? -1 : 0;
        goto out;
    }
    if (t == RAY_TABLE) {
        /* 0x62 attrs 0x63 symvector(names) list(columns) */
        ray_t** slots = (ray_t**)ray_data(x);
        ray_t* schema = slots[0];                     /* I64 vec of name ids */
        ray_t* cols   = slots[1];                     /* RAY_LIST of columns */
        if (!schema || schema->type != RAY_I64 || !cols || cols->type != RAY_LIST) {
            rc = wbuf_fail(b, q_err(QE_TYPE));
            goto out;
        }
        if (w_u8(b, 98) || w_u8(b, q_attr_byte(x)) || w_u8(b, 99)) goto out;
        if (w_u8(b, (uint8_t)RAY_SYM) || w_u8(b, 0) || w_count(b, q_count(schema))) goto out;
        const int64_t* ids = (const int64_t*)ray_data(schema);
        rc = 0;
        for (int64_t i = 0; i < q_count(schema) && rc == 0; i++)
            rc = w_sym(b, ray_sym_str(ids[i]));
        int64_t dir = q_splay_table_path(x);          /* a mapped splay travels as its flip's dict value */
        if (rc == 0 && dir) {
            ray_t* hs = ray_sym(dir);
            rc = q_wire_write_obj(b, hs);
            ray_release(hs);
        } else if (rc == 0)
            rc = q_wire_write_obj(b, cols);
        goto out;
    }

    /* ---- value vectors — exhaustive over the value band (#209) ---- */
    switch ((ray_type_e)t) {
    case RAY_ENUM: break;       /* unreachable: decayed to syms at entry */
    case RAY_BOOL: case RAY_BYTE_ONLY: case RAY_I16: case RAY_I32: case RAY_I64:
    case RAY_F32:  case RAY_F64: case RAY_GUID:
    case RAY_TIMESTAMP: case RAY_DATE: case RAY_TIME:
    case RAY_MONTH: case RAY_MINUTE: case RAY_SECOND: case RAY_TIMESPAN:
    case RAY_DATETIME: {
        uint8_t vattrs = q_attr_byte(x);
        if (w_u8(b, (uint8_t)t) || w_u8(b, vattrs) || w_count(b, q_count(x))) goto out;
        uint8_t esz = ray_type_sizes[(uint8_t)t];
        const uint8_t* d = (const uint8_t*)ray_data(x);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
        rc = w_raw(b, d, (size_t) q_count(x) * esz);
#else
        rc = 0;
        for (int64_t i = 0; i < q_count(x) && rc == 0; i++) {
            const uint8_t* e = d + (size_t)i * esz;
            switch (esz) {
            case 1: rc = w_u8(b, e[0]); break;
            case 2: { int16_t v; memcpy(&v, e, 2); rc = w_i16(b, v); } break;
            case 4: { int32_t v; memcpy(&v, e, 4); rc = w_i32(b, v); } break;
            case 8: { int64_t v; memcpy(&v, e, 8); rc = w_i64(b, v); } break;
            default: rc = w_raw(b, e, esz); break; /* GUID: byte array */
            }
        }
#endif
        goto out;
    }
    case RAY_STR: {
        /* string column -> kdb list of char vectors (q_wire.h) */
        if (w_u8(b, 0) || w_u8(b, q_attr_byte(x)) || w_count(b, q_count(x))) goto out;
        rc = 0;
        for (int64_t i = 0; i < q_count(x) && rc == 0; i++) {
            size_t n = 0;
            const char* s = ray_str_vec_get(x, i, &n);
            rc = w_charvec(b, s ? s : "", (int64_t)n, 0);
        }
        goto out;
    }
    case RAY_SYM: {
        if (w_u8(b, (uint8_t)RAY_SYM) || w_u8(b, q_attr_byte(x)) || w_count(b, q_count(x))) goto out;
        rc = w_sym_vec(b, x);
        goto out;
    }
    case RAY_LIST: {
        /* WIRE mode: kdb has no boxed homogeneous-atom lists — they ARE
         * typed vectors (a kdb (2i;3i) is 2 3i).  Engine ops (dict vals,
         * map results) box such runs; collapse so the bytes match kdb's
         * canonical form. */
        /* a list of dicts goes as the list q sees (a stored table column); a run of rows that IS a table is one */
        if (!q_type_is_row_list(x)) {
            ray_t* cx = q_list_collapse(x);
            if (cx && !RAY_IS_ERR(cx) && cx->type != RAY_LIST) {
                rc = q_wire_write_obj(b, cx);
                ray_release(cx);
                goto out;
            }
            if (cx && !RAY_IS_ERR(cx)) ray_release(cx);
        }
        uint8_t attrs = q_attr_byte(x);
        if (w_u8(b, 0) || w_u8(b, attrs) || w_count(b, q_count(x))) goto out;
        ray_t** e = (ray_t**)ray_data(x);
        rc = 0;
        for (int64_t i = 0; i < q_count(x) && rc == 0; i++)
            rc = q_wire_write_obj(b, e[i]);
        goto out;
    }
    case RAY_CHARV:         /* char vector: raw kdb tag 10 (len-1 stays a VECTOR
                             * on the wire — the 1-char-string conflation is gone) */
        rc = w_charvec(b, (const char*)ray_data(x), q_count(x),
                       q_attr_byte(x));
        goto out;
    }
    /* value band exhausted above; an out-of-band tag (INDEX 97, or the sparse
     * gap 3) falls here — same 'nyi the old `default:` returned. */
    rc = wbuf_fail(b, q_err(QE_NYI));
    goto out;

out:
    g_wire_depth--;
    return rc;
}

ray_t* q_wire_serialize(ray_t* x, uint8_t msgtype) { return q_wire_serialize_max(x, msgtype, Q_WIRE_MSG_MAX5); }

ray_t* q_wire_serialize_max(ray_t* x, uint8_t msgtype, uint64_t max) {
    ray_retain(x);
    x = q_eval_apply_concrete(x);              /* IPC boundary seam: no lazy on the wire */
    q_wire_wbuf_t b = { .max = max, .root = x };
    /* 8-byte header placeholder: endian=LE, msgtype, uncompressed, pad, len */
    uint8_t hdr[8] = { 0x01, msgtype, 0x00, 0x00, 0, 0, 0, 0 };
    if (w_raw(&b, hdr, 8) || q_wire_write_obj(&b, x)) {
        ray_t* e = q_wire_wbuf_take_err(&b);
        q_wire_wbuf_free(&b);
        ray_release(x);
        return e;
    }
    ray_release(x);
    if (b.len > max || (!b.root && b.len != b.max)) {   /* or the writer disagreed with its measure */
        q_wire_wbuf_free(&b);
        return q_err(QE_LIMIT);
    }
    q_wire_hdr_set_len(b.p, b.len);
    return ray_raw_take(b.p, b.len);
}

ray_t* q_wire_serialize_len(ray_t* x) {
    ray_retain(x);
    x = q_eval_apply_concrete(x);
    uint64_t len;
    ray_t* err = wire_frame_len(x, Q_WIRE_MSG_MAX5, &len);
    ray_release(x);
    return err ? err : ray_i64((int64_t)len);
}

/* ==========================================================================
 * Reader
 * ========================================================================== */

/* Host endianness (compile-time).  The `swap` cursor field is FRAME-vs-HOST:
 * nonzero when the frame's byte order differs from the host's, i.e. the raw
 * fixed-width payload needs per-element byte swaps.  Scalar readers assemble
 * from bytes explicitly, driven by the frame's own endianness (`frame_be`),
 * so they are correct on either host. */
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#define Q_WIRE_HOST_BE 1
#else
#define Q_WIRE_HOST_BE 0
#endif

typedef struct {
    const uint8_t* p;
    size_t rem;
    int    frame_be;    /* frame encoded big-endian (header byte 0 == 0x00) */
    int    swap;        /* frame byte order != host byte order */
    int    top_err_ok;  /* the TOP-LEVEL object decoded as a wire -128h error */
    int    depth0;      /* g_wire_depth at cursor creation (top-level marker) */
    uint8_t mode;       /* q_wire_mode_t: a disk image's attribute bytes are trusted, as kdb trusts them */
    ray_t* verr;        /* the first error that is a value's own, not the structure's (D0731b) */
    int    malformed;   /* a grammar check failed or a request exceeds the image */
    int     fd;         /* a file source: p/rem is a window onto it, frem bytes lie beyond at foff */
    int64_t foff;
    size_t  frem;
    union {
        q_io_zipfd_t* zip;  /* borrowed for compressed files */
        q_wire_lz_t* lz;    /* WIRE_STREAM: a compressed IPC payload, frem bytes still to decode */
    };
    ray_t* zip_error;   /* owned block failure takes priority over decoder truncation */
    union {
        uint8_t* buf;   /* a file source's window */
        uintptr_t rel;  /* disposable input below here is released */
    };
    size_t  cap;
} rcur_t;

#define Q_WIRE_FILE_WINDOW ((size_t)1 << 20)
/* A live read whose bytes are decompressed on demand from c->lz. */
#define WIRE_STREAM ((q_wire_mode_t)(Q_WIRE_DISPOSABLE + 1))
/* a multiple of every base page size, and x86-64's huge page, so a release splits none there */
#define Q_WIRE_RELEASE_GRAIN ((uintptr_t)2 << 20)

static size_t r_left(const rcur_t* c) { return c->rem + c->frem; }

static int r_pread(rcur_t* c, uint8_t* dst, size_t n) {
    if (c->mode == WIRE_STREAM) {
        if (q_wire_lz_read(c->lz, dst, n)) return -1;
    } else if (c->zip) {
        c->zip_error = q_io_zipfd_read_all(c->zip, c->fd, dst, n, c->foff);
        if (c->zip_error) return -1;
    } else if (q_io_pread_all(c->fd, dst, n, c->foff)) return -1;
    c->foff += (int64_t)n;
    c->frem -= n;
    return 0;
}

/* p/rem move to the window's start and hold at least n bytes; a byte a caller still points at before p is gone */
static __attribute__((noinline, cold)) int r_fill(rcur_t* c, size_t n) {
    memmove(c->buf, c->p, c->rem);
    if (n > c->cap) {
        size_t cap = n > 2 * c->cap ? n : 2 * c->cap;
        uint8_t* b = (uint8_t*)realloc(c->buf, cap);
        if (!b) return 0;
        c->buf = b;
        c->cap = cap;
    }
    size_t want = c->cap - c->rem < c->frem ? c->cap - c->rem : c->frem;
    if (r_pread(c, c->buf + c->rem, want)) return 0;
    c->p = c->buf;
    c->rem += want;
    return 1;
}

RAY_INLINE int r_need(rcur_t* c, size_t n) {
    if (RAY_LIKELY(c->rem >= n)) return 1;
    if (n > r_left(c)) { c->malformed = 1; return 0; }
    return r_fill(c, n);
}

/* The first grain of a disposable input: the release mark before anything is consumed. */
static uintptr_t wire_rel_start(const uint8_t* buf) {
    return ((uintptr_t)buf + Q_WIRE_RELEASE_GRAIN - 1) & ~(Q_WIRE_RELEASE_GRAIN - 1);
}

/* Hands the grains wholly behind `at` back to the OS. Called only where no reader holds a pointer behind it, and once
 * a decode succeeds nothing behind it is read again. */
static __attribute__((noinline, cold)) void wire_release(uintptr_t* rel, const uint8_t* at) {
    uintptr_t e = (uintptr_t)at & ~(Q_WIRE_RELEASE_GRAIN - 1);
    ray_vm_release((void*)*rel, e - *rel);
    *rel = e;
}

RAY_INLINE void wire_drop(uintptr_t* rel, const uint8_t* at) {
    if ((uintptr_t)at >= *rel + Q_WIRE_RELEASE_CHUNK) wire_release(rel, at);
}

RAY_INLINE void r_drop(rcur_t* c) { wire_drop(&c->rel, c->p); }

/* Disposable input copied a chunk at a time, so one large vector never holds all its source and destination together;
 * out of line, so a small message's r_take pays one test */
static __attribute__((noinline)) int r_take_disposable(rcur_t* c, uint8_t* dst, size_t n) {
    for (size_t k; n; dst += k, n -= k) {
        k = n < Q_WIRE_RELEASE_CHUNK ? n : Q_WIRE_RELEASE_CHUNK;
        memcpy(dst, c->p, k);
        c->p += k;
        c->rem -= k;
        r_drop(c);
    }
    return 0;
}

/* n bytes into dst: what the window holds, then the rest straight from the file; the caller checked r_left */
RAY_INLINE int r_take(rcur_t* c, uint8_t* dst, size_t n) {
    if (RAY_UNLIKELY(c->mode == Q_WIRE_DISPOSABLE)) return r_take_disposable(c, dst, n);
    size_t k = n < c->rem ? n : c->rem;
    memcpy(dst, c->p, k);
    c->p += k;
    c->rem -= k;
    if (RAY_LIKELY(k == n)) return 0;
    return r_pread(c, dst + k, n - k);
}

static ray_t* rd_attr(rcur_t* c, ray_t* v, uint8_t byte) {
    return c->mode == Q_WIRE_DISK ? q_attr_stamp_disk(v, byte) : q_attr_stamp_byte(v, byte);
}

static uint8_t r_u8(rcur_t* c) { uint8_t v = c->p[0]; c->p++; c->rem--; return v; }

static int16_t r_i16(rcur_t* c) {
    const uint8_t* d = c->p; c->p += 2; c->rem -= 2;
    uint16_t v = c->frame_be ? (uint16_t)((uint16_t)d[0] << 8 | d[1])
                             : (uint16_t)((uint16_t)d[1] << 8 | d[0]);
    int16_t r; memcpy(&r, &v, 2); return r;
}
static int32_t r_i32(rcur_t* c) {
    const uint8_t* d = c->p; c->p += 4; c->rem -= 4;
    uint32_t v = 0;
    for (int i = 0; i < 4; i++)
        v |= (uint32_t)d[i] << (8 * (c->frame_be ? 3 - i : i));
    int32_t r; memcpy(&r, &v, 4); return r;
}
/* Provisional disk interpretation for simple and enum vectors at any depth.
 * List lengths, function arities and IPC counts retain their signed grammar. */
static int64_t r_vec_count(rcur_t* c) {
    int32_t n = r_i32(c);
    return c->mode == Q_WIRE_DISK ? (int64_t)(uint32_t)n : n;
}
static int64_t r_i64(rcur_t* c) {
    const uint8_t* d = c->p; c->p += 8; c->rem -= 8;
    uint64_t v = 0;
    for (int i = 0; i < 8; i++)
        v |= (uint64_t)d[i] << (8 * (c->frame_be ? 7 - i : i));
    int64_t r; memcpy(&r, &v, 8); return r;
}
static float r_f32(rcur_t* c) {
    int32_t v = r_i32(c); float f; memcpy(&f, &v, 4); return f;
}
static double r_f64(rcur_t* c) {
    int64_t v = r_i64(c); double f; memcpy(&f, &v, 8); return f;
}

RAY_INLINE void r_skip_cstr(rcur_t* c, const char** s, size_t* n, const uint8_t* nul) {
    *s = (const char*)c->p;
    *n = (size_t)(nul - c->p);
    c->rem -= *n + 1;
    c->p = nul + 1;
}

static __attribute__((noinline, cold)) int r_cstr_fill(rcur_t* c, const char** s, size_t* n, size_t after) {
    size_t seen = 0;
    const uint8_t* nul;
    while (!(nul = (const uint8_t*)memchr(c->p + seen, 0, c->rem - seen))) {
        seen = c->rem;
        if (!r_need(c, seen + 1)) return -1;
    }
    size_t k = (size_t)(nul - c->p);
    if (!r_need(c, k + 1 + after)) return -1;
    r_skip_cstr(c, s, n, c->p + k);
    return 0;
}

/* NUL-terminated string; returns length via *n, advances past the NUL, and holds the `after` bytes that follow the
 * NUL in the window.  -1 when no NUL inside the remaining bytes. */
RAY_INLINE int r_cstr(rcur_t* c, const char** s, size_t* n, size_t after) {
    const uint8_t* nul = (const uint8_t*)memchr(c->p, 0, c->rem);
    if (RAY_UNLIKELY(!nul || after)) return r_cstr_fill(c, s, n, after);
    r_skip_cstr(c, s, n, nul);
    return 0;
}

/* A domain error can also come from a failed pread or a decoded value.
 * Only the grammar checks can tell the file reader a retry cannot help. */
static ray_t* rd_malformed(rcur_t* c) {
    c->malformed = 1;
    return q_err(QE_DOMAIN);
}

static ray_t* trunc_err(const char* what) {
    return q_err(QE_DOMAIN);
}

static ray_t* rd_obj(rcur_t* c);

/* A value that cannot be built still leaves its bytes well-formed: note the first such error and stand (::) in its
 * place, so the rest of the payload is still read and a malformed structure behind it still fails as one. */
static ray_t* rd_value_err(rcur_t* c, ray_t* e) {
    if (e && !RAY_IS_ERR(e)) return e;
    if (!e) e = q_err(QE_DOMAIN);
    if (c->verr) ray_error_free(e);
    else c->verr = e;
    return RAY_NULL_OBJ;
}

/* the decode's answer: a structural failure wins over a value error, which wins over the placeholder-bearing value */
static ray_t* rd_finish(rcur_t* c, ray_t* r) {
    if (!c->verr) return r;
    if (r && RAY_IS_ERR(r)) { ray_error_free(c->verr); return r; }
    if (r) ray_release(r);
    return c->verr;
}

RAY_INLINE ray_t* wire_fixed_new(int8_t t, int64_t count) {
    if (count < 0 || ray_type_sizes[(uint8_t)t] == 0) return q_err(QE_DOMAIN);
    ray_t* v = ray_vec_new(t, count);
    if (!v || RAY_IS_ERR(v)) return v ? v : q_err(QE_WSFULL);
    v->len = count;
    return v;
}

/* the payload is in place: byte order, then the sentinel-null flag */
static ray_t* wire_fixed_finish(ray_t* v, int swap) {
    int8_t t = v->type;
    int64_t count = v->len;
    uint8_t esz = ray_type_sizes[(uint8_t)t];
    uint8_t* d = (uint8_t*)ray_data(v);
    if (swap && esz > 1 && t != RAY_GUID) {
        for (int64_t i = 0; i < count; i++) {
            uint8_t* e = d + (size_t)i * esz;
            switch (esz) {
            case 2: { uint16_t u; memcpy(&u, e, 2); u = __builtin_bswap16(u); memcpy(e, &u, 2); } break;
            case 4: { uint32_t u; memcpy(&u, e, 4); u = __builtin_bswap32(u); memcpy(e, &u, 4); } break;
            case 8: { uint64_t u; memcpy(&u, e, 8); u = __builtin_bswap64(u); memcpy(e, &u, 8); } break;
            default: break;
            }
        }
    }
    bool has_nulls = false;
    /* Sentinel-null scan, keyed on the type's payload group.  No `default:` —
     * exhaustive over the value band (#209): a new fixed type must declare
     * whether it carries an in-band sentinel null, or the build refuses. */
    switch ((ray_type_e)t) {
    case RAY_I16: { int16_t* e = (int16_t*)d;
        for (int64_t i = 0; i < count; i++) if (e[i] == NULL_I16) { has_nulls = true; break; } } break;
    case RAY_I32: RAY_TEMPORAL32_CASES: { int32_t* e = (int32_t*)d;
        for (int64_t i = 0; i < count; i++) if (e[i] == NULL_I32) { has_nulls = true; break; } } break;
    case RAY_I64: RAY_TEMPORAL64_CASES: case RAY_ENUM: { int64_t* e = (int64_t*)d;
        for (int64_t i = 0; i < count; i++) if (e[i] == NULL_I64) { has_nulls = true; break; } } break;
    case RAY_F32: { float* e = (float*)d;
        for (int64_t i = 0; i < count; i++) if (e[i] != e[i]) { has_nulls = true; break; } } break;
    case RAY_F64: RAY_TEMPORALF_CASES: { double* e = (double*)d;
        for (int64_t i = 0; i < count; i++) if (e[i] != e[i]) { has_nulls = true; break; } } break;
    case RAY_BOOL: case RAY_BYTE_ONLY: case RAY_GUID: case RAY_CHARV: break;
    /* never reach here: STR/SYM decode on their own paths; LIST is not fixed. */
    case RAY_LIST: case RAY_STR: case RAY_SYM: break;
    }
    if (has_nulls) v->attrs |= RAY_ATTR_HAS_NULLS;
    return v;
}

ray_t* q_wire_fixed_vec(int8_t t, const uint8_t* p, int64_t count, int swap) {
    ray_t* v = wire_fixed_new(t, count);
    if (!v || RAY_IS_ERR(v)) return v;
    memcpy(ray_data(v), p, (size_t)count * ray_type_sizes[(uint8_t)t]);
    return wire_fixed_finish(v, swap);
}

static ray_t* rd_fixed_vec(rcur_t* c, int8_t t) {
    if (!r_need(c, 5)) return trunc_err("vector header");
    uint8_t wattrs = r_u8(c);
    int64_t count = r_vec_count(c);
    uint8_t esz = ray_type_sizes[(uint8_t)t];
    if (count < 0 || (uint64_t)count * esz > r_left(c))
        return rd_malformed(c);
    ray_t* v = wire_fixed_new(t, count);
    if (!v || RAY_IS_ERR(v)) return v;
    if (r_take(c, (uint8_t*)ray_data(v), (size_t)count * esz)) { ray_release(v); return trunc_err("vector payload"); }
    v = wire_fixed_finish(v, c->swap);
    return rd_attr(c, v, wattrs);                     /* owned exclusive; consumes v */
}

static int dl_lit(const char** p, const char* end, const char* lit) {
    size_t k = strlen(lit);
    if ((size_t)(end - *p) < k || memcmp(*p, lit, k) != 0) return 0;
    *p += k;
    return 1;
}

/* a parameter list naming the first *rank of DL_PARAMS in order; *rank 0 = learn it from this list */
static int dl_params(const char** p, const char* end, int* rank) {
    int i = 0;
    for (;;) {
        if (*p == end || i == (int)strlen(DL_PARAMS) || **p != DL_PARAMS[i]) return 0;
        (*p)++; i++;
        if (*p == end || **p != ';') break;
        (*p)++;
    }
    if (*rank && i != *rank) return 0;
    *rank = i;
    return 1;
}

/* w_dl_call's template read back: the value it names when this process already holds it, else NULL — the text
 * then stays an ordinary lambda.  A byte scanner, never q_parse: recognising must not evaluate what it read. */
static ray_t* dl_call_value(const char* s, size_t n) {
    const char* p = s;
    const char* end = s + n;
    int rank = 0;
    if (!dl_lit(&p, end, "{[") || !dl_params(&p, end, &rank) || !dl_lit(&p, end, "] (`")) return NULL;
    const char* lib = p;
    size_t ln = dl_name_len(p, (size_t)(end - p), 1);
    p += ln;
    if (!ln || !dl_lit(&p, end, " 2:(`")) return NULL;
    const char* fn = p;
    size_t fnn = dl_name_len(p, (size_t)(end - p), 0);
    p += fnn;
    char num[4] = { ';', (char)('0' + rank), ')', 0 };
    if (!fnn || !dl_lit(&p, end, num) || !dl_lit(&p, end, ")[") || !dl_params(&p, end, &rank) ||
        !dl_lit(&p, end, "]}") || p != end)
        return NULL;
    if (ln == 2 && memcmp(lib, "pq", 2) == 0) {
        ray_t* v = dl_library_native(fn, fnn) ? q_env_native_get(fn, fnn, rank) : NULL;   /* borrowed */
        if (v) ray_retain(v);
        return v;
    }
    return q_dl_loaded(lib, ln, fn, fnn, rank);
}

/* recognised by rendering the named native's own text, never by parsing s: decoding must not evaluate what it reads */
static ray_t* kw_template_value(const char* s, size_t n) {
    const char* p = s + 1;
    const char* end = s + n;
    if (n < 4 || s[0] != '{') return NULL;
    if (*p == '[') {
        while (p < end && *p != ']') p++;
        p += 2;
    } else if (end - p > 2 && p[0] == 'x' && p[1] == ' ') {
        p += 2;
    }
    if (p >= end) return NULL;
    size_t nn = dl_name_len(p, (size_t)(end - p), 0);
    if (!nn) return NULL;
    ray_t* v = q_registry_lookup_name(p, nn, Q_MONADIC);
    if (!v) v = q_registry_lookup_name(p, nn, Q_DYADIC);
    if (!v) v = q_env_native_get(p, nn, -1);
    char t[Q_WIRE_KW_LAMBDA_CAP];
    int tl = q_wire_keyword_lambda(v, t, sizeof t);
    if (!tl || (size_t)tl != n || memcmp(t, s, n) != 0) return NULL;
    ray_retain(v);
    return v;
}

/* A lambda literal evaluated in scope ns, which is restored on EVERY exit so a decode never moves the session; only
 * a literal is evaluated — its body runs at application, never here; `{x}[…]` would */
static ray_t* rd_lambda_text(rcur_t* c, int64_t ns, const char* sp, size_t n) {
    char* z = (char*)ray_alloc_raw(n + 1);
    if (!z) return q_err(QE_WSFULL);
    memcpy(z, sp, n); z[n] = 0;
    int64_t saved = q_env_scope(ns);
    ray_t* ast = q_parse(z);
    ray_free_raw(z);
    ray_t* lam;
    if (ast && RAY_IS_ERR(ast)) { q_err_drop(); ray_error_free(ast); lam = q_err(QE_BADFUNC); }
    else if (ast && q_eval_apply_carrier_kind(ast) == Q_EVAL_CAR_LAMBDA) { lam = q_eval(ast); ray_release(ast); }
    else { if (ast) ray_release(ast); lam = q_err(QE_BADFUNC); }
    q_env_scope(saved);
    return rd_value_err(c, lam);
}

#define WIRE_SYM_PAR_MIN (32 * RAY_MORSEL_ELEMS)   /* measured at -s 8: below this one thread interns faster */
#define WIRE_SYM_BLOCK   (1024 * RAY_MORSEL_ELEMS)

/* Name i is base[offs[i] .. offs[i+1]-1), its NUL excluded. */
typedef struct { const char* base; const int64_t* offs; int64_t* ids; } wire_syms_t;

static int wire_syms_rows(void* ctx, int64_t start, int64_t end) {
    const wire_syms_t* w = ctx;
    ray_sym_batch_t* batch = ray_sym_batch_new((uint64_t)(end - start));
    int failed = 0;
    for (int64_t i = start; i < end && !failed; i++) {
        w->ids[i] = ray_sym_batch_name(batch, w->base + w->offs[i], (size_t)(w->offs[i + 1] - w->offs[i] - 1));
        failed = w->ids[i] < 0;
    }
    ray_sym_batch_free(batch);
    return failed;
}

/* A large vector on the pool, a block of names at a time: each block bounded in one pass over the window, then
 * interned in tasks, so the window never moves under a pending name and a disposable input is dropped per block;
 * a name crossing the window is read alone.  *done = the names read, 0 when it declines; NULL or the error. */
static ray_t* rd_sym_vec_par(rcur_t* c, int64_t* ids, int64_t count, int64_t* done) {
    *done = 0;
    if (count < ray_pardbg_min(WIRE_SYM_PAR_MIN) || ray_run_plan(count, 1).tasks < 2) return NULL;
    int64_t cap = count < WIRE_SYM_BLOCK ? count : WIRE_SYM_BLOCK;
    int64_t* offs = (int64_t*)ray_alloc_raw((size_t)(cap + 1) * sizeof(int64_t));
    if (!offs) return NULL;
    int64_t i = 0;
    ray_t* bad = NULL;
    while (i < count && !bad) {
        const uint8_t* p = c->p;
        const uint8_t* end = c->p + c->rem;
        int64_t b = 0;
        for (const uint8_t* q = p; b < cap && b < count - i; b++) {
            while (q < end && *q) q++;
            if (q == end) break;
            offs[b] = p - c->p;
            p = ++q;
            offs[b + 1] = p - c->p;
        }
        wire_syms_t w = {(const char*)c->p, offs, ids + i};
        if (b) {
            if (ray_run_any(b, 1, wire_syms_rows, &w)) bad = q_err(QE_WSFULL);
            c->rem -= (size_t)(p - c->p);
            c->p = p;
        } else {
            const char* s; size_t n;
            if (r_cstr(c, &s, &n, 0)) bad = trunc_err("sym vector cell");
            else if ((ids[i] = ray_sym_batch_name(NULL, s, n)) < 0) bad = q_err(QE_WSFULL);
            b = 1;
        }
        i += b;
        if (RAY_UNLIKELY(c->mode == Q_WIRE_DISPOSABLE)) r_drop(c);
    }
    ray_free_raw(offs);
    *done = i;
    return bad;
}

static ray_t* rd_sym_vec(rcur_t* c) {
    if (!r_need(c, 5)) return trunc_err("sym vector header");
    uint8_t wattrs = r_u8(c);
    int64_t count = r_vec_count(c);
    if (count < 0 || (uint64_t)count > r_left(c))
        return rd_malformed(c);
    ray_t* v = ray_vec_new(RAY_SYM, count);   /* W64 runtime-domain */
    if (!v || RAY_IS_ERR(v)) return v ? v : q_err(QE_WSFULL);
    int64_t* ids = (int64_t*)ray_data(v);
    int64_t i;
    ray_t* bad = rd_sym_vec_par(c, ids, count, &i);
    if (bad) { ray_release(v); return bad; }
    ray_sym_batch_t* batch = count > i ? ray_sym_batch_new(count - i) : NULL;
    bool drop = c->mode == Q_WIRE_DISPOSABLE;
    for (; i < count; i++) {
        const char* s; size_t n;
        if (r_cstr(c, &s, &n, 0)) break;
        ids[i] = ray_sym_batch_name(batch, s, n);
        if (RAY_UNLIKELY(drop)) r_drop(c);
        if (RAY_UNLIKELY(ids[i] < 0)) {
            ray_sym_batch_free(batch);
            ray_release(v);
            return q_err(QE_WSFULL);
        }
    }
    v->len = i;
    ray_sym_batch_free(batch);
    if (v->len < count) { ray_release(v); return trunc_err("sym vector cell"); }
    return rd_attr(c, v, wattrs);
}

static ray_t* rd_obj_inner(rcur_t* c) {
    if (!r_need(c, 1)) return trunc_err("type tag");
    uint8_t raw = r_u8(c);
    int8_t t = (int8_t)raw;

    /* ---- atoms ---- */
    if (t < 0) {
        if (-t == 128) {                              /* error -128h (not a value tag) */
            const char* s; size_t n;
            if (r_cstr(c, &s, &n, 0)) return trunc_err("error text");
            /* mark a SUCCESSFULLY decoded top-level wire error so the frame
             * gate can still reject trailing junk (a decode FAILURE error
             * must not be masked by the trailing-bytes check). */
            if (g_wire_depth == c->depth0 + 1) c->top_err_ok = 1;
            return q_err_from_text(s, n);
        }
        /* switch the recovered POSITIVE tag; exhaustive over the value enum
         * (#209 — a new datatype must decode).  Out-of-band negatives fall to
         * the domain error below. */
        switch ((ray_type_e)-t) {
        case RAY_ENUM: break;   /* kdb never sends 20h; receiving it is an error */
        case RAY_BOOL: if (!r_need(c, 1)) return trunc_err("bool"); return ray_bool(r_u8(c) != 0);
        case RAY_GUID: {
            if (!r_need(c, 16)) return trunc_err("guid");
            ray_t* g = ray_guid(c->p);
            c->p += 16; c->rem -= 16;
            return g;
        }
        case RAY_BYTE_ONLY: if (!r_need(c, 1)) return trunc_err("byte");  return ray_u8(r_u8(c));
        case RAY_I16: if (!r_need(c, 2)) return trunc_err("short"); return ray_i16(r_i16(c));
        case RAY_I32: if (!r_need(c, 4)) return trunc_err("int");   return ray_i32(r_i32(c));
        case RAY_I64: if (!r_need(c, 8)) return trunc_err("long");  return ray_i64(r_i64(c));
        case RAY_F32: if (!r_need(c, 4)) return trunc_err("real");  return ray_f32(r_f32(c));
        case RAY_F64: if (!r_need(c, 8)) return trunc_err("float"); return ray_f64(r_f64(c));
        case RAY_CHARV: {                             /* wire -10 -> char atom */
            if (!r_need(c, 1)) return trunc_err("char");
            uint8_t ch = r_u8(c);
            return ray_char(ch);
        }
        case RAY_SYM: {
            const char* s; size_t n;
            if (r_cstr(c, &s, &n, 0)) return trunc_err("sym");
            return ray_sym(ray_sym_intern(s, n));
        }
        case RAY_TIMESTAMP: if (!r_need(c, 8)) return trunc_err("timestamp"); return ray_timestamp(r_i64(c));
        case RAY_DATETIME: if (!r_need(c, 8)) return trunc_err("datetime"); return ray_datetime(r_f64(c));
        case RAY_DATE: if (!r_need(c, 4)) return trunc_err("date"); return ray_date((int64_t)r_i32(c));
        case RAY_TIME: if (!r_need(c, 4)) return trunc_err("time"); return ray_time((int64_t)r_i32(c));
        case RAY_MONTH: if (!r_need(c, 4)) return trunc_err("month"); return ray_month((int64_t)r_i32(c));
        case RAY_TIMESPAN: if (!r_need(c, 8)) return trunc_err("timespan"); return ray_timespan(r_i64(c));
        case RAY_MINUTE: if (!r_need(c, 4)) return trunc_err("minute"); return ray_minute((int64_t)r_i32(c));
        case RAY_SECOND: if (!r_need(c, 4)) return trunc_err("second"); return ray_second((int64_t)r_i32(c));
        case RAY_LIST: break;   /* dead: -t >= 1, tag 0 is never an atom — named for totality */
        case RAY_STR: break;    /* wire byte -21 is not a kdb tag (STR is physical-only) */
        }
        return rd_malformed(c);
    }

    /* ---- vectors ---- */
    if (t >= RAY_BOOL && t <= RAY_TIME) {
        switch (t) {
        case RAY_SYM: return rd_sym_vec(c);
        default: {
            uint8_t esz = ray_type_sizes[(uint8_t)t];
            if (esz == 0)
                return rd_malformed(c);
            return rd_fixed_vec(c, t);
        }
        }
    }
    if (c->mode == Q_WIRE_DISK && t >= Q_WIRE_DISK_ENUM && t <= Q_WIRE_DISK_ENUM_LAST) {
        const char* name; size_t nn;
        if (r_cstr(c, &name, &nn, 5)) return trunc_err("enum vector header");
        uint8_t wattrs = r_u8(c);
        int64_t count = r_vec_count(c);
        if (!nn || count < 0 || (uint64_t)count > r_left(c) / 4) return rd_malformed(c);
        size_t nb = (size_t)count * 4;
        if (nb <= c->rem) {
            ray_t* v = q_enum_from_indices(ray_sym_intern_runtime(name, nn), c->p, count, 4);
            c->p += nb; c->rem -= nb;
            return rd_attr(c, v, wattrs);
        }
        /* Land i32 positions in the back half of their i64 result. Forward widening reads each position
         * before the output reaches it. r_take never refills the window holding the domain name. */
        ray_t* v = wire_fixed_new(RAY_I64, count);
        if (RAY_IS_ERR(v)) return v;
        uint8_t* indices = (uint8_t*)ray_data(v) + nb;
        if (r_take(c, indices, nb)) { ray_release(v); return trunc_err("enum indices"); }
        return rd_attr(c, q_enum_finish_indices(v, ray_sym_intern_runtime(name, nn), indices, 4), wattrs);
    }

    switch (t) {
    case RAY_LIST: {                                  /* 0h general list */
        if (!r_need(c, 5)) return trunc_err("list header");
        uint8_t attrs = r_u8(c);
        int32_t count = r_i32(c);
        if (count < 0 || (uint64_t)count > r_left(c))    /* every element >= 1 byte */
            return rd_malformed(c);
        ray_t* l = ray_list_new(count);
        if (!l || RAY_IS_ERR(l)) return l ? l : q_err(QE_WSFULL);
        for (int32_t i = 0; i < count; i++) {
            ray_t* e = q_splay_contained(rd_obj(c));   /* an item: a splayed table goes in mapped */
            if (!e || RAY_IS_ERR(e)) { ray_release(l); return e ? e : q_err(QE_DOMAIN); }
            l = ray_list_append(l, e);
            ray_release(e);
            if (!l || RAY_IS_ERR(l)) return l ? l : q_err(QE_WSFULL);
        }
        if (q_type_is_row_list(l)) return rd_attr(c, l, attrs);   /* the writer's list of dicts */
        ray_t* out = q_list_collapse(l);              /* owned; parser-identical shape */
        ray_release(l);
        return rd_attr(c, out, attrs);
    }
    case 99: case Q_WIRE_SORTED_DICT: {               /* dict / sorted dict */
        ray_t* k = rd_obj(c);
        if (!k || RAY_IS_ERR(k)) return k ? k : q_err(QE_DOMAIN);
        ray_t* v = rd_obj(c);
        if (!v || RAY_IS_ERR(v)) { ray_release(k); return v ? v : q_err(QE_DOMAIN); }
        int64_t kl = k->type == RAY_TABLE ? q_count(k)
                   : (ray_is_vec(k) || k->type == RAY_LIST || k->type == RAY_ENUM) ? q_count(k) : -1;
        int64_t vl = v->type == RAY_TABLE ? q_count(v)
                   : (ray_is_vec(v) || v->type == RAY_LIST || v->type == RAY_ENUM) ? q_count(v) : -1;
        if (kl < 0 || vl < 0 || kl != vl) {
            /* `cols!`sym` is the ONE unconformed dict `!` makes (ref/flip-splayed.md) */
            if (k->type == RAY_SYM && v->type == -RAY_SYM) return ray_dict_new(k, v);   /* consumes both */
            ray_release(k); ray_release(v);
            return q_err(QE_LENGTH);
        }
        /* 127 marks the dict itself; the key carries its own byte, but a peer that sends only the tag
         * must not leave `attr` saying `s while the lookup refuses to step (ref/apply.md:308). */
        if (t == Q_WIRE_SORTED_DICT) k = q_attr_stamp_trusted(k, 's');
        ray_t* d = ray_dict_new(k, v);                /* consumes both */
        return t == Q_WIRE_SORTED_DICT ? q_attr_stamp_trusted(d, 's') : d;
    }
    case 98: {                                        /* table */
        if (!r_need(c, 2)) return trunc_err("table header");
        uint8_t wattrs = r_u8(c);
        if (r_u8(c) != 99)
            return rd_malformed(c);
        ray_t* keys = rd_obj(c);
        if (!keys || RAY_IS_ERR(keys)) return keys ? keys : q_err(QE_DOMAIN);
        if (keys->type != RAY_SYM) {
            ray_release(keys);
            return rd_malformed(c);
        }
        ray_t* cols = rd_obj(c);
        if (!cols || RAY_IS_ERR(cols)) { ray_release(keys); return cols ? cols : q_err(QE_DOMAIN); }
        if (cols->type == -RAY_SYM) {                 /* 98 over (99: cols; sym): the flip law, off the spelling —
                                                       * `:dir/ re-opens the mapping, `name stays unresolved,
                                                       * `:pq:duckdb:db:t/ rebinds the pointer */
            ray_t* t = q_splay_flip(keys, cols->i64);
            if (!t) t = q_provider_flip(keys, cols->i64);
            ray_release(keys); ray_release(cols);
            return t ? t : q_err(QE_DOMAIN);
        }
        bool valid = cols->type == RAY_LIST && q_count(cols) == q_count(keys);
        /* Check the new interpretation against sibling lengths without changing
         * how existing small ragged images load. */
        if (valid && c->mode == Q_WIRE_DISK && q_count(cols) > 1) {
            int64_t rows = q_count(ray_list_get(cols, 0));
            for (int64_t i = 1; i < q_count(cols); i++) {
                int64_t n = q_count(ray_list_get(cols, i));
                if (n != rows && (rows > INT32_MAX || n > INT32_MAX)) { valid = false; break; }
            }
        }
        if (!valid) {
            ray_release(keys); ray_release(cols);
            return rd_malformed(c);
        }
        ray_t* tbl = ray_table_new(q_count(keys));
        for (int64_t i = 0; i < q_count(keys) && tbl && !RAY_IS_ERR(tbl); i++)
            tbl = ray_table_add_col(tbl, ray_vec_get_sym_id(keys, i),
                                    ray_list_get(cols, i));   /* col NOT consumed */
        ray_release(keys);
        ray_release(cols);
        return tbl ? rd_attr(c, tbl, wattrs) : q_err(QE_WSFULL);
    }
    case 100: {                                       /* lambda: context + source */
        const char* ctx; size_t ctxn;
        if (r_cstr(c, &ctx, &ctxn, 0)) return trunc_err("lambda context");
        int qctx = ctxn == 1 && ctx[0] == 'Q';   /* ctx points into the window, which the source read moves */
        /* The sender's `\d` context is the lambda's SCOPE (dotless on the wire, empty = root).  It need not
         * exist here — a scope is a name, as after a local `\d .new` — so an unqualified global in the body
         * resolves or fails at EVALUATION against the receiver's copy, never at decode (owner 2026-09-18).
         * What `\d` could never set (a non-identifier segment) is a malformed frame. */
        int64_t ns = 0;
        if (ctxn) {
            char nb[64];
            if (ctxn + 1 >= sizeof nb || !q_env_ctx_ok(ctx, ctxn)) return q_err(QE_NAME);
            nb[0] = '.';
            memcpy(nb + 1, ctx, ctxn);
            ns = ray_sym_intern_runtime(nb, ctxn + 1);
        }
        ray_t* src = rd_obj(c);
        if (!src || RAY_IS_ERR(src)) return src ? src : q_err(QE_DOMAIN);
        if (src->type == RAY_CHARV || src->type == -RAY_CHARV) {
            /* decoded char vector -> the internal -RAY_STR source carrier */
            ray_t* s2 = q_str_of_charv(src);
            ray_release(src);
            src = s2;
            if (!src || RAY_IS_ERR(src)) return src ? src : q_err(QE_OOM);
        }
        if (src->type != -RAY_STR) {
            ray_release(src);
            return q_err(QE_DOMAIN);
        }
        size_t n = ray_str_len(src);
        const char* sp = ray_str_ptr(src);
        ray_t* known = ctxn ? NULL : dl_call_value(sp, n);
        if (!known && !ctxn) known = kw_template_value(sp, n);
        for (size_t i = 0; !known && qctx && i < KDB_LAMBDA_N; i++)
            if (strlen(KDB_LAMBDA_CODES[i].src) == n && memcmp(KDB_LAMBDA_CODES[i].src, sp, n) == 0) {
                known = q_registry_kdb_op_value(KDB_LAMBDA_CODES[i].code,
                                                KDB_LAMBDA_CODES[i].cls == 101 ? Q_MONADIC : Q_DYADIC);
                if (known) ray_retain(known);
            }
        if (known) { ray_release(src); return known; }
        if (n < 2 || sp[0] != '{') {
            ray_release(src);
            return rd_value_err(c, q_err(QE_BADFUNC));
        }
        ray_t* lam = rd_lambda_text(c, ns, sp, n);
        ray_release(src);
        return lam;
    }
    case 101:                                         /* (::) / unary primitive */
    case 102: {                                       /* binary primitive */
        if (!r_need(c, 1)) return trunc_err("primitive code");
        uint8_t which = r_u8(c);
        if (t == 101 && which == 0) return RAY_NULL_OBJ;
        if (t == 101 && which == 0xff) return Q_HOLE_OBJ;
        ray_t* v = q_registry_kdb_op_value((int)which,
                                           t == 101 ? Q_MONADIC : Q_DYADIC);
        if (!v) return rd_value_err(c, q_err(QE_NYI));
        ray_retain(v);
        return v;
    }
    case 103: {                                       /* iterator, by adverb id */
        if (!r_need(c, 1)) return trunc_err("iterator code");
        ray_t* v = q_registry_iter_value((int)r_u8(c));
        if (!v) return rd_value_err(c, q_err(QE_NYI));
        ray_retain(v);
        return v;
    }
    case 104:                                         /* projection */
    case 105: {                                       /* composition */
        /* A projection is CONSTRUCTED through the apply module's seam; a
         * composition is the compose value folding its parts right to left. */
        if (!r_need(c, 4)) return trunc_err("carrier count");
        int32_t count = r_i32(c);
        if (count < (t == 104 ? 1 : 2) || (uint64_t)count > r_left(c))
            return q_err(QE_DOMAIN);
        ray_t* l = ray_list_new(count);               /* owns every element */
        if (!l || RAY_IS_ERR(l)) return l ? l : q_err(QE_WSFULL);
        for (int32_t i = 0; i < count; i++) {
            ray_t* e = rd_obj(c);
            if (!e || RAY_IS_ERR(e)) { ray_release(l); return e ? e : q_err(QE_DOMAIN); }
            l = ray_list_append(l, e);
            ray_release(e);
            if (!l || RAY_IS_ERR(l)) return l ? l : q_err(QE_WSFULL);
        }
        ray_t** e = (ray_t**)ray_data(l);
        ray_t* r;
        if (t == 105) r = q_eval_apply_value(q_registry_compose_value(), e, count);
        else {
            /* args alias the list, so a decoded hole (0x65ff) becomes the C NULL
             * the carrier reads as one without disowning it; a (::) is a real
             * argument.  The head is never applied here. */
            ray_t** a = (ray_t**)ray_alloc_raw((size_t)count * sizeof *a);
            if (!a) { ray_release(l); return q_err(QE_WSFULL); }
            for (int32_t i = 1; i < count; i++)
                a[i - 1] = Q_IS_HOLE(e[i]) ? NULL : e[i];
            r = q_eval_apply_proj_value(e[0], a, count - 1);
            ray_free_raw(a);
        }
        ray_release(l);
        return rd_value_err(c, r);
    }
    case 106: case 107: case 108: case 109: case 110: case 111: {
        /* applying the iterator recovers the manifest row that the family
         * lift needs and that a lambda operand legitimately has none of */
        ray_t* f = rd_obj(c);
        if (!f || RAY_IS_ERR(f)) return f ? f : q_err(QE_DOMAIN);
        ray_t* it = q_registry_iter_value(t - 106);   /* borrowed */
        ray_t* r = it ? q_eval_apply_value(it, &f, 1) : q_err(QE_NYI);
        ray_release(f);
        return rd_value_err(c, r);
    }
    default:
        return rd_malformed(c);
    }
}

static ray_t* rd_obj(rcur_t* c) {
    if (g_wire_depth >= Q_WIRE_MAX_DEPTH)
        return q_err(QE_DOMAIN);
    g_wire_depth++;
    ray_t* r = rd_obj_inner(c);
    g_wire_depth--;
    return r;
}

/* public contract: `swap` = frame is big-endian (see q_wire.h) */
RAY_INLINE ray_t* rd_top(rcur_t* c, size_t len, size_t* consumed, int swap, q_wire_mode_t mode, int* value_err) {
    c->frame_be = (swap != 0);
    c->swap = (swap != 0) != (Q_WIRE_HOST_BE != 0);
    c->depth0 = g_wire_depth;
    c->mode = (uint8_t)mode;
    ray_t* r = rd_obj(c);
    if (consumed) *consumed = len - r_left(c);
    if (value_err) *value_err = c->verr && !(r && RAY_IS_ERR(r));
    return rd_finish(c, r);
}

ray_t* q_wire_read_obj_ex(const uint8_t* buf, size_t len, size_t* consumed,
                          int swap, q_wire_mode_t mode, int* value_err) {
    rcur_t c = {0};
    c.p = buf;
    c.rem = len;
    if (mode == Q_WIRE_DISPOSABLE) c.rel = wire_rel_start(buf);
    return rd_top(&c, len, consumed, swap, mode, value_err);
}

ray_t* q_wire_read_fd(int fd, struct q_io_zipfd* zip, int64_t off, size_t len, size_t* consumed, int* malformed) {
    if (malformed) *malformed = 0;
    rcur_t c = {0};
    c.cap = len < Q_WIRE_FILE_WINDOW ? len : Q_WIRE_FILE_WINDOW;
    c.buf = (uint8_t*)malloc(c.cap ? c.cap : 1);
    if (!c.buf) return q_err(QE_WSFULL);
    c.p = c.buf;
    c.fd = fd;
    c.zip = zip;
    c.foff = off;
    c.frem = len;
    ray_t* r = rd_top(&c, len, consumed, 0, Q_WIRE_DISK, NULL);
    /* A corrupt block outranks a grammar or value error, even past the end of the decoded object. */
    while (zip && !c.zip_error && c.frem) {
        size_t n = c.frem < c.cap ? c.frem : c.cap;
        if (r_pread(&c, c.buf, n)) break;
    }
    if (c.zip_error) {
        if (r && RAY_IS_ERR(r)) { ray_error_free(r); q_err_drop(); }
        else if (r) ray_release(r);
        r = c.zip_error;
    }
    if (malformed) *malformed = !c.zip_error && c.malformed;
    free(c.buf);
    return r;
}

ray_t* q_wire_read_obj(const uint8_t* buf, size_t len, size_t* consumed, int swap) {
    return q_wire_read_obj_ex(buf, len, consumed, swap, Q_WIRE_LIVE, NULL);
}

/* ===== Phase F: compression codec ========================================
 * Transcribed from javakdb c.java compress()/uncompress() (Apache-2.0, the
 * cleared reference — kx documents the LZ scheme only by implementation).
 * A frame compresses only when its serialized data exceeds 2000 bytes AND the
 * result is under HALF the original; otherwise the input ships unchanged (the
 * give-up path).  Layout:
 * hdr[0..3] (byte2=1), compressed total @4, uncompressed total @8 (both
 * include the 8-byte header and follow the frame's endianness: read either
 * way, written to match the input frame's byte-0), token stream @12. */

ray_t* q_wire_compress(ray_t* frame) {
    if (!frame || frame->type != RAY_BYTE_ONLY)
        return q_err(QE_TYPE);
    const uint8_t* y = (const uint8_t*)ray_data(frame);
    size_t t = (size_t) q_count(frame);
    /* basics/ipc.md gates compression on the serialized DATA exceeding 2000 bytes; the
     * 8-byte message header is not data, so q ships a 2008-byte frame whole.  javakdb
     * c.java gates on the whole frame (`wBuffPos>2000`) — a deliberate divergence. */
    /* Frames over 2 GiB go plain, so the 4-byte uncompressed total below is never read past its signed range. */
    if (t <= 8 + 2000 || t > Q_WIRE_MSG_MAX) { ray_retain(frame); return frame; }
    int be = (y[0] == 0x00);                                /* frame's byte order */
    size_t e = t / 2;                                       /* under-half cap */
    uint8_t* z = (uint8_t*)ray_alloc_raw(e);
    if (!z) return q_err(QE_WSFULL);
    uint8_t i = 0;
    int g;
    size_t f = 0, h0 = 0, h = 0, c = 12, d = 12, p = 0, q, r, s0 = 0, s = 8;
    size_t a[256] = {0};
    memcpy(z, y, 4);
    z[2] = 1;
    z[8 + (be ? 3 : 0)] = (uint8_t)t;                       /* uncompressed total */
    z[8 + (be ? 2 : 1)] = (uint8_t)(t >> 8);
    z[8 + (be ? 1 : 2)] = (uint8_t)(t >> 16);
    z[8 + (be ? 0 : 3)] = (uint8_t)(t >> 24);
    for (; s < t; i = (uint8_t)(i * 2)) {
        if (i == 0) {
            if (d > e - 17) {                               /* give-up: not under half */
                ray_free_raw(z);
                ray_retain(frame);
                return frame;
            }
            i = 1;
            z[c] = (uint8_t)f;
            c = d++;
            f = 0;
        }
        g = (s > t - 3) || (0 == (p = a[h = (uint8_t)(y[s] ^ y[s + 1])])) ||
            (0 != (y[s] ^ y[p]));
        if (0 < s0) { a[h0] = s0; s0 = 0; }
        if (g) { h0 = h; s0 = s; z[d++] = y[s++]; }
        else {
            a[h] = s;
            f |= i;
            p += 2;
            r = s += 2;
            q = s + 255 < t ? s + 255 : t;
            while (y[p] == y[s] && ++s < q) ++p;
            z[d++] = (uint8_t)h;
            z[d++] = (uint8_t)(s - r);
        }
    }
    z[c] = (uint8_t)f;
    q_wire_hdr_set_len(z, d);                               /* compressed total */
    ray_t* out = ray_vec_from_raw(RAY_BYTE_ONLY, z, (int64_t)d);
    ray_free_raw(z);
    return out;
}

/* The uncompressed total a payload claims, header included, or 0 when it is refused. */
static uint32_t wire_usz_checked(const uint8_t* pl, size_t plen, int frame_be) {
    if (plen < 6) return 0;
    uint32_t usz = frame_be ? ((uint32_t)pl[0] << 24 | (uint32_t)pl[1] << 16 | (uint32_t)pl[2] << 8 | pl[3])
                            : ((uint32_t)pl[3] << 24 | (uint32_t)pl[2] << 16 | (uint32_t)pl[1] << 8 | pl[0]);
    if (usz < 9 || usz > Q_WIRE_MSG_MAX) return 0;
    /* bomb guard: a back-reference token is 2 stream bytes writing at most 257 (c.java u()) */
    if ((uint64_t)usz - 8 > (uint64_t)((plen - 4) / 2) * 257) return 0;
    return usz;
}

/* c.java indexes one whole-frame buffer whose [0..8) header is never written: position x of it is out[x - 8], and a
 * back-reference an unset table entry sends below 8 reads zero.  Inbound bytes are attacker-controlled: every stream
 * read and output write is bounds-checked. */
int64_t q_wire_uncompress_into(const uint8_t* pl, size_t plen, int frame_be, uint8_t* out, size_t cap) {
    uint32_t usz = wire_usz_checked(pl, plen, frame_be);
    if (!usz || (size_t)usz - 8 > cap) return -1;
    size_t n = 0, r = 0, f = 0, s = 8, p = 8, d = 4;
    uint32_t i = 0;
    size_t aa[256] = {0};
    while (s < usz) {
        if (i == 0) {
            if (d >= plen) return -1;
            f = pl[d++];
            i = 1;
        }
        if (f & i) {
            if (d + 1 >= plen || s + 2 > usz) return -1;
            r = aa[pl[d++]];
            n = pl[d++];
            if (s + 2 + n > usz) return -1;
            if (r >= 8) for (size_t m = 0; m < 2 + n; m++) out[s + m - 8] = out[r + m - 8];
            else for (size_t m = 0; m < 2 + n; m++) out[s + m - 8] = r + m < 8 ? 0 : out[r + m - 8];
            s += 2;
        } else {
            if (d >= plen) return -1;
            out[s++ - 8] = pl[d++];
        }
        while (p < s - 1) { aa[out[p - 8] ^ out[p - 7]] = p; p++; }
        if (f & i) p = s += n;
        i *= 2;
        if (i == 256) i = 0;
    }
    return d == plen ? (int64_t)usz - 8 : -1;   /* whole-stream consumption, like raw frames */
}

/* Decompress a compressed frame's PAYLOAD (bytes after the 8-byte header: uint32 uncompressed total, then tokens).
 * The claimed size is capped; a corrupt frame returns 'domain, never scribbles. */
ray_t* q_wire_uncompress_payload(const uint8_t* pl, size_t plen, int frame_be) {
    uint32_t usz = wire_usz_checked(pl, plen, frame_be);
    if (!usz)
        return q_err(QE_DOMAIN);
    uint8_t* dst = (uint8_t*)ray_alloc_raw(usz - 8);
    if (!dst) return q_err(QE_WSFULL);
    if (q_wire_uncompress_into(pl, plen, frame_be, dst, usz - 8) < 0) {
        ray_free_raw(dst);
        return q_err(QE_DOMAIN);
    }
    return ray_raw_take(dst, usz - 8);
}

/* The longest back-reference copy: 2 + n bytes, n a byte. */
#define LZ_REF_MAX 257
/* A history this size, and a decode window as large as a file read's, keep the streamed path's scratch fixed. */
#define LZ_WINDOW ((size_t)256 << 10)

/* q_wire_uncompress_into's tokens over a sliding window of output.  A back-reference copies from the position its
 * slot last recorded, however old: a slot whose position slides out of the window first keeps a snapshot of the
 * LZ_REF_MAX bytes there.  The window starts with the 8 header bytes, which read as zero. */
struct q_wire_lz {
    const uint8_t* pl;
    size_t plen, d;
    size_t usz, s, p;          /* positions count from the frame start, header included */
    size_t base, cons, wcap;   /* win[0] is position base; cons is the next position read */
    uint32_t f, i;
    bool bad;
    uintptr_t rel;             /* a disposable stream: tokens below here are released; 0 = the caller keeps them */
    size_t aa[256];
    uint8_t snap[256][LZ_REF_MAX];
    uint8_t win[];
};

/* Tokens until the stream ends or the window has no room for the longest copy. */
static void lz_produce(q_wire_lz_t* z) {
    const uint8_t* pl = z->pl;
    uint8_t* w = z->win;
    size_t plen = z->plen, d = z->d, usz = z->usz, s = z->s, p = z->p, b = z->base;
    size_t lim = b + z->wcap - LZ_REF_MAX;
    uint32_t f = z->f, i = z->i;
    while (s < usz && s <= lim) {
        if (i == 0) {
            if (d >= plen) goto bad;
            f = pl[d++];
            i = 1;
        }
        size_t n = 0;
        if (f & i) {
            if (d + 1 >= plen || s + 2 > usz) goto bad;
            uint8_t h = pl[d++];
            size_t r = z->aa[h];
            n = pl[d++];
            if (s + 2 + n > usz) goto bad;
            const uint8_t* src = r >= b ? w + (r - b) : z->snap[h];
            uint8_t* o = w + (s - b);
            for (size_t m = 0; m < 2 + n; m++) o[m] = src[m];   /* forward: an overlapping copy repeats */
            s += 2;
        } else {
            if (d >= plen) goto bad;
            w[s++ - b] = pl[d++];
        }
        while (p < s - 1) { z->aa[w[p - b] ^ w[p + 1 - b]] = p; p++; }
        if (f & i) p = s += n;
        i *= 2;
        if (i == 256) i = 0;
    }
    z->d = d; z->s = s; z->p = p; z->f = f; z->i = i;
    return;
bad:
    z->bad = true;
}

/* Once every produced byte is read and the window is full: keep the last LZ_REF_MAX, snapshotting each slot that
 * leaves (all LZ_REF_MAX of its bytes are already decoded), then decode on. */
static void lz_advance(q_wire_lz_t* z) {
    size_t nb = z->s - LZ_REF_MAX;
    for (int h = 0; h < 256; h++)
        if (z->aa[h] >= z->base && z->aa[h] < nb) memcpy(z->snap[h], z->win + (z->aa[h] - z->base), LZ_REF_MAX);
    memmove(z->win, z->win + (nb - z->base), LZ_REF_MAX);
    z->base = nb;
    if (z->rel) wire_drop(&z->rel, z->pl + z->d);
    lz_produce(z);
}

q_wire_lz_t* q_wire_lz_open(const uint8_t* pl, size_t plen, int frame_be, size_t window) {
    uint32_t usz = wire_usz_checked(pl, plen, frame_be);
    if (!usz) return NULL;
    window = window < 2 * LZ_REF_MAX ? 2 * LZ_REF_MAX : window > LZ_WINDOW ? LZ_WINDOW : window;
    q_wire_lz_t* z = (q_wire_lz_t*)calloc(1, sizeof *z + window);
    if (!z) return NULL;
    z->pl = pl;
    z->plen = plen;
    z->d = 4;
    z->usz = usz;
    z->s = z->p = z->cons = 8;
    z->wcap = window;
    lz_produce(z);
    return z;
}

int q_wire_lz_read(q_wire_lz_t* z, uint8_t* dst, size_t n) {
    for (;;) {
        size_t k = z->s - z->cons < n ? z->s - z->cons : n;
        memcpy(dst, z->win + (z->cons - z->base), k);
        z->cons += k;
        dst += k;
        n -= k;
        if (!n) return 0;
        if (z->bad || z->s == z->usz) return -1;
        lz_advance(z);
    }
}

bool q_wire_lz_close(q_wire_lz_t* z) {
    while (!z->bad && z->s < z->usz) {
        z->cons = z->s;
        lz_advance(z);
    }
    bool ok = !z->bad && z->d == z->plen;
    free(z);
    return ok;
}

ray_t* q_wire_deserialize(ray_t* bytes) { return q_wire_deserialize_ex(bytes, NULL); }

ray_t* q_wire_deserialize_ex(ray_t* bytes, int* sent_err) {
    if (sent_err) *sent_err = 0;
    if (!bytes || bytes->type != RAY_BYTE_ONLY)
        return q_err(QE_TYPE);
    const uint8_t* p = (const uint8_t*)ray_data(bytes);
    int64_t n = q_count(bytes);
    q_wire_hdr_t h;
    if (n < 9 || q_wire_hdr_read(p, Q_WIRE_MSG_MAX5, &h) || h.total != (uint64_t)n)
        return q_err(QE_DOMAIN);
    int frame_be = h.frame_be;
    const uint8_t* body = p + 8;
    size_t blen = (size_t)(n - 8);
    ray_t* ub = NULL;
    if (h.zip) {
        ub = q_wire_uncompress_payload(body, blen, frame_be);
        if (!ub || RAY_IS_ERR(ub)) return ub ? ub : q_err(QE_WSFULL);
        body = (const uint8_t*)ray_data(ub);
        blen = (size_t) q_count(ub);
    }
    rcur_t c = {0};
    c.p = body;
    c.rem = blen;
    c.frame_be = frame_be;
    c.swap = (frame_be != 0) != (Q_WIRE_HOST_BE != 0);
    c.depth0 = g_wire_depth;
    ray_t* r = rd_obj(&c);
    /* the payload must be exactly one object: reject trailing bytes for
     * ordinary values AND for successfully decoded wire errors (-128h);
     * a decode-failure error passes through untouched. */
    if (r && c.rem != 0 && (!RAY_IS_ERR(r) || c.top_err_ok)) {
        if (RAY_IS_ERR(r)) ray_error_free(r); else ray_release(r);
        r = q_err(QE_DOMAIN);
    }
    if (sent_err && r && RAY_IS_ERR(r) && c.top_err_ok && c.rem == 0) *sent_err = 1;
    if (ub) ray_release(ub);
    return rd_finish(&c, r);
}

ray_t* q_wire_read_compressed(const uint8_t* pl, size_t plen, int frame_be, bool disposable,
                              int* sent_err, int* value_err, bool* corrupt) {
    *sent_err = *value_err = 0;
    *corrupt = true;
    uint32_t usz = wire_usz_checked(pl, plen, frame_be);
    if (!usz) return NULL;
    size_t len = usz - 8;
    rcur_t c = {0};
    ray_t* ub = NULL;
    q_wire_lz_t* lz = NULL;
    /* Streaming pays once the payload outgrows the scratch it needs: the history and a file read's window. */
    if (len <= LZ_WINDOW + Q_WIRE_FILE_WINDOW) {
        ub = q_wire_uncompress_payload(pl, plen, frame_be);
        if (RAY_IS_ERR(ub)) { ray_error_free(ub); return NULL; }
        c.p = (const uint8_t*)ray_data(ub);
        c.rem = len;
    } else {
        c.lz = lz = q_wire_lz_open(pl, plen, frame_be, LZ_WINDOW);
        c.cap = Q_WIRE_FILE_WINDOW;
        c.buf = (uint8_t*)malloc(c.cap);
        if (!lz || !c.buf) {
            if (lz) q_wire_lz_close(lz);
            free(c.buf);
            return NULL;
        }
        c.p = c.buf;
        c.frem = len;
        if (disposable) lz->rel = wire_rel_start(pl);
    }
    size_t consumed = 0;
    int verr = 0;
    ray_t* r = rd_top(&c, len, &consumed, frame_be, lz ? WIRE_STREAM : Q_WIRE_LIVE, &verr);
    *corrupt = lz && !q_wire_lz_close(lz);
    free(c.buf);
    if (ub) ray_release(ub);
    bool whole = consumed == len && !*corrupt;
    if (r && whole && (!RAY_IS_ERR(r) || verr || c.top_err_ok)) {
        *value_err = verr;
        *sent_err = c.top_err_ok;
        return r;
    }
    if (r && RAY_IS_ERR(r)) { ray_error_free(r); q_err_drop(); }   /* a rejected -128h text must not caption 'badmsg */
    else if (r) ray_release(r);
    return NULL;
}
