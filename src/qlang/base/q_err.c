// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* q-side error classes — see q_err.h.
 *
 * The bare-class ruling (no embedded message strings): q code raises errors
 * by CLASS via q_err(QE_x), optionally with payload TEXT (below) — never
 * per-verb prose.  The class travels in the error's 7-byte
 * sdata (base display unchanged) with the enum stamped in aux[0]; q-side
 * display (q_repl) and the kdb wire (net/q_wire.c) recover the FULL class
 * name from the enum, so 'mismatch' is no longer truncated to 'mismatc'
 * q-side.  Base's own error path is untouched.
 *
 * Error TEXT rides beside the class, never inside it (2026-07-30): Signal /
 * explicit return / undefined-name errors stash their payload in
 * __VM->raise_val (only other writer: base ray_raise_fn, rayfall-only).
 * Consume discipline: trap takes or drops it, statement entry drops as
 * backstop — a stale payload would caption the NEXT error. */
#include "qlang/q_count.h"
#include "qlang/base/q_err.h"
#include "core/runtime.h"   /* __VM->raise_val — the pending-payload slot */
#include <errno.h>
#include <stdio.h>
#include <string.h>

static const char* const q_err_names[QE__COUNT] = {
    [QE_TYPE]="type", [QE_LENGTH]="length", [QE_RANK]="rank",
    [QE_DOMAIN]="domain", [QE_PARSE]="parse", [QE_LIMIT]="limit",
    [QE_NYI]="nyi", [QE_ASSIGN]="assign", [QE_CAST]="cast",
    [QE_VALUE]="value", [QE_FROM]="from", [QE_COND]="cond",
    [QE_MATCH]="match", [QE_MISMATCH]="mismatch", [QE_INSERT]="insert",
    [QE_LOOP]="loop", [QE_STACK]="stack", [QE_STOP]="stop",
    [QE_STYPE]="stype", [QE_NOAMEND]="noamend", [QE_SPLAY]="splay",
    [QE_PAR]="par", [QE_PART]="part", [QE_STEP]="step", [QE_DUP]="dup",
    [QE_RESTRICTED]="restricted", [QE_ACCESS]="access", [QE_OS]="os",
    [QE_CONN]="conn", [QE_WSFULL]="wsfull", [QE_BADTAIL]="badtail",
    [QE_SFAIL]="s-fail", [QE_UFAIL]="u-fail", [QE_PARAMS]="params",
    [QE_HOP]="hop", [QE_TIMEOUT]="timeout", [QE_NOUPDATE]="noupdate", [QE_UTF8]="utf8",
    [QE_OOM]="oom", [QE_IO]="io", [QE_NAME]="name", [QE_INDEX]="index",
    [QE_RESERVE]="reserve", [QE_INIT]="init", [QE_RANGE]="range",
    [QE_SCHEMA]="schema", [QE_CORRUPT]="corrupt", [QE_CANCEL]="cancel",
    [QE_VERSION]="version", [QE_DUCKDB]="duckdb", [QE_REGEX]="regex",
    [QE_OPTION]="option", [QE_CSV]="csv", [QE_PRINTF]="printf", [QE_FORMAT]="format",
    [QE_BADFUNC]="badfunc", [QE_THREADS]="threads", [QE_NOFORK]="nofork", [QE_FORK]="fork", [QE_PROC]="proc",
    [QE_SIGNAL]="signal", [QE_RETURN]="return",
};

/* the single call into the base builder (the bare-class ruling made physical) */
ray_t* q_err(q_err_e e) {
    const char* cls = (unsigned)e < QE__COUNT ? q_err_names[e] : "error";
    ray_t* err = ray_error(cls, NULL);
    if (RAY_IS_ERR(err) && err != RAY_OOM_OBJ)
        err->aux[0] = (uint8_t)(e + 1);
    return err;
}

ray_t* q_err_signal(q_err_e e, ray_t* payload) {
    if (payload && !RAY_IS_ERR(payload) && __VM) {
        ray_retain(payload);
        if (__VM->raise_val) ray_release(__VM->raise_val);
        __VM->raise_val = payload;
    }
    return q_err(e);
}

ray_t* q_err_name(const char* p, size_t n) {
    ray_t* t = ray_charv(p, (int64_t)n);
    if (!t || RAY_IS_ERR(t)) return q_err(QE_NAME);
    ray_t* e = q_err_signal(QE_NAME, t);
    ray_release(t);
    return e;
}

ray_t* q_err_name_sym(int64_t id) {
    ray_t* s = ray_sym_str(id);                     /* borrowed */
    return s ? q_err_name(ray_str_ptr(s), ray_str_len(s)) : q_err(QE_NAME);
}

/* kdb keeps the tail of a long one: 255 bytes, the first two `..` (releases/ChangesIn4.0.md:97-100) */
ray_t* q_err_os(const char* path, size_t n) {
    const char* why = strerror(errno);
    size_t keep = n < 255 ? n : 255;
    char buf[512];
    int  m = snprintf(buf, sizeof buf, "%.*s. OS reports: %s", (int)keep, path + n - keep, why);
    if (m < 0) return q_err(QE_OS);
    size_t k = (size_t)m < sizeof buf ? (size_t)m : sizeof buf - 1;
    char*  s = k > 255 ? memcpy(buf + k - 255, "..", 2) : buf;
    ray_t* t = ray_charv(s, (int64_t)(k > 255 ? 255 : k));
    if (!t || RAY_IS_ERR(t)) return q_err(QE_OS);
    ray_t* e = q_err_signal(QE_OS, t);
    ray_release(t);
    return e;
}

/* q_err_text's read-side twin (wire decode): a known class name regains its
 * enum stamp; any other text is the name-signal semantic — payload-carried,
 * surviving the 7-byte sdata.  QE_SIGNAL/QE_RETURN are internal sentinels,
 * never reconstructed from text. */
ray_t* q_err_from_text(const char* p, size_t n) {
    for (unsigned i = 0; i < QE_SIGNAL; i++)
        if (strlen(q_err_names[i]) == n && memcmp(q_err_names[i], p, n) == 0)
            return q_err((q_err_e)i);
    return q_err_name(p, n);
}

void q_err_detach(ray_t* e, q_err_sig_t* t) {
    t->aux = e->aux[0];
    const char* c = t->aux ? NULL : q_err_class(e);   /* unstamped: base 7-byte class */
    snprintf(t->cls, sizeof t->cls, "%s", c ? c : "");
    t->pv = q_err_take();
}

ray_t* q_err_resignal(q_err_sig_t* t) {
    ray_t* e = t->pv ? q_err_signal(t->aux ? (q_err_e)(t->aux - 1) : QE_NAME, t->pv)
             : t->aux ? q_err((q_err_e)(t->aux - 1))
                      : q_err_from_text(t->cls, strlen(t->cls));
    if (t->pv) ray_release(t->pv);
    t->pv = NULL;
    return e;
}

const char* q_err_text(ray_t* err, int64_t* len) {
    if (!RAY_IS_ERR(err)) return NULL;
    ray_t* pv = __VM ? __VM->raise_val : NULL;
    if (pv && pv->type == RAY_CHARV) {
        if (len) *len = q_count(pv);
        return (const char*)ray_data(pv);
    }
    const char* c = q_err_class(err);
    if (len) *len = c ? (int64_t)strlen(c) : 0;
    return c ? c : "";
}

ray_t* q_err_take(void) {
    if (!__VM || !__VM->raise_val) return NULL;
    ray_t* v = __VM->raise_val;
    __VM->raise_val = NULL;
    return v;
}

void q_err_drop(void) { q_err_put(NULL); }

void q_err_put(ray_t* payload) {
    if (!__VM) {
        if (payload) ray_release(payload);
        return;
    }
    if (__VM->raise_val) ray_release(__VM->raise_val);
    __VM->raise_val = payload;
}

int q_err_is(ray_t* err, q_err_e e) {
    return RAY_IS_ERR(err) && err->aux[0] == (uint8_t)(e + 1);
}

const char* q_err_class(ray_t* err) {
    if (!RAY_IS_ERR(err)) return NULL;
    uint8_t s = err->aux[0];
    if (s && s <= QE__COUNT) return q_err_names[s - 1];
    return ray_err_code(err);
}
