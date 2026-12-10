// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* q_bang — the single C home for the `!` verb.  Principles:
 *  - Value semantics: values -> values, unit-testable in isolation.  The ONE env touch is the
 *    documented `N!`name` amend, which rides q_table_operand + q_table_operand_set exactly as xkey does.
 *  - q_bang_dispatch owns every INT left operand: 0N show, negative internal
 *    fns (the `-N!` home; q names delegate `name:-N!`), N>=0 enkey; else dict. 
 * 
 * It contains one fully generic ``ray_t* q_bang(ray_t* x, ray_t* y)`` that works on ray_t objects and exactly matches q public API.
 * and for each significant operation it exposes a specialized function with types where possible e.g. ``q_bang_dispatch(int64_t id, ray_t* y)``, ``q_bang_enkey(int64_t nkey, ray_t* y)``.
 * These more specific names are for reuse in the code base. Having the specific types also helps. 
 */
#include "qlang/q_count.h"
#include "qlang/ops/q_bang.h"
#include "qlang/base/q_err.h"
#include "qlang/q_registry_internal.h"  /* q_hsym_wrap, q_attr_wrap, q_type_strict_i64,
                                         * q_type_is_int_atom, q_type_iatom_val, q_table_flatten,
                                         * q_mmu_class/q_math_numeric_matrix/q_lsq_wrap (lsq) */
#include "qlang/q_builtins.h"   /* q_parse_builtin_fn, q_tokens_fn, q_md5_fn, q_dotq_btoa_fn, q_dotq_sha1_fn */
#include "qlang/q_env.h"        /* q_env_scope */
#include "qlang/ops/q_table.h"  /* q_table_operand — a table by value or by name */
#include "qlang/io/q_json.h"       /* q_json_serialize (.j.j), q_json_deserialize (.j.k) */
#include "qlang/net/q_wire.h"       /* q_wire_serialize/_deserialize/_compress, Q_WIRE_ASYNC */
#include "qlang/io/q_io.h"          /* the byte core: hcount's path+size, `-21!` stats */
#include "qlang/io/q_conn.h"        /* q_conn_bang38 — `-38!` socket table */
#include "qlang/io/q_handles.h"     /* q_handles_broadcast/deferred — `-25!` broadcast, `-30!` deferred reply */
#include "qlang/io/q_log.h"         /* q_log_replay — `-11!` streaming execute */
#include "qlang/eval/q_eval.h"  /* q_eval + q_eval_frames_suspend — `-6!` (internal.md: eval); q_eval_reval — `-24!`; get */
#include "qlang/eval/q_dbg.h"   /* q_dbg_trp_dot — `-105!` */
#include "qlang/q_fmt.h"        /* q_fmt_krepr_charv — the `-3!` / 0N! / .Q.s1 text */
#include "qlang/q_console.h"    /* q_console_write — 0N!; q_console_clip — the `-3!` cut */
#include "qlang/ops/q_sys.h"        /* q_sys_ts_apply — `-34!` (.Q.ts) */
#include "qlang/net/q_net.h"   /* q_net_host / q_net_addr — `-12!`/`-13!` */
#include "qlang/net/q_tls.h"   /* q_tls_info — `-26!` */
#include "core/ipc.h"          /* ray_ipc_handle_of_fd — `-26!handle` liveness */
#include "lang/internal.h"      /* ray_dict_fn — the `!` dict kernel */
#include <rayforce.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- multi-statement handlers (VALUE-shaped: borrowed y, OWNED return) ----- */

static ray_t* h_deser(ray_t* y) {                       /* -9! from bytes */
    if (!y || y->type != RAY_BYTE_ONLY)
        return q_err(QE_TYPE);
    return q_wire_deserialize(y);
}

static ray_t* h_zip(ray_t* y) {                         /* -18! compress bytes */
    ray_t* f = q_wire_serialize(y, Q_WIRE_ASYNC);
    if (!f || RAY_IS_ERR(f)) return f;
    ray_t* z = q_wire_compress(f);      /* size + under-half, else f unchanged */
    ray_release(f);
    return z;
}

/* -16!x — reference count of x.  DIVERGENCE: kdb returns the number of q-level
 * aliases bound to a variable (`a:b:c:1 2 3` -> 3); peachq exposes the ray_t
 * heap refcount, which counts internal owners, not source aliases.  The ledger
 * pins peachq's ACTUAL number (smoked), and the PR Decisions flag the gap — we
 * do NOT fabricate kdb's count. */
static ray_t* h_refcnt(ray_t* y) {
    if (!y) return q_err(QE_TYPE);
    return ray_i64((int64_t)y->rc);
}

/* -7!x hcount — ref/hcount.md: file symbol -> size in bytes as a long.  Path
 * norms follow the io family: `:path file sym (leading ':' stripped), charv
 * path tolerated like hopen.  A missing/unstatable file -> 'io (kdb pins
 * path:oserr, unrepresentable in 7-byte codes — the read0 precedent). */
static ray_t* h_hcount(ray_t* y) {
    ray_t* xs = q_str_in(y);            /* charv path -> legacy STR form */
    ray_t* path = q_io_path_operand(xs);
    ray_release(xs);
    if (!path) return q_err(QE_TYPE);
    if (RAY_IS_ERR(path)) return path;
    ray_t* sz = q_io_file_size(path);
    ray_release(path);
    return sz;
}

/* -34!(f;args) — .Q.ts, functional `\ts` (ref/dotq.md#ts-time-and-space).
 * The one operand packs Apply's two: unpack and delegate to the q_sys home. */
static ray_t* h_timespace(ray_t* y) {
    if (!y || y->type != RAY_LIST || q_count(y) != 2)
        return q_err(QE_TYPE);
    return q_sys_ts_apply(ray_list_get(y, 0), ray_list_get(y, 1));
}

/* Format one double to `places` decimals with IEEE754 rounding (C's %.*f is
 * exactly round-half-to-even on the stored binary value — matching kdb's
 * `-27!`, which ignores \P).  Returns an owned RAY_STR (or 'wsfull error).
 * A large-magnitude float can need more than the stack buffer (the integer
 * part is unbounded), so allocate exactly what snprintf reports rather than
 * truncating. */
static ray_t* bang_fmt_one(int places, double y) {
    char stackbuf[512];
    int m = snprintf(stackbuf, sizeof stackbuf, "%.*f", places, y);
    if (m < 0) return ray_charv("", 0);
    if ((size_t)m < sizeof stackbuf) return ray_charv(stackbuf, (int64_t)m);
    char* heap = malloc((size_t)m + 1);
    if (!heap) return q_err(QE_WSFULL);
    snprintf(heap, (size_t)m + 1, "%.*f", places, y);
    ray_t* r = ray_charv(heap, (int64_t)m);
    free(heap);
    return r;
}

/* -27!(x;y) — IEEE754 precision format.  The single operand is a 2-element list
 * `(x;y)`: `x` is an int atom (decimal places), `y` a float atom or float vector;
 * returns a string (atom) or list of strings (vector), formatted with IEEE754
 * rounding, ignoring \P. */
static ray_t* h_format(ray_t* arg) {
    if (!arg || arg->type != RAY_LIST || q_count(arg) != 2)
        return q_err(QE_TYPE);
    ray_t* px = ray_list_get(arg, 0);    /* borrowed */
    ray_t* y  = ray_list_get(arg, 1);    /* borrowed */
    int64_t places64;
    if (px && px->type == -RAY_BOOL) places64 = px->b8;
    else if (!q_type_strict_i64(px, &places64))
        return q_err(QE_TYPE);
    if (places64 < 0) places64 = 0;
    if (places64 > 320) places64 = 320;       /* guard the snprintf width */
    int places = (int)places64;
    if (!y) return q_err(QE_TYPE);
    if (y->type == -RAY_F64) {                 /* float atom -> one string */
        return bang_fmt_one(places, y->f64);
    }
    if (y->type == RAY_F64) {                  /* float vector -> list of strings */
        int64_t len = q_count(y);
        const double* d = (const double*)ray_data(y);
        ray_t* out = ray_list_new(len);
        for (int64_t i = 0; i < len; i++) {
            ray_t* s = bang_fmt_one(places, d[i]);
            if (RAY_IS_ERR(s)) { ray_release(out); return s; }
            ray_list_append(out, s);
            ray_release(s);
        }
        return out;
    }
    return q_err(QE_TYPE);
}

/* ---- the non-negative band: enkey / dict-make ------------------------------ */

/* q enkey/unkey `N!t` (ref/enkey.md): 0 -> a plain table (a plain one answers itself), N>0 -> key the
 * first N columns of a SIMPLE table — an already-keyed one is 'type, N >= column count 'length
 * (ref/dict.md:66-68).  A table NAME amends the global and answers the name.  Consumes nothing. */
ray_t* q_bang_enkey(int64_t nkey, ray_t* y) {
    int64_t sym;
    ray_t* t = q_table_operand(y, &sym);
    if (!t || (nkey > 0 && t->type != RAY_TABLE)) return q_err(QE_TYPE);
    ray_t* r = q_table_flatten(t);
    if (!r || RAY_IS_ERR(r)) return r;
    if (nkey > 0) {
        int64_t nc = ray_table_ncols(r);
        if (nkey >= nc) { ray_release(r); return q_err(QE_LENGTH); }
        ray_t* kt = ray_table_new(nkey);
        ray_t* vt = ray_table_new(nc - nkey);
        for (int64_t c = 0; c < nc && !RAY_IS_ERR(kt) && !RAY_IS_ERR(vt); c++) {
            int64_t nm = ray_table_col_name(r, c);
            ray_t* col = ray_table_get_col_idx(r, c);
            if (c < nkey) kt = ray_table_add_col(kt, nm, col);
            else          vt = ray_table_add_col(vt, nm, col);
        }
        ray_release(r);
        if (RAY_IS_ERR(kt)) { ray_release(vt); return kt; }
        if (RAY_IS_ERR(vt)) { ray_release(kt); return vt; }
        r = ray_dict_new(kt, vt);
    }
    return q_table_operand_set(y, sym, r);
}

/* q `x!y` — dict make.  One `count` gate covers vector!vector AND table!table
 * (rows).  ()!() is the empty dict; a keyed table is a table!table dict.  vals
 * pass through as-is (rayfall `dict` broadcasts/boxes). */
static ray_t* dict_pair(ray_t* x, ray_t* y) {
    /* `cols!`:dir/` or `cols!`name` — a key list against ONE symbol atom, the flip of a splayed or partitioned
     * table (ref/flip-splayed.md, ref/dotq.md `+`sym`time`num!`tt`); the count gate does not apply. Any key list,
     * not only symbols: TorQ wdb.q:494 `exec (w!x)` keys handles to one proctype (owner 2026-11-15) */
    if ((ray_is_vec(x) || x->type == RAY_LIST) && y->type == -RAY_SYM) {
        ray_retain(x);
        ray_retain(y);
        return ray_dict_new(x, y);               /* consumes both retains */
    }
    /* a dict is not a list (ref/dict.md:22, owner 2026-09-13): 'type, whatever its count says */
    if (q_type_is_dict(x) || q_type_is_dict(y))
        return q_err(QE_TYPE);
    if (q_count(x) != q_count(y))
        return q_err(QE_LENGTH);
    /* nor is an atom (owner 2026-09-13): the 1-count match is no licence to enlist it */
    if (x->type < 0 || y->type < 0)
        return q_err(QE_TYPE);
    /* a table IS a list of rows: table!table is the keyed table, `t!list` keys by rows, `list!t` the xtab shape */
    if (q_type_is_table(x) || q_type_is_table(y)) {
        ray_retain(x);
        ray_retain(y);
        return ray_dict_new(x, y);               /* consumes both retains */
    }
    /* An EMPTY dict is built directly: rayfall's dict rejects the empty general
     * list (`()!()`) and drops a typed empty's domain, but `` type value
     * (`long$())!`symbol$() `` must stay 11h. */
    if (q_count(y) == 0) {
        ray_retain(x);
        ray_retain(y);
        return ray_dict_new(x, y);               /* consumes both retains */
    }
    /* No type test on either side: "the items of the key ... can be of any
     * datatype" (ref/dict.md).  The sniff that used to sit here routed a
     * general-list key through rayfall's `dict`, whose own "keys must be a
     * vector" guard then rejected every mixed, nested or function-valued key
     * ((1;::), (1;`a), (("ab";"cd"))). */
    ray_retain(x);
    ray_retain(y);
    return ray_dict_new(x, y);
}

/* OWNER RULING 2026-08-05: ``!() is "a dict from 2 item symbol list, to two
 * item general lists" — `type each value ``!()` answers `0 0h`.  The narrowest
 * law giving that: an EMPTY GENERAL LIST value side CONFORMS to
 * `(count x)#enlist()`, which is exactly #407's Take fill.
 * The ruling speaks of a key LIST, so the conform asks for one — which rules
 * out an ATOM key (owner ruling 2026-08-06: ``a!()` is NOT valid kdb; it takes
 * the plain count law and signals what ``a!(1;2)` does), and with it the table
 * and dict key sides.  A typed empty (`long$()) value side is untouched too. */
static ray_t* bang_make_dict(ray_t* x, ray_t* y) {
    int64_t nk = q_count(x);
    int keylist = ray_is_vec(x) || x->type == RAY_LIST;
    if (!keylist || nk <= 0 || y->type != RAY_LIST || q_count(y) != 0)
        return dict_pair(x, y);
    ray_t* n = ray_i64(nk);
    ray_t* filled = q_take_wrap(n, y);
    ray_release(n);
    if (RAY_IS_ERR(filled)) return filled;
    ray_t* r = dict_pair(x, filled);
    ray_release(filled);
    return r;
}


/* `-3!x` (= `.Q.s1`, = what `0N!` prints): the single-line k-repr cut like a console line — past cols-1 chars it
 * keeps cols-3 and ends `..`, at the width the console renders with (basics/internal.md:16; owner 2026-11-08). */
static ray_t* bang_s1(ray_t* y) {
    ray_t* r = q_fmt_krepr_charv(y);
    int32_t cols;
    if (RAY_IS_ERR(r) || !q_console_clip(NULL, &cols) || q_count(r) <= cols - 1) return r;
    ray_t* cut = ray_charv((const char*)ray_data(r), cols - 1);
    ray_release(r);
    if (!RAY_IS_ERR(cut)) memcpy((char*)ray_data(cut) + cols - 3, "..", 2);
    return cut;
}

/* `0N!x` — debug print: write x's single-line k-repr to the console sink and pass
 * x through unchanged (ref/display.md; file-text.md pins the repr).  Borrowed y in,
 * OWNED y out — the retain balances the caller's release of the result.  The
 * generic null prints nothing, yet `()` prints `()` (peachq#73). */
static ray_t* bang_show(ray_t* y) {
    if (!Q_IS_GENERIC_NULL(y)) {
        ray_t* s = bang_s1(y);                /* `0N!` and `-3!` are ONE text — so, one call */
        if (RAY_IS_ERR(s)) return s;
        int rc = q_console_write((const char*)ray_data(s), (size_t) q_count(s), true);
        ray_release(s);
        if (rc) return q_err(QE_WSFULL);
    }
    ray_retain(y);
    return y;
}


/* a file symbol: a symbol whose name opens with its colon */
static int bang_is_fsym(ray_t* x) {
    ray_t* p = x->type == -RAY_SYM ? q_io_file_path(x) : NULL;
    if (p) ray_release(p);
    return p && !RAY_IS_ERR(p);
}

/* Dispatch every INT left operand of `!`.  See q_bang.h for the contract.
 * Borrowed `y`; returns an OWNED value or error. */
ray_t* q_bang_dispatch(int64_t id, ray_t* y) {
    if (id >= 0) {
        return q_bang_enkey(id, y);
    }
    switch (id) {
        case NULL_I64: return bang_show(y);   /* 0N!x — debug print, pass through */
        case -1:  return q_hsym_wrap(y);
        case -2:  return q_attr_wrap(y);
        case -3:  return bang_s1(y);
        case -4:  return q_tokens_fn(y);
        case -5:  return q_parse_builtin_fn(y);
        case -6: {   /* internal.md: -6! is eval; a tree's names are handles, so they resolve at the session `\d` */
            q_eval_frames_t frames = q_eval_frames_suspend();   /* nor is a caller's local an assignment's target (#99) */
            int64_t scope = q_env_scope(Q_ENV_SCOPE_SESSION);
            ray_t* r = q_eval(y);
            q_env_scope(scope);
            q_eval_frames_resume(frames);
            return r;
        }
        case -24: return q_eval_reval(y);
        case -19: {   /* basics/internal.md: -19!(src;tgt;lbs;alg;lvl) is (tgt;lbs;alg;lvl) set get src, answering tgt */
            if (y->type != RAY_LIST || q_count(y) != 5 || !bang_is_fsym(ray_list_get(y, 0)) ||
                !bang_is_fsym(ray_list_get(y, 1))) return q_err(QE_TYPE);
            ray_t* v = q_eval_value_wrap(ray_list_get(y, 0));
            if (RAY_IS_ERR(v)) return v;
            ray_t* one = ray_i64(1);
            ray_t* spec = q_drop_wrap(one, y);
            ray_t* r = q_io_set(spec, v);
            ray_release(one);
            ray_release(spec);
            ray_release(v);
            return r;
        }
        case -7:  return h_hcount(y);
        case -8:  return q_wire_serialize(y, Q_WIRE_ASYNC);
        case -22: return q_wire_serialize_len(y);
        case -9:  return h_deser(y);
        case -12: return q_net_host(y);
        case -13: return q_net_addr(y);
        case -14: return q_io_filetext_csv_quote(y);
        case -15: return q_md5_fn(y);
        case -16: return h_refcnt(y);
        case -18: return h_zip(y);
        case -27: return h_format(y);
        case -29: return q_json_deserialize(y);
        case -31: return q_json_serialize(y);
        case -32: return q_dotq_btoa_fn(y);
        case -33: return q_dotq_sha1_fn(y);
        case -34: return h_timespace(y);
        case -11: return q_log_replay(y);
        case -21: return q_io_zip_stats(y);
        case -35: return q_dotq_gz_fn(&y, 1);
        case -38: return q_conn_bang38(y);
        case -105: return q_dbg_trp_dot(y);
        case -25:  /* async broadcast (internal.md): a 2-list (handles;msg) */
            if (y->type != RAY_LIST || q_count(y) != 2) return q_err(QE_TYPE);
            return q_handles_broadcast(ray_list_get(y, 0), ray_list_get(y, 1));
        case -30: return q_handles_deferred(y);   /* deferred response (internal.md) */
        /* doc: `-26!handle` or `-26!()`; `(-26!)[]` arrives as `::`.  A handle
         * names a connection, and the settings ARE process-wide (they come
         * from the environment), so both forms answer the same dict — the
         * handle form only additionally requires a live handle. */
        case -26: {
            if (q_type_is_int_atom(y))
                return ray_ipc_handle_of_fd(q_type_iatom_val(y)) < 0 ? q_err(QE_DOMAIN)
                                                                     : q_tls_info();
            int cfg = y->type == RAY_NULL || y->type == RAY_UNARY ||
                      (y->type == RAY_LIST && q_count(y) == 0);
            return cfg ? q_tls_info() : q_err(QE_TYPE);
        }

        /* ---- placeholder inventory: known internal fn, not implemented -> 'nyi.
         * Kept as EXPLICIT cases so the -N! id map stays documented in code.
         * (No per-verb string — bare 'nyi, per the no-embedded-error-strings
         * ruling; the comment carries the id's doc name / blocking reason.) */
        case -10:  /* type enum: enumerations                                   */
        case -20:  /* .Q.gc: garbage collect                                    */
        case -23:  /* memory map: mmap-backed objects                          */
        case -36:  /* load master key: OpenSSL/DARE                            */
        case -37:  /* .Q.prf0: code profiler                                    */
        case -120: /* memory domain: .m namespace                               */
            return q_err(QE_NYI);

        default:   /* unknown id -> not an internal function -> 'nyi           */
            return q_err(QE_NYI);
    }
}

/* The `!` verb (registry row in q_ops.c).  An INT atom lhs IS the dispatch band
 * (show / internal / enkey / dict) — delegated whole.  A typed null (0Nh/0Ni/0N)
 * canonicalizes to NULL_I64 so every null width lands on the one `0N!` show case;
 * a plain 0N already IS NULL_I64.  Everything else is a dict. */
ray_t* q_bang(ray_t* x, ray_t* y) {
    if (!x || !y) return q_err(QE_TYPE);
    if (q_type_is_int_atom(x))
        return q_bang_dispatch(RAY_ATOM_IS_NULL(x) ? NULL_I64 : q_type_iatom_val(x), y);
    /* `x!y` Enumeration (ref/enumeration.md) — ENV-BLIND (R2, 2026-08-23):
     * a sym-atom lhs with an i/j rhs (atom or vector; owner 2026-09-13: not
     * a short) ALWAYS constructs the reference (20h / -20h), whatever the
     * name holds — symlist enum, FK, link and unbound are one structure
     * resolved lazily.  Any other rhs is 'type. */
    if (q_type_is_sym_atom(x)) {
        int8_t t = (int8_t)-q_type_elem_tag(y);
        if (t == RAY_I64 || t == RAY_I32)
            return q_enum_ref(x->i64, y);
        return q_err(QE_TYPE);
    }
    /* kdb writes lsq as `!`: two float matrixes solve, and two numeric ones that could never pair as a dict are
     * lsq's own 'type (ref/lsq.md: matrix functions work on floats) */
    int64_t w;
    int xc = q_mmu_class(x, &w), yc = q_mmu_class(y, &w);
    if (((xc == 1 || xc == QMMU_RAGGED) && (yc == 1 || yc == QMMU_RAGGED)) ||
        (q_count(x) != q_count(y) && q_math_numeric_matrix(x) && q_math_numeric_matrix(y)))
        return q_lsq_wrap(x, y);
    return bang_make_dict(x, y);
}