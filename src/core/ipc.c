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

/* peachq Phase C: this file speaks the KDB IPC PROTOCOL (clean-room, from
 * qdocs/docs/docs/docs/basics/ipc.md + kb/serialization.md; javakdb c.java
 * is the cleared interactive reference — never a kdb+ binary).
 *
 *   handshake  client sends "user:password" + capability-byte + \0
 *              (older clients omit the capability byte); the server
 *              validates (constant-time -u/-U secret compare first, then
 *              the `.z.pw` hook may narrow) and replies with ONE
 *              byte min(cap, 3) — or closes the connection on rejection.
 *   header     8 bytes: [endian(01=LE) msgtype(0/1/2) compressed(0/1)
 *              total-len:int32] — total-len INCLUDES the header; both
 *              endiannesses are read, little-endian is emitted.  The
 *              2 GB frame limit (Q_WIRE_MSG_MAX) is enforced here.  Compressed inbound
 *              frames (byte 2 == 1) decompress via
 *              q_wire_uncompress_payload before routing — Phase F.  EMIT
 *              mirrors it: a frame is compressed on send (q_wire_compress)
 *              only when the peer negotiated compression (handshake
 *              capability >= 1) AND the peer is not this host — the
 *              connection half of kdb's gate; the size and under-half
 *              tests are q_wire_compress's, which owns the byte counts.
 *   payload    ONE q_wire object (src/qlang/q_wire.c, kb/serialization.md
 *              grammar).  Whole-payload consumption is enforced; trailing
 *              bytes are protocol corruption and close the connection.
 *   dispatch   `.z.pg` / `.z.ps` take precedence (they receive the
 *              decoded object); otherwise ray_eval_remote_value answers as
 *              handle 0 — `value` of the message, one application, never
 *              ray_eval (rayfall source strings in the bare engine binary).
 *   auth/eval  matches kdb: an authenticated connection gets full eval;
 *              restriction only via the -u restricted flag, which still
 *              wraps every inbound eval.
 *
 * The native 16-byte-prefix protocol (version handshake, prefix header,
 * verbose flag, wire compression) is REMOVED. */

#ifndef RAY_OS_WINDOWS
  #define _GNU_SOURCE
#endif

#include "core/ipc.h"
#include "mem/sys.h"
#include "ops/ops.h"
#include "qlang/base/q_err.h"  /* q_err_from_text (-128h decode) + q_err_drop backstop */
#include "qlang/net/q_wire.h"
#include "qlang/net/q_http.h"
#include "qlang/net/q_tls.h"   /* the `-E` accept-side handshake */
#include "core/timer.h"        /* ray_time_now_ms — TLS negotiation deadlines */
#include "core/numparse.h"     /* ray_parse_i64 — a descriptor's port */
#include "qlang/net/q_ws.h"
#include "qlang/eval/q_eval.h"   /* q_eval_apply_value — q hook firing */
#include "qlang/q_ctx.h"         /* q_ctx_remote_call — a client callback under `\e` */
#include "qlang/q_env.h"         /* q_env_get — the `.z.p*` hooks are ordinary globals */
#include "qlang/q_dotz.h"        /* q_dotz_now_ns, q_dotz_os_user — open-time stamp, the default hopen user */
#include "qlang/q_builtins.h"    /* q_md5_fn / q_dotq_sha1_fn — the password file's hashed secrets */
#include <string.h>
#include <stdio.h>
#include <errno.h>

#ifdef RAY_OS_WINDOWS
  #define WIN32_LEAN_AND_MEAN
  #include <winsock2.h>
  #include <ws2tcpip.h>
#else
  #include <unistd.h>
  #include <sys/socket.h>
  #include <netinet/in.h>   /* sockaddr_in/in6 + ntohl — peer-identity capture */
#endif

#if defined(__linux__)
  #include <sys/epoll.h>
  #define RAY_IPC_MAX_EVENTS 64
#elif defined(__APPLE__)
  #include <sys/event.h>
  #define RAY_IPC_MAX_EVENTS 64
#endif

#include "core/runtime.h"
#include "lang/eval.h"
#include "lang/env.h"
#include "lang/internal.h"
#include "table/sym.h"

/* ===== Compression (delta + RLE) =====
 *
 * NOT the kdb wire codec (that is q_wire compress/uncompress, Phase F).
 * WIRE-DEAD since Phase C: kdb frames never use this scheme.  The pair is
 * exported API and stays for out-of-tree readers of Phase-B-era frames. */

size_t ray_ipc_compress(const uint8_t* src, size_t len,
                        uint8_t* dst, size_t dst_cap)
{
    if (len <= RAY_IPC_COMPRESS_THRESHOLD) return 0;

    /* Step 1: delta-encode into temporary buffer */
    uint8_t* delta = (uint8_t*)ray_sys_alloc(len);
    if (!delta) return 0;

    delta[0] = src[0];
    for (size_t i = 1; i < len; i++)
        delta[i] = (uint8_t)(src[i] - src[i - 1]);

    /* Step 2: RLE-compress the delta stream */
    size_t di = 0;
    size_t si = 0;

    while (si < len) {
        if (si + 1 < len && delta[si] == delta[si + 1]) {
            uint8_t val = delta[si];
            size_t run = 1;
            while (si + run < len && delta[si + run] == val && run < 127)
                run++;
            if (di + 2 > dst_cap) { ray_sys_free(delta); return 0; }
            dst[di++] = (uint8_t)run;
            dst[di++] = val;
            si += run;
        } else {
            size_t start = si;
            size_t llen = 0;
            while (si < len && llen < 128) {
                if (si + 1 < len && delta[si] == delta[si + 1])
                    break;
                si++;
                llen++;
            }
            if (di + 1 + llen > dst_cap) { ray_sys_free(delta); return 0; }
            dst[di++] = (uint8_t)(-(int8_t)llen);
            memcpy(dst + di, delta + start, llen);
            di += llen;
        }
    }

    ray_sys_free(delta);
    if (di >= len) return 0;
    return di;
}

size_t ray_ipc_decompress(const uint8_t* src, size_t clen,
                          uint8_t* dst, size_t dst_len)
{
    uint8_t* decoded = (uint8_t*)ray_sys_alloc(dst_len);
    if (!decoded) return 0;

    size_t si = 0;
    size_t di = 0;

    while (si < clen && di < dst_len) {
        int8_t count = (int8_t)src[si++];
        if (count > 0) {
            if (si >= clen) { ray_sys_free(decoded); return 0; }
            uint8_t val = src[si++];
            size_t n = (size_t)count;
            if (di + n > dst_len) { ray_sys_free(decoded); return 0; }
            memset(decoded + di, val, n);
            di += n;
        } else {
            size_t n = (size_t)(-(int)count);
            if (si + n > clen || di + n > dst_len) {
                ray_sys_free(decoded);
                return 0;
            }
            memcpy(decoded + di, src + si, n);
            si += n;
            di += n;
        }
    }

    /* Un-delta */
    if (di == 0) { ray_sys_free(decoded); return 0; }
    dst[0] = decoded[0];
    for (size_t i = 1; i < di; i++)
        dst[i] = (uint8_t)(decoded[i] + dst[i - 1]);

    ray_sys_free(decoded);
    return di;
}

/* ===== kdb frame helpers ===== */

#define RAY_IPC_PHASE_HANDSHAKE 0
#define RAY_IPC_PHASE_HEADER    1
#define RAY_IPC_PHASE_PAYLOAD   2
#define RAY_IPC_PHASE_HTTP      3   /* sniffed as HTTP (kb/http.md same-port serving) */
#define RAY_IPC_PHASE_WS        4   /* upgraded WebSocket (kb/websockets.md; q_ws.c) */
#define RAY_IPC_PHASE_TLS       5   /* `-E` accept-side handshake, driven by poll events */
#define RAY_IPC_TLS_HS_MS    5000   /* a negotiation that stalls this long is reaped */

#define KDB_HDR_LEN 8
#define KDB_HS_MAX  512                      /* creds line hard cap */
#define KDB_CAPABILITY 3                     /* what we speak (V3.0 level) */
#define IPC_LINK (-2)                        /* listener_id of a link ray_ipc_serve_link adopted */

/* Parse an 8-byte kdb header.  0 ok / -1 bad (caller closes).  *swap is
 * set when the frame is big-endian; *zip when the frame is compressed
 * (byte 2 == 1, decompressed by the payload readers — Phase F);
 * *payload_len EXCLUDES the header. */
static int kdb_hdr_parse(const uint8_t in[KDB_HDR_LEN], uint8_t* msgtype,
                         int* swap, uint8_t* zip, uint32_t* payload_len) {
    if (in[0] != 0x00 && in[0] != 0x01) return -1;
    *swap = (in[0] == 0x00);
    if (in[1] > 2) return -1;
    *msgtype = in[1];
    if (in[2] > 0x01) return -1;
    *zip = in[2];
    if (in[3] != 0x00) return -1;              /* reserved byte must be zero */
    uint32_t n = *swap
        ? ((uint32_t)in[4] << 24) | ((uint32_t)in[5] << 16) | ((uint32_t)in[6] << 8) | in[7]
        : ((uint32_t)in[7] << 24) | ((uint32_t)in[6] << 16) | ((uint32_t)in[5] << 8) | in[4];
    if (n < KDB_HDR_LEN + 1 || n > Q_WIRE_MSG_MAX) return -1;
    *payload_len = n - KDB_HDR_LEN;
    return 0;
}

/* Constant-time comparison — prevents timing side-channel on password. */
static bool ct_eq(const void* a, const void* b, size_t len) {
    const volatile uint8_t* x = a;
    const volatile uint8_t* y = b;
    volatile uint8_t diff = 0;
    for (size_t i = 0; i < len; i++)
        diff |= x[i] ^ y[i];
    return diff == 0;
}

/* The kdb creds line split: no colon = all user, empty password (the `:host:port:user` handle). */
static void cred_split(const uint8_t* buf, size_t len, const char** user, size_t* ulen,
                       const char** pw, size_t* plen) {
    const char* creds = (const char*)buf;
    const char* colon = len ? memchr(creds, ':', len) : NULL;
    *user = creds;
    *ulen = colon ? (size_t)(colon - creds) : len;
    *pw   = colon ? colon + 1 : creds + len;
    *plen = colon ? (size_t)(len - (size_t)(*pw - creds)) : 0;
}

/* Validate a creds line against the -u/-U secret.  creds is the RAW
 * "user:password" byte range from the kdb handshake (NO trailing NUL, NO
 * capability byte — the handshake reader strips both).  secret MUST point
 * to a char[256] buffer (zero-padded beyond the password).  Compares pw
 * against the full 256-byte secret buffer in constant time.  No strlen,
 * no secret-length-dependent copies. */
static bool validate_creds(const uint8_t* buf, size_t cred_len,
                           const char* secret) {
    const char* user; size_t ulen; const char* pw; size_t pw_len;
    cred_split(buf, cred_len, &user, &ulen, &pw, &pw_len);
    if (pw_len > 255) pw_len = 255;

    /* Zero-pad pw into a 256-byte buffer, then compare all 256 bytes
     * against the secret buffer (also 256 bytes, zero-padded at init).
     * Matching passwords produce identical 256-byte buffers. */
    uint8_t pw_buf[256] = {0};
    memcpy(pw_buf, pw, pw_len);
    return ct_eq(pw_buf, secret, 256);
}

/* ===== -u/-U password file (basics/cmdline.md) =====
 * Spans into the file's bytes, loaded once at startup and kept for the process. */
typedef struct { const char* user; size_t ulen; const char* secret; size_t slen; } auth_user_t;
static auth_user_t* g_auth_users  = NULL;
static size_t       g_auth_nusers = 0;
static bool         g_auth_file   = false;

int ray_ipc_auth_file_load(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) return -1;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return -1; }
    long sz = ftell(f);
    if (sz < 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return -1; }
    char* buf = (char*)ray_sys_alloc((size_t)sz + 1);
    if (!buf) { fclose(f); errno = ENOMEM; return -1; }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (got != (size_t)sz) { ray_sys_free(buf); errno = EIO; return -1; }

    size_t lines = 1;
    for (size_t i = 0; i < got; i++) lines += (buf[i] == '\n');
    auth_user_t* users = (auth_user_t*)ray_sys_alloc(lines * sizeof *users);
    if (!users) { ray_sys_free(buf); errno = ENOMEM; return -1; }

    size_t n = 0;
    for (size_t i = 0; i < got; ) {
        size_t end = i;
        while (end < got && buf[end] != '\n') end++;
        size_t stop = end;
        if (stop > i && buf[stop - 1] == '\r') stop--;
        if (stop > i) {
            const char* colon = memchr(buf + i, ':', stop - i);
            users[n].user   = buf + i;
            users[n].ulen   = colon ? (size_t)(colon - (buf + i)) : stop - i;
            users[n].secret = colon ? colon + 1 : buf + stop;
            users[n].slen   = colon ? (size_t)((buf + stop) - (colon + 1)) : 0;
            n++;
        }
        i = end + 1;
    }
    g_auth_users  = users;
    g_auth_nusers = n;
    g_auth_file   = true;
    return 0;
}

bool ray_ipc_auth_file_loaded(void) { return g_auth_file; }

/* Does the stored hex secret (32 = md5, 40 = sha1; case-insensitive) equal `digest(pw)`? */
static bool auth_hex_matches(const char* stored, size_t hex_len, const char* pw, size_t pw_len,
                             ray_t* (*digest)(ray_t*)) {
    ray_t* s = ray_charv(pw, (int64_t)pw_len);
    if (!s || RAY_IS_ERR(s)) { if (s) ray_error_free(s); return false; }
    ray_t* d = digest(s);
    ray_release(s);
    if (!d || RAY_IS_ERR(d)) { if (d) ray_error_free(d); return false; }
    const uint8_t* bytes = (const uint8_t*)ray_data(d);
    char hex[40], low[40];
    for (size_t i = 0; i < hex_len / 2; i++) {
        hex[2 * i]     = "0123456789abcdef"[bytes[i] >> 4];
        hex[2 * i + 1] = "0123456789abcdef"[bytes[i] & 15];
    }
    ray_release(d);
    for (size_t i = 0; i < hex_len; i++)
        low[i] = (stored[i] >= 'A' && stored[i] <= 'Z') ? (char)(stored[i] + 32) : stored[i];
    return ct_eq(hex, low, hex_len);
}

static bool auth_is_hex(const char* s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return false;
    }
    return true;
}

/* The stored secret's SHAPE picks the one form it is checked as, so a hash offered verbatim as the
 * password never matches its own file line (a leaked file must not be a credential). */
static bool auth_secret_matches(const char* stored, size_t slen, const char* pw, size_t pw_len) {
    if (slen == 32 && auth_is_hex(stored, 32)) return auth_hex_matches(stored, 32, pw, pw_len, q_md5_fn);
    if (slen == 40 && auth_is_hex(stored, 40)) return auth_hex_matches(stored, 40, pw, pw_len, q_dotq_sha1_fn);
    uint8_t a[256] = {0}, b[256] = {0};
    memcpy(a, pw, pw_len > 255 ? 255 : pw_len);
    memcpy(b, stored, slen > 255 ? 255 : slen);
    return ct_eq(a, b, 256) & (slen <= 255) & (pw_len <= 255);
}

/* An unlisted user is rejected. */
static bool validate_creds_file(const uint8_t* buf, size_t cred_len) {
    const char* user; size_t ulen; const char* pw; size_t plen;
    cred_split(buf, cred_len, &user, &ulen, &pw, &plen);
    for (size_t i = 0; i < g_auth_nusers; i++) {
        const auth_user_t* u = &g_auth_users[i];
        if (u->ulen == ulen && memcmp(u->user, user, ulen) == 0)
            return auth_secret_matches(u->secret, u->slen, pw, plen);
    }
    return false;
}

/* ===== Connection hooks (.z.p*) =====
 *
 * Six user-settable lambdas that intercept the connection lifecycle.
 * They are ORDINARY q globals (ref/dotz.md): the environment stores them
 * under their kdb names and this file resolves one when it fires.
 *
 * `__VM->ipc_handle` is the per-thread value `.ipc.handle` reads back
 * to Rayfall.  Each dispatch saves/restores it around the invocation,
 * so a hook that opens its own connection (calling `.ipc.handle` inside
 * a nested `.ipc.send` round-trip) still sees the outer handle when its
 * body resumes.  Default value -1 means "no hook is currently on the
 * stack" — exposed verbatim through the builtin.
 *
 * Errors:
 *   - .z.po / .z.pc / .z.ps / .z.bm: logged to stderr, swallowed.
 *   - .z.pg: error becomes the response (same as a raw `eval` error).
 *   - .z.pw: error treated as reject (handshake refused). */

enum {
    IPC_HOOK_OPEN   = 0,
    IPC_HOOK_CLOSE  = 1,
    IPC_HOOK_SYNC   = 2,
    IPC_HOOK_ASYNC  = 3,
    IPC_HOOK_AUTH   = 4,
    IPC_HOOK_BADMSG = 5,   /* .z.bm msg validator (ref/dotz.md) */
    IPC_HOOK_COUNT  = 6,
};

/* IPC_HOOK_* order is contract; every name is 5 bytes (hook_lookup's literal). */
static const char* const IPC_HOOK_NAMES[IPC_HOOK_COUNT] = {
    ".z.po", ".z.pc", ".z.pg", ".z.ps", ".z.pw", ".z.bm",
};

/* The IPC dispatch context — which connection's hook/eval is on this
 * thread's stack, and the poll it lives in — is per-thread state and
 * therefore lives on the VM (__VM->ipc_handle / __VM->ipc_poll, see
 * core/runtime.h).  Connection handles are selector ids, so resolving
 * one needs the poll: inside a hook / inbound eval that's the poll
 * that fired it; everywhere else (REPL, scripts) it's the runtime's
 * main poll. */

static int64_t ipc_ctx_handle(void) {
    return __VM ? __VM->ipc_handle : -1;
}

static ray_poll_t* ipc_ctx_poll(void) {
    return __VM ? (ray_poll_t*)__VM->ipc_poll : NULL;
}

static void ipc_ctx_set(int64_t handle, ray_poll_t* poll) {
    if (!__VM) return;
    __VM->ipc_handle = handle;
    __VM->ipc_poll   = poll;
}

static ray_poll_t* ipc_active_poll(void) {
    ray_poll_t* p = ipc_ctx_poll();
    return p ? p : (ray_poll_t*)ray_runtime_get_poll();
}

int64_t ray_ipc_current_handle(void) {
    return ipc_ctx_handle();
}

int64_t ray_ipc_current_fd(void) {
    int64_t h = ipc_ctx_handle();
    if (h < 0) return -1;
    ray_poll_t* poll = ipc_active_poll();
    ray_selector_t* sel = poll ? ray_poll_get(poll, h) : NULL;
    return (sel && sel->type == RAY_SEL_SOCKET) ? sel->fd : -1;
}

/* Is this a q value the q apply seam can apply?  A carrier, and every native —
 * `.z.pg:value` is the documented default handler (ref/dotz.md:670), so a
 * primitive must install exactly as `{value x}` does. */
static bool hook_is_q(const ray_t* fn) {
    return fn->type == RAY_QFN   || fn->type == RAY_UNARY ||
           fn->type == RAY_BINARY || fn->type == RAY_VARY;
}

/* Fetch the hook if one is installed and is in fact applicable.
 * Non-function bindings (`.z.po:22` is legal in kdb) yield NULL — caller
 * falls back to default behaviour.  Returns a borrowed ref; do not
 * release. */
static ray_t* hook_lookup(int idx) {
    if (idx < 0 || idx >= IPC_HOOK_COUNT) return NULL;
    ray_t* fn = q_env_get(ray_sym_intern_runtime(IPC_HOOK_NAMES[idx], 5));
    if (!fn || (fn->type != RAY_LAMBDA && !hook_is_q(fn))) return NULL;
    return fn;
}

/* Fire a hook value: q values go through the q value-apply entry, engine
 * lambdas through the base call path (ipc.c is peachq-owned — the one
 * core-file consumer of the q apply seam). */
static ray_t* hook_fire(ray_t* fn, ray_t** args, int64_t n) {
    ray_retain(fn);                     /* a body that rebinds `.z` or its own name frees what we hold */
    ray_t* r = hook_is_q(fn) ? q_eval_apply_value(fn, args, n)
             : n == 1        ? call_fn1(fn, args[0])
             : n == 2        ? call_fn2(fn, args[0], args[1])
             :                 call_lambda(fn, args, n);
    ray_release(fn);
    return r;
}

/* A hook whose error is logged and swallowed: its signal text must not caption the error of the call it interrupted. */
static ray_t* hook_fire_swallowed(ray_t* fn, ray_t** args, int64_t n) {
    ray_t* pending = q_err_take();
    ray_t* r = hook_fire(fn, args, n);
    q_err_put(pending);
    return r;
}

static ray_ipc_hook_fd_fn g_hook_fd_fn = NULL;

void ray_ipc_set_hook_fd_fn(ray_ipc_hook_fd_fn fn) { g_hook_fd_fn = fn; }

static ray_ipc_closed_fn g_closed_fn = NULL;

void ray_ipc_set_closed_fn(ray_ipc_closed_fn fn) { g_closed_fn = fn; }

/* The handle a hook receives: a q hook (.z.po/.z.pc/.z.bm) gets the socket fd
 * as an int — what `.z.w` answers and `.z.H` lists, unless the q layer answers
 * for that connection (fd, stamp) — while an engine lambda keeps the selector
 * id `.ipc.post` / `.ipc.send` / `.ipc.close` expect. */
static int64_t hook_handle(ray_t* fn, int64_t handle, int64_t fd, int64_t stamp) {
    if (!hook_is_q(fn)) return handle;
    return (int32_t)(g_hook_fd_fn ? g_hook_fd_fn(fd, stamp) : fd);
}

static ray_t* hook_handle_arg(ray_t* fn, int64_t h) {
    return hook_is_q(fn) ? make_i32((int32_t)h) : make_i64(h);
}

/* Call a single-arg hook for lifecycle events (on.open / on.close).
 * Errors are logged and swallowed — a buggy logging hook must never
 * wedge connection teardown.  `poll` is the poll the connection lives
 * in, exposed thread-locally so the hook body can use the handle with
 * `.ipc.post` / `.ipc.send` / `.ipc.close`; the legacy server path
 * passes NULL (its conn-index handles are not selector ids). */
static void hook_call_lifecycle(ray_poll_t* poll, int idx, int64_t handle, int64_t fd, int64_t stamp) {
    ray_t* fn = hook_lookup(idx);
    if (!fn) return;
    int64_t h = hook_handle(fn, handle, fd, stamp);
    ray_t* arg = hook_handle_arg(fn, h);
    if (!arg || RAY_IS_ERR(arg)) { if (arg) ray_release(arg); return; }
    int64_t prev = ipc_ctx_handle();
    ray_poll_t* prev_poll = ipc_ctx_poll();
    ipc_ctx_set(handle, poll ? poll : prev_poll);
    ray_t* r = hook_fire_swallowed(fn, &arg, 1);
    ipc_ctx_set(prev, prev_poll);
    if (r && RAY_IS_ERR(r))
        fprintf(stderr, "ipc: %s hook raised an error (handle=%lld)\n",
                IPC_HOOK_NAMES[idx], (long long)h);
    ray_release(arg);
    if (r) {
        if (RAY_IS_ERR(r)) ray_error_free(r);
        else if (r != RAY_NULL_OBJ) ray_release(r);
    }
}

/* dotz.md `.z.bm`: on a malformed inbound data structure, fire the msg
 * validator with the 2-list (handle;msgBytes) BEFORE the close/.z.pc that
 * follows.  msgBytes = the (already-decompressed) payload bytes as a byte
 * vector, built only when a handler is installed.  Errors are logged and
 * swallowed like the lifecycle hooks. */
static void hook_call_badmsg(ray_poll_t* poll, int64_t handle, int64_t fd, int64_t stamp,
                             const uint8_t* bytes, size_t len)
{
    ray_t* fn = hook_lookup(IPC_HOOK_BADMSG);
    if (!fn) return;
    ray_t* mb = ray_vec_new(RAY_BYTE_ONLY, (int64_t)len);
    if (!mb || RAY_IS_ERR(mb)) { if (mb) ray_error_free(mb); return; }
    memcpy(ray_data(mb), bytes, len);
    mb->len = (int64_t)len;
    int64_t hv = hook_handle(fn, handle, fd, stamp);
    ray_t* h = hook_handle_arg(fn, hv);
    if (!h || RAY_IS_ERR(h)) {
        if (h) ray_error_free(h);
        ray_release(mb);
        return;
    }
    ray_t* arg = ray_list_new(2);
    if (!arg || RAY_IS_ERR(arg)) {
        if (arg) ray_error_free(arg);
        ray_release(h);
        ray_release(mb);
        return;
    }
    ray_list_append(arg, h);            /* append RETAINS */
    ray_list_append(arg, mb);
    ray_release(h);
    ray_release(mb);
    int64_t prev = ipc_ctx_handle();
    ray_poll_t* prev_poll = ipc_ctx_poll();
    ipc_ctx_set(handle, poll ? poll : prev_poll);
    ray_t* r = hook_fire_swallowed(fn, &arg, 1);
    ipc_ctx_set(prev, prev_poll);
    if (r && RAY_IS_ERR(r))
        fprintf(stderr, "ipc: .z.bm hook raised an error (handle=%lld)\n",
                (long long)hv);
    ray_release(arg);
    if (r) {
        if (RAY_IS_ERR(r)) ray_error_free(r);
        else if (r != RAY_NULL_OBJ) ray_release(r);
    }
}

/* Call the on.auth hook with (user, pass).  Returns:
 *  -  1 → hook ran and returned truthy; caller continues the handshake.
 *  -  0 → hook ran and returned falsy (or errored); caller rejects.
 *  - -1 → no hook installed; caller uses the existing pass-through.
 * With a -u/-U password file the constant-time compare always runs FIRST, so
 * this hook can only narrow access there — never widen it.  Without a
 * file (kdb default: accept) the hook alone decides — the kdb
 * handshake always carries creds, mirroring kdb's -u + .z.pw layering.
 * `cred_buf/cred_len` is the raw "user:pass" range (no NUL, no cap). */
static int hook_call_auth(ray_poll_t* poll, int64_t handle,
                          const uint8_t* cred_buf, size_t cred_len) {
    ray_t* fn = hook_lookup(IPC_HOOK_AUTH);
    if (!fn) return -1;

    const char* upart; size_t ulen; const char* ppart; size_t plen;
    cred_split(cred_buf, cred_len, &upart, &ulen, &ppart, &plen);

    /* Dialect seam: `.z.pw` receives "the user ID (as a symbol) and password
     * (as a string)" (ref/dotz.md) — asymmetric, and the user is the same
     * interned id `.z.u` answers with inside the hook, so a server's own
     * ``u~`bob`` holds.  The password stays a char vector (string-C3); a
     * pure-rayfall process keeps the legacy string atoms on both. */
    int q_dialect = ray_eval_remote_value_installed();
    ray_t* u;
    if (q_dialect) {
        /* Interning HERE, past the no-hook exit, keeps conn_user_sym's rule
         * that an unconsulted handshake never grows the symbol table.  A
         * failed intern is id -1, and ray_sym(-1) is a well-formed atom the
         * RAY_IS_ERR guard below cannot see — so reject, or a hook shaped
         * `{[u;p] not u in banned}` would ADMIT the unnameable. */
        int64_t usym = ray_sym_intern_runtime(upart, ulen);
        if (usym < 0) return 0;
        u = ray_sym(usym);
    } else {
        u = ray_str(upart, ulen);
    }
    ray_t* p = q_dialect ? ray_charv(ppart, (int64_t)plen) : ray_str(ppart, plen);
    if (!u || !p || RAY_IS_ERR(u) || RAY_IS_ERR(p)) {
        if (u && !RAY_IS_ERR(u)) ray_release(u);
        if (p && !RAY_IS_ERR(p)) ray_release(p);
        return 0;  /* allocation failure → reject conservatively */
    }
    int64_t prev = ipc_ctx_handle();
    ray_poll_t* prev_poll = ipc_ctx_poll();
    ipc_ctx_set(handle, poll ? poll : prev_poll);
    ray_t* up[2] = { u, p };
    ray_t* r = hook_fire_swallowed(fn, up, 2);
    ipc_ctx_set(prev, prev_poll);
    ray_release(u);
    ray_release(p);

    int ok;
    if (!r || RAY_IS_ERR(r)) {
        fprintf(stderr, "ipc: .z.pw hook raised an error - rejecting\n");
        ok = 0;
    } else {
        ok = is_truthy(r) ? 1 : 0;
    }
    if (r) {
        if (RAY_IS_ERR(r)) ray_error_free(r);
        else if (r != RAY_NULL_OBJ) ray_release(r);
    }
    return ok;
}

/* The one credential check, for the IPC handshake and HTTP basic auth: the -u/-U file or secret first, then `.z.pw`. */
static bool creds_ok(ray_poll_t* poll, int64_t handle, const uint8_t* creds, size_t len,
                     bool auth_required, const char* secret) {
    bool ok = !auth_required || (g_auth_file ? validate_creds_file(creds, len) : validate_creds(creds, len, secret));
    return ok && hook_call_auth(poll, handle, creds, len) != 0;
}

bool ray_ipc_authenticate(const uint8_t* creds, size_t len, bool auth_required) {
    static const char no_secret[256];
    ray_poll_t* poll = ipc_active_poll();
    int64_t h = ipc_ctx_handle();
    if (!creds_ok(poll, h, creds, len, auth_required, poll ? poll->auth_secret : no_secret)) return false;
    const char* user; size_t ulen; const char* pw; size_t plen;
    cred_split(creds, len, &user, &ulen, &pw, &plen);
    if (len) ray_ipc_set_user(h, user, ulen);   /* no credentials keeps the connection's user */
    return true;
}

/* Apply kdb's outbound compression policy to an already-serialized frame:
 * compress only when this connection qualifies (peer negotiated zip AND the
 * peer is not this host).  q_wire_compress owns the size and under-half
 * rules — it returns the frame unchanged (retained) when they do not hold,
 * and a compression error leaves the plain frame.  Consumes one ref of
 * `frame`, returns an owned frame (compressed or the original). */
static ray_t* frame_apply_zip(ray_t* frame, bool zip_ok)
{
    if (!zip_ok) return frame;
    ray_t* z = q_wire_compress(frame);
    if (RAY_IS_ERR(z)) { ray_error_free(z); return frame; }
    ray_release(frame);        /* z is the compressed frame, or `frame` retained */
    return z;
}

/* Queue one built frame behind what the connection already holds; any compression happens here, never at drain.
 * Consumes `frame`; 0, or -1 when there is no memory. */
static int conn_queue_frame(ray_selector_t* sel, ray_t* frame, bool zip_ok)
{
    frame = frame_apply_zip(frame, zip_ok);
    int rc = ray_poll_tx_push(sel, frame);
    ray_release(frame);
    return rc;
}

/* Serialize + queue one kdb frame: 0, or -1 when the value has no wire form or no memory. */
static int conn_queue_msg(ray_selector_t* sel, ray_t* msg, uint8_t msgtype, bool zip_ok)
{
    ray_t* frame = q_wire_serialize(msg, msgtype);
    if (!frame) return -1;
    if (RAY_IS_ERR(frame)) { ray_error_free(frame); return -1; }
    return conn_queue_frame(sel, frame, zip_ok);
}

/* The RESP frame for a result.  One q_wire cannot express must never leave
 * the client waiting forever (issue #285): substitute the serialization
 * error itself — errors always wire as -128h + code.  Owned, or NULL. */
static ray_t* resp_frame(ray_t* result)
{
    ray_t* frame = q_wire_serialize(result, RAY_IPC_MSG_RESP);
    if (frame && RAY_IS_ERR(frame)) {
        ray_t* sub = frame;                 /* the 'nyi/'type explains why */
        frame = q_wire_serialize(sub, RAY_IPC_MSG_RESP);
        ray_error_free(sub);
        if (frame && RAY_IS_ERR(frame)) { ray_error_free(frame); return NULL; }
    }
    return frame;
}

/* A reply waits behind the asyncs already queued on its handle, and the queue is written as far as the socket
 * takes it now that the request is complete.  May close the connection (a failed write). */
static void queue_response(ray_poll_t* poll, ray_selector_t* sel, ray_t* result, bool zip_ok)
{
    ray_t* frame = resp_frame(result);
    /* out of memory: the caller sees a close, not a wait for ever */
    if (!frame || conn_queue_frame(sel, frame, zip_ok) < 0) ray_poll_deregister(poll, sel->id);
    else                                                    ray_poll_tx_drain(poll, sel);
}

/* The legacy fixture server (ray_ipc_server_t) has no poll and no queue: its replies are written. */
static void send_response(ray_sock_t fd, ray_t* result)
{
    ray_t* frame = resp_frame(result);
    if (!frame) return;
    ray_sock_send(fd, ray_data(frame), (size_t)frame->len);
    ray_release(frame);
}

/* Decode one inbound payload (exactly one object, whole-buffer).
 * *is_wire_err is set when the payload is a well-formed top-level -128h
 * error — the REMOTE's error object, a valid response value.  *value_err
 * is set when the decode failed on the value itself ('badfunc — D0731b):
 * the frame length already delimits the message, so the error is returned
 * and the stream stays in sync.  Any other decode failure, or trailing
 * bytes, returns NULL: a malformed structure, the caller closes the
 * connection (dotz.md `.z.bm`). */
static ray_t* ipc_decode_payload(const uint8_t* p, size_t plen, int swap,
                                 int* is_wire_err, int* value_err)
{
    if (is_wire_err) *is_wire_err = 0;
    if (value_err) *value_err = 0;
    if (plen == 0) return NULL;
    if (p[0] == 0x80) {                     /* wire error -128h: 0x80 + text cstr */
        const uint8_t* nul = memchr(p + 1, 0, plen - 1);
        if (!nul || (size_t)(nul - p) != plen - 1) return NULL;
        if (is_wire_err) *is_wire_err = 1;
        return q_err_from_text((const char*)(p + 1), (size_t)(nul - (p + 1)));
    }
    size_t consumed = 0;
    int verr = 0;
    ray_t* v = q_wire_read_obj_ex(p, plen, &consumed, swap, 0, &verr);
    if (!v) return NULL;
    if (RAY_IS_ERR(v) && !(verr && consumed == plen)) { ray_error_free(v); return NULL; }
    if (consumed != plen) { ray_release(v); return NULL; }
    if (value_err) *value_err = verr;
    return v;
}

/* Dispatch one inbound request frame (msgtype 0/1) — shared by the poll
 * path and the legacy server path so the two cannot drift.  The caller
 * has already set the restricted flag + ipc ctx for this connection.
 * Returns 0 with *out_result owned (never NULL; RAY_NULL_OBJ for "no
 * result"), or -1 for protocol corruption — the caller must close the
 * connection and send nothing.  Only the poll path fires `.z.bm` /
 * answers 'badmsg on -1; the legacy server (C-fixture-only) keeps the
 * plain silent close. */
static int ipc_dispatch(uint8_t msgtype, uint8_t* payload, size_t plen,
                        int swap, ray_t** out_result)
{
    *out_result = NULL;
    q_err_drop();   /* request-entry error-payload backstop (q_repl's twin) —
                       a prior request's uncaught 'name text must not caption
                       this request's unrelated error */
    int value_err;
    ray_t* msg = ipc_decode_payload(payload, plen, swap, NULL, &value_err);
    if (!msg) return -1;
    if (value_err) {                        /* answered like an evaluation error; async drops it */
        *out_result = msg;
        return 0;
    }

    int hook_idx = (msgtype == RAY_IPC_MSG_SYNC) ? IPC_HOOK_SYNC
                                                 : IPC_HOOK_ASYNC;
    ray_t* hook = hook_lookup(hook_idx);
    ray_t* result = NULL;

    int async = msgtype == RAY_IPC_MSG_ASYNC;
    if (hook && !hook_is_q(hook)) {
        /* Dialect seam (string-C3): wire text decodes to a char vector; a
         * pure-rayfall process (no q runtime hook installed) still expects
         * the legacy string atom. */
        if (msg->type == RAY_CHARV && !ray_eval_remote_value_installed()) {
            ray_t* s = ray_str((const char*)ray_data(msg), (size_t)msg->len);
            ray_release(msg);
            msg = s;
        }
        result = async ? hook_fire_swallowed(hook, &msg, 1) : hook_fire(hook, &msg, 1);
        ray_release(msg);
    } else if (ray_eval_remote_value_installed()) {
        /* q: the handler, or handle 0's `value` of the message, under `\e` — the q layer shows an async error */
        result = q_ctx_remote_call(hook, msg, async ? Q_CTX_ASYNC : Q_CTX_SYNC, NULL, NULL);
        ray_release(msg);
    } else {
        result = ray_eval_remote_value(msg);
        ray_release(msg);
    }
    if (async && result && RAY_IS_ERR(result)) {   /* async never sends a response */
        ray_error_free(result);
        result = NULL;
    }

    /* A lazy result is an internal deferred-DAG representation that cannot
     * be serialized — force it to a concrete value before it reaches the
     * wire (issue #285). */
    if (result && ray_is_lazy(result))
        result = ray_lazy_materialize(result);  /* consumes the retain */
    *out_result = result ? result : RAY_NULL_OBJ;
    return 0;
}

/* ======================================================================
 * Poll-based IPC (new API)
 * ====================================================================== */

/* Per-connection state stored in selector->data.  Used for BOTH
 * directions: inbound conns accepted by a listener and outbound conns
 * registered by ray_ipc_connect — the selector id is the one handle
 * namespace either side of the wire works with. */
typedef struct {
    uint8_t          phase;
    uint8_t          msgtype;      /* current frame's msgtype */
    uint8_t          swap;         /* current frame is big-endian */
    uint8_t          zip;          /* current frame is compressed */
    bool             peer_zip;     /* peer negotiated compression (cap >= 1) */
    bool             local;        /* peer is this host (ray_sock_is_local) */
    uint32_t         plen;         /* current frame's payload length */
    uint8_t          hs[KDB_HS_MAX];  /* handshake creds accumulator */
    uint16_t         hs_len;
    int64_t          listener_id;  /* id of the listener selector; -1 = outbound, IPC_LINK = an adopted inbound link */
    bool             auth_required;  /* server has -u/-U */
    bool             restricted;     /* server has -u */
    bool             blocked;        /* server has -b */
    /* HTTP mode (phase RAY_IPC_PHASE_HTTP): request-header accumulator, byte
     * at a time like the handshake (the rx pump fires read_fn only on a FULL
     * buffer, so delimiter-terminated input cannot bulk-read). */
    uint8_t*         http_buf;
    uint32_t         http_len;
    uint32_t         http_cap;
    /* WS mode (phase RAY_IPC_PHASE_WS): opaque q_ws.c frame state.  Non-NULL
     * IS the "WS-marked handle" — the send paths below frame instead of
     * writing kdb-IPC bytes. */
    void*            ws;
    /* Sync round-trip state: while a ray_ipc_send waits on this conn it
     * pumps the rx machinery itself; a RESP frame is deposited here
     * instead of being evaluated.  Interleaved ASYNC/SYNC frames still
     * dispatch normally during the wait. */
    bool             sync_waiting;
    bool             sync_ready;
    bool             sync_badmsg;   /* deposited resp is a local 'badmsg — waiter closes after consuming */
    bool             sync_async;    /* the waiter is `h[]`: it takes the next ASYNC frame, and no RESP */
    uint32_t         sync_owed;     /* responses to waits a SIGINT abandoned: dropped as they arrive, in order */
    ray_t*           sync_resp;
    /* `-30!` deferred response, keyed to the request FRAME: every SYNC
     * dispatch on this conn takes the next sync_seq, and cur_sync_seq is the
     * innermost frame's (0 while an async frame, or nothing, is executing —
     * a nested wait can dispatch an async frame on the same conn).  defer_seq
     * names the frame whose reply is owed by handle; defer_replied once that
     * reply went out, so the frame's own return is not sent on top of it. */
    int64_t          sync_seq;
    int64_t          cur_sync_seq;
    int64_t          defer_seq;
    bool             defer_replied;
    /* TLS mode (phase RAY_IPC_PHASE_TLS): when the negotiation must be done by,
     * whether the first-byte sniff has already returned a verdict, and the
     * opaque q_tls.c handshake cookie (NULL until the first ClientHello byte). */
    int64_t          tls_deadline;
    bool             tls_decided;
    void*            tls_hs;
    /* GMT open time (q_dotz_now_ns(0)), stamped at accept/connect/ws-register
     * — the `opened` column of the q connection collector. */
    int64_t          open_ns;
    bool             local_close;   /* ray_ipc_close_local: no `.z.pc` */
    /* Per-connection identity (.z.u/.z.a/.pq.conns): the handshake userid —
     * the hs[] prefix, marked at creds parse BEFORE the auth hook fires (so
     * `.z.u` is right inside `.z.pw`) but interned LAZILY on first ask, never
     * for an unconsulted rejected handshake (auth probes must not grow the
     * permanent symbol table) — and the peer endpoint, stamped at accept/
     * connect. */
    int64_t          user_sym;     /* lazy intern cache; -1 = not yet */
    uint16_t         user_len;     /* userid = hs[0..user_len), when user_ok */
    uint8_t          user_ok;
    int32_t          peer_addr;    /* peer IPv4, host order; 0 = unknown */
    uint8_t          peer_unix;    /* AF_UNIX peer */
} ray_ipc_conn_data_t;

/* kdb's emit-compression gate for a connection: the peer negotiated
 * compression AND the peer is not this host (basics/ipc.md:380-387). */
static inline bool conn_zip_ok(const ray_ipc_conn_data_t* cd) {
    return cd->peer_zip && !cd->local;
}

/* The handshake userid, interned on FIRST ask only — an unconsulted
 * rejected handshake never touches the permanent symbol table. */
static int64_t conn_user_sym(ray_ipc_conn_data_t* cd) {
    if (!cd->user_ok) return -1;
    if (cd->user_sym < 0)
        cd->user_sym = ray_sym_intern_runtime((const char*)cd->hs,
                                              cd->user_len);
    return cd->user_sym;
}

/* Stamp the peer endpoint via getpeername — host-order IPv4 by the SAME
 * ntohl law as `.z.a` (q_dotz.c z_a); v4-mapped v6 unwraps exactly like
 * ray_sock_is_local.  The one capture home for all three register sites. */
static void conn_stamp_peer(ray_ipc_conn_data_t* cd, ray_sock_t fd) {
    struct sockaddr_storage ss;
    socklen_t slen = sizeof ss;
    if (getpeername(fd, (struct sockaddr*)&ss, &slen) != 0) return;
#ifdef AF_UNIX
    if (ss.ss_family == AF_UNIX) { cd->peer_unix = 1; return; }
#endif
    if (ss.ss_family == AF_INET) {
        const struct sockaddr_in* a4 = (const struct sockaddr_in*)&ss;
        cd->peer_addr = (int32_t)ntohl(a4->sin_addr.s_addr);
    } else if (ss.ss_family == AF_INET6) {
        const struct sockaddr_in6* a6 = (const struct sockaddr_in6*)&ss;
        if (IN6_IS_ADDR_V4MAPPED(&a6->sin6_addr)) {
            uint32_t v4;
            memcpy(&v4, a6->sin6_addr.s6_addr + 12, 4);
            cd->peer_addr = (int32_t)ntohl(v4);
        }
    }
}

static ray_t* ipc_read_handshake(ray_poll_t* poll, ray_selector_t* sel);
static ray_t* ipc_read_header(ray_poll_t* poll, ray_selector_t* sel);
static ray_t* ipc_read_payload(ray_poll_t* poll, ray_selector_t* sel);
static ray_t* ipc_read_http(ray_poll_t* poll, ray_selector_t* sel);
static ray_t* ipc_read_ws(ray_poll_t* poll, ray_selector_t* sel);
static ray_t* ipc_read_tls(ray_poll_t* poll, ray_selector_t* sel);
static void   ipc_on_close(ray_poll_t* poll, ray_selector_t* sel);

/* Wrappers matching ray_io_fn signature for socket recv and the queue's send */
static int64_t ipc_recv_fn(int64_t fd, uint8_t* buf, int64_t len) {
    return ray_sock_recv((ray_sock_t)fd, buf, (size_t)len);
}
static int64_t ipc_send_fn(int64_t fd, uint8_t* buf, int64_t len) {
    return ray_sock_send_some((ray_sock_t)fd, buf, (size_t)len);
}

/* Reap negotiations that have gone quiet.  Driven by accepts and by other
 * connections' handshake events rather than a timer: the point is that a silent
 * peer can never PARK the thread, and an attacker opening silent connections
 * necessarily generates the accepts that sweep the earlier ones. */
static void tls_hs_sweep(ray_poll_t* poll)
{
    int64_t now = ray_time_now_ms();
    for (uint32_t i = 0; i < poll->n_sels; i++) {
        ray_selector_t* s = poll->sels[i];
        if (!s || s->rx.read_fn != ipc_read_tls || !s->data) continue;
        ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)s->data;
        if (cd->tls_deadline && now >= cd->tls_deadline)
            ray_poll_deregister(poll, s->id);   /* NULLs the slot; safe to continue */
    }
}

/* Negotiation finished (or `-E 1` chose plain): hand the connection to the
 * ordinary kdb/HTTP handshake phase.  recv_fn is installed only NOW — during
 * negotiation the selector deliberately carries none, so no backend tries to
 * pump bytes out from under SSL_accept. */
static void tls_hs_settle(ray_poll_t* poll, ray_selector_t* sel,
                          ray_ipc_conn_data_t* cd)
{
    cd->phase        = RAY_IPC_PHASE_HANDSHAKE;
    cd->tls_deadline = 0;
    sel->rx.recv_fn  = ipc_recv_fn;
    sel->rx.read_fn  = ipc_read_handshake;
    ray_poll_rx_request(poll, sel, 1);
}

/* One non-blocking step of the `-E` accept-side negotiation, per readable
 * event.  Never waits: SSL_accept drives off the poll, so a peer that connects
 * and says nothing costs an idle fd until the sweep, not a stalled server. */
static ray_t* ipc_read_tls(ray_poll_t* poll, ray_selector_t* sel)
{
    /* The sweep may deregister — and free — THIS selector (our own deadline
     * expired while we sat unreadable).  Re-validate by saved id, never through
     * the pointer being validated (the epoll.c ray_poll_run idiom). */
    int64_t id = sel->id;
    tls_hs_sweep(poll);
    if (id < 0 || (uint32_t)id >= poll->n_sels || !poll->sels[id]) return NULL;
    sel = poll->sels[id];
    ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)sel->data;
    ray_sock_t fd = (ray_sock_t)sel->fd;

    int mode = q_tls_server_mode();
    if (mode != 0 && !cd->tls_decided) {
        int k = q_tls_server_sniff(fd);
        if (k < 0) return NULL;                 /* no byte yet — await another event */
        cd->tls_decided = true;
        /* A ClientHello starts 0x16, so a first byte that isn't one (or EOF) can never
         * become TLS.  The two modes take OPPOSITE actions on that verdict and must never
         * be merged: `-E 1` falls back to plaintext, `-E 2` REFUSES here rather than
         * stalling until the handshake deadline reaps it. */
        if (k == 0) {
            if (mode == 2) { ray_poll_deregister(poll, sel->id); return NULL; }
            tls_hs_settle(poll, sel, cd);
            return NULL;
        }
    }
    int r = q_tls_server_handshake(fd, &cd->tls_hs);
    if (r == 0) return NULL;                    /* needs another event */
    if (r < 0) { ray_poll_deregister(poll, sel->id); return NULL; }
    tls_hs_settle(poll, sel, cd);
    return NULL;
}

/* Accept callback — called when listener fd is readable */
static ray_t* ipc_accept(ray_poll_t* poll, ray_selector_t* sel)
{
    ray_sock_t new_fd = ray_sock_accept((ray_sock_t)sel->fd);
    if (new_fd == RAY_INVALID_SOCK) return NULL;
    ray_sock_set_nonblocking(new_fd);

    ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)ray_sys_alloc(
                                    sizeof(ray_ipc_conn_data_t));
    if (!cd) { ray_sock_close(new_fd); return NULL; }
    memset(cd, 0, sizeof(*cd));
    /* `-E` decides which phase this connection starts in.  Mode 0 never enters
     * the TLS phase at all, so the default server path is untouched. */
    bool tls = q_tls_server_mode() != 0;
    cd->phase = tls ? RAY_IPC_PHASE_TLS : RAY_IPC_PHASE_HANDSHAKE;
    if (tls) cd->tls_deadline = ray_time_now_ms() + RAY_IPC_TLS_HS_MS;
    cd->listener_id = sel->id;
    cd->open_ns = q_dotz_now_ns(0);
    cd->auth_required = (poll->auth_secret[0] != '\0') || g_auth_file;
    cd->restricted    = poll->restricted;
    cd->blocked       = poll->blocked;
    cd->local         = ray_sock_is_local(new_fd);   /* emit-zip gate */
    cd->user_sym      = -1;
    conn_stamp_peer(cd, new_fd);

    ray_poll_reg_t reg = {0};
    reg.fd       = (int64_t)new_fd;
    reg.type     = RAY_SEL_SOCKET;
    reg.recv_fn  = tls ? NULL : ipc_recv_fn;
    reg.send_fn  = ipc_send_fn;
    reg.read_fn  = tls ? ipc_read_tls : ipc_read_handshake;
    reg.close_fn = ipc_on_close;
    reg.data     = cd;

    int64_t id = ray_poll_register(poll, &reg);
    if (id < 0) {
        ray_sock_close(new_fd);
        ray_sys_free(cd);
        return NULL;
    }

    if (tls) { tls_hs_sweep(poll); return NULL; }   /* no rx buffer while negotiating */

    /* The kdb creds line is NUL-terminated (variable length): accumulate
     * one byte at a time until the terminator. */
    ray_selector_t* ns = ray_poll_get(poll, id);
    if (ns) ray_poll_rx_request(poll, ns, 1);

    return NULL;
}

/* Shared handshake completion: parse [user:pass][capbyte?] out of the
 * accumulated creds line, authenticate, and either reply with the common
 * capability byte (accept) or signal reject (kdb closes silently).
 * Returns true on accept. */
/* out_common (nullable) receives the negotiated capability byte we reply
 * with — its >= 1 bit is the peer's compression eligibility (basics/ipc.md
 * capability table). */
static bool kdb_handshake_complete(ray_poll_t* poll, int64_t handle,
                                   ray_sock_t fd, ray_ipc_conn_data_t* cd,
                                   const uint8_t* hs, size_t hs_len,
                                   bool auth_required, const char* secret,
                                   uint8_t* out_common)
{
    uint8_t cap = 0;
    size_t  clen = hs_len;
    /* Capability byte: last pre-NUL byte when <= 6; older clients omit it
     * (creds are ASCII, so a control byte can only be the capability). */
    if (clen >= 1 && hs[clen - 1] <= 6) { cap = hs[clen - 1]; clen--; }

    /* Mark the userid span before ANY hook fires.  cd==NULL: legacy fixture server. */
    if (cd) {
        const char* user; size_t ulen; const char* pw; size_t plen;
        cred_split(hs, clen, &user, &ulen, &pw, &plen);
        cd->user_len = (uint16_t)ulen;
        cd->user_ok  = 1;
    }

    if (!creds_ok(poll, handle, hs, clen, auth_required, secret)) return false;   /* kdb rejects by closing */

    uint8_t common = cap < KDB_CAPABILITY ? cap : KDB_CAPABILITY;
    if (out_common) *out_common = common;
    ray_sock_send(fd, &common, 1);
    return true;
}

/* ===== Same-port HTTP (kb/http.md: the IPC listening port doubles as the
 * webserver).  An IPC handshake is "user:pass\0" — consumed at its NUL — so a
 * connection whose accumulated first bytes exactly spell an HTTP method token
 * is a browser, not a kdb client (a creds line starting "GET " is the
 * inherent single-port ambiguity, accepted; anything NOT matching a token
 * keeps the existing garbage-input path).  Semantics live in qlang/q_http.c;
 * this file only accumulates the request and routes it. */
#define KDB_HTTP_MAX (16u * 1024u)            /* request-header hard cap */

/* Sniff the request-line SHAPE, not a fixed method list: >=1 uppercase-ASCII
 * method chars followed by a single space (covers GET/POST and any extension
 * method — PROPFIND, MKCOL, … — which the responder then answers 501).  Fires
 * exactly when the accumulator IS "<UPPER>+ " so the byte-at-a-time caller
 * triggers on the space.  A kdb creds line ("user:pass") has no such prefix. */
static bool http_sniff(const uint8_t* hs, uint16_t n) {
    if (n < 2 || hs[n - 1] != ' ') return false;
    for (uint16_t i = 0; i + 1 < n; i++)
        if (hs[i] < 'A' || hs[i] > 'Z') return false;
    return true;
}

static int http_append(ray_ipc_conn_data_t* cd, const uint8_t* b, size_t n) {
    if (cd->http_len + n > KDB_HTTP_MAX) return -1;
    if (cd->http_len + n > cd->http_cap) {
        uint32_t cap = cd->http_cap ? cd->http_cap * 2 : 512;
        while (cap < cd->http_len + n) cap *= 2;
        uint8_t* nb = (uint8_t*)ray_sys_alloc(cap);
        if (!nb) return -1;
        if (cd->http_buf) {
            memcpy(nb, cd->http_buf, cd->http_len);
            ray_sys_free(cd->http_buf);
        }
        cd->http_buf = nb;
        cd->http_cap = cap;
    }
    memcpy(cd->http_buf + cd->http_len, b, n);
    cd->http_len += (uint32_t)n;
    return 0;
}

static ray_t* ipc_read_http(ray_poll_t* poll, ray_selector_t* sel)
{
    if (!sel->rx.buf || sel->rx.buf->offset < 1) return NULL;
    ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)sel->data;
    uint8_t b = sel->rx.buf->data[0];
    if (http_append(cd, &b, 1) != 0) {        /* 16 KiB cap or OOM */
        if (cd->http_len >= KDB_HTTP_MAX)
            q_http_send_simple((ray_sock_t)sel->fd, 431,
                               "Request Header Fields Too Large");
        ray_poll_deregister(poll, sel->id);
        return NULL;
    }
    if (cd->http_len >= 4 &&
        memcmp(cd->http_buf + cd->http_len - 4, "\r\n\r\n", 4) == 0) {
        /* Expose the handle ctx across the handler, exactly as the `.z.wo`
         * hook below does, so `.z.w`/`.z.e` resolve inside `.z.ph`. */
        int64_t     hprev = ipc_ctx_handle();
        ray_poll_t* hpp   = ipc_ctx_poll();
        ipc_ctx_set(sel->id, poll);
        bool prev_restricted = ray_eval_get_restricted(), prev_blocked = ray_eval_get_blocked();
        ray_eval_set_restricted(cd->restricted);
        ray_eval_set_blocked(cd->blocked);
        int up = q_http_respond((ray_sock_t)sel->fd, cd->http_buf, cd->http_len,
                                cd->auth_required);
        ray_eval_set_restricted(prev_restricted);
        ray_eval_set_blocked(prev_blocked);
        ipc_ctx_set(hprev, hpp);
        /* Q_WS_UPGRADED = 101 sent (kb/websockets.md): switch this connection to the WS
         * frame pump.  Alloc failure after the 101 just closes. */
        if ((up & Q_WS_UPGRADED) && (cd->ws = q_ws_conn_new(Q_WS_SERVER, up & Q_WS_DEFLATE)) != NULL) {
            ray_sys_free(cd->http_buf);
            cd->http_buf = NULL; cd->http_len = 0; cd->http_cap = 0;
            cd->phase = RAY_IPC_PHASE_WS;
            sel->rx.read_fn = ipc_read_ws;
            ray_poll_rx_request(poll, sel, q_ws_want((q_ws_conn_t*)cd->ws));
            /* fire `.z.wo` AFTER arming the read (the .z.po pattern);
             * handle ctx exposed so `.z.w` resolves inside the hook.  The hook
             * may close this very conn — sel is not touched after. */
            int64_t prev = ipc_ctx_handle();
            ray_poll_t* pp = ipc_ctx_poll();
            ipc_ctx_set(sel->id, poll);
            q_ws_on_open(sel->fd);
            ipc_ctx_set(prev, pp);
            return NULL;
        }
        if (!(up & Q_HTTP_KEEP)) {
            ray_poll_deregister(poll, sel->id);
            return NULL;
        }
        cd->http_len = 0;
        cd->user_ok  = 0;   /* each request authenticates afresh */
        cd->user_sym = -1;
    }
    ray_poll_rx_request(poll, sel, 1);
    return NULL;
}

/* WS frame pump: exact-size reads sized by q_ws.c (header, then extension,
 * then payload).  All framing/dispatch semantics live in qlang/q_ws.c; this
 * leg only moves bytes and applies the eval context, like ipc_read_payload. */
static ray_t* ipc_read_ws(ray_poll_t* poll, ray_selector_t* sel)
{
    ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)sel->data;
    if (!sel->rx.buf || sel->rx.buf->offset < sel->rx.buf->size) return NULL;
    int64_t    id = sel->id;
    ray_sock_t fd = (ray_sock_t)sel->fd;
    /* Detach the buffer BEFORE dispatch (the ipc_read_payload pattern): a
     * `.z.ws` handler may close this very connection, freeing the selector's
     * rx state under q_ws_feed. */
    ray_poll_buf_t* buf = sel->rx.buf;
    sel->rx.buf = NULL;
    bool prev_restricted = ray_eval_get_restricted(), prev_blocked = ray_eval_get_blocked();
    ray_eval_set_restricted(cd->restricted);
    ray_eval_set_blocked(cd->blocked);
    int64_t prev = ipc_ctx_handle();
    ray_poll_t* pp = ipc_ctx_poll();
    ipc_ctx_set(id, poll);
    int64_t want = q_ws_feed((q_ws_conn_t*)cd->ws, fd,
                             buf->data, (size_t)buf->offset);
    ipc_ctx_set(prev, pp);
    ray_eval_set_restricted(prev_restricted);
    ray_eval_set_blocked(prev_blocked);
    ray_poll_buf_free(buf);
    /* Re-resolve: the handler may have closed us.  The read_fn check also
     * defeats slot-id/allocation reuse (a fresh conn can never be parked on
     * ipc_read_ws synchronously — an upgrade needs its own poll cycles). */
    sel = ray_poll_get(poll, id);
    if (!sel || sel->data != (void*)cd || sel->rx.read_fn != ipc_read_ws)
        return NULL;
    if (want <= 0) { ray_poll_deregister(poll, id); return NULL; }
    ray_poll_rx_request(poll, sel, want);
    return NULL;
}

static ray_t* ipc_read_handshake(ray_poll_t* poll, ray_selector_t* sel)
{
    if (!sel->rx.buf || sel->rx.buf->offset < 1) return NULL;
    ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)sel->data;

    uint8_t b = sel->rx.buf->data[0];
    if (b != 0x00) {
        if (cd->hs_len >= KDB_HS_MAX) {       /* creds line absurdly long */
            ray_poll_deregister(poll, sel->id);
            return NULL;
        }
        cd->hs[cd->hs_len++] = b;
        if (http_sniff(cd->hs, cd->hs_len)) { /* browser, not a kdb client */
            if (http_append(cd, cd->hs, cd->hs_len) != 0) {
                ray_poll_deregister(poll, sel->id);
                return NULL;
            }
            cd->phase = RAY_IPC_PHASE_HTTP;
            sel->rx.read_fn = ipc_read_http;
        }
        ray_poll_rx_request(poll, sel, 1);
        return NULL;
    }

    uint8_t neg_cap = 0;
    if (!kdb_handshake_complete(poll, sel->id, (ray_sock_t)sel->fd, cd,
                                cd->hs, cd->hs_len,
                                cd->auth_required, poll->auth_secret,
                                &neg_cap)) {
        ray_poll_deregister(poll, sel->id);
        return NULL;
    }
    cd->peer_zip = (neg_cap >= 1);            /* emit-compression eligibility */

    cd->phase = RAY_IPC_PHASE_HEADER;
    sel->rx.read_fn = ipc_read_header;
    ray_poll_rx_request(poll, sel, KDB_HDR_LEN);
    /* Connection is now fully ready for inbound messages.  Fire
     * `.z.po` AFTER we've requested the next read, so a hook that
     * calls back into the server can't race the read pump. */
    hook_call_lifecycle(poll, IPC_HOOK_OPEN, sel->id, sel->fd, cd->open_ns);
    return NULL;
}

static ray_t* ipc_read_header(ray_poll_t* poll, ray_selector_t* sel)
{
    if (!sel->rx.buf || sel->rx.buf->offset < KDB_HDR_LEN)
        return NULL;

    ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)sel->data;
    uint8_t msgtype; int swap; uint8_t zip; uint32_t plen;
    if (kdb_hdr_parse(sel->rx.buf->data, &msgtype, &swap, &zip, &plen) != 0) {
        ray_poll_deregister(poll, sel->id);
        return NULL;
    }
    cd->msgtype = msgtype;
    cd->swap    = (uint8_t)swap;
    cd->zip     = zip;
    cd->plen    = plen;

    cd->phase = RAY_IPC_PHASE_PAYLOAD;
    sel->rx.read_fn = ipc_read_payload;
    ray_poll_rx_request(poll, sel, (int64_t)plen);

    return NULL;
}

static ray_t* ipc_read_payload(ray_poll_t* poll, ray_selector_t* sel)
{
    ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)sel->data;

    if (!sel->rx.buf || sel->rx.buf->offset < (int64_t)cd->plen)
        return NULL;

    /* Detach the payload buffer and advance the state machine to the
     * next header BEFORE dispatching: the eval below may re-enter this
     * connection's rx pump (a hook doing a nested sync round-trip on
     * the same handle), and that pump must find the selector parked on
     * a fresh header read — not on this very payload, which would
     * re-dispatch it.  Same reason for the local frame-info copies: a
     * nested frame would overwrite cd->msgtype/swap/plen under us. */
    uint8_t  msgtype = cd->msgtype;
    int      swap    = cd->swap;
    uint8_t  zip     = cd->zip;
    uint32_t plen    = cd->plen;
    ray_poll_buf_t*  payload = sel->rx.buf;
    int64_t          id      = sel->id;
    sel->rx.buf = NULL;
    cd->phase = RAY_IPC_PHASE_HEADER;
    sel->rx.read_fn = ipc_read_header;
    ray_poll_rx_request(poll, sel, KDB_HDR_LEN);

    /* A corrupt compressed frame keeps its raw bytes: .z.bm reports what arrived. */
    uint8_t* pdata = payload->data;
    ray_t*   uz    = NULL;
    bool     zbad  = false;
    if (zip) {
        uz = q_wire_uncompress_payload(payload->data, (size_t)plen, swap);
        if (!uz || RAY_IS_ERR(uz)) {
            if (uz) ray_error_free(uz);
            uz = NULL;
            zbad = true;
        } else {
            ray_poll_buf_free(payload);
            payload = NULL;
            pdata = (uint8_t*)ray_data(uz);
            plen  = (uint32_t)uz->len;
        }
    }

    /* Response frame (or the ASYNC frame an `h[]` waits for): deposit it
     * for the waiter on this conn instead of evaluating it.  A response nobody waits for has
     * no defined meaning — log and drop.  A malformed structure (or
     * trailing bytes) closes the connection so the waiter observes a clean
     * 'badmsg instead of a bogus value; a value-level decode error such as
     * 'badfunc is itself the response. */
    bool async_taken = msgtype == RAY_IPC_MSG_ASYNC && cd->sync_async && !cd->sync_ready;
    if (msgtype == RAY_IPC_MSG_RESP || async_taken) {
        int is_wire_err = 0;
        ray_t* obj = zbad ? NULL : ipc_decode_payload(pdata, (size_t)plen, swap,
                                                      &is_wire_err, NULL);
        if (!obj) {              /* malformed data structure — .z.bm (dotz.md) */
            hook_call_badmsg(poll, id, sel->fd, cd->open_ns, pdata, (size_t)plen);  /* (1) */
            if (payload) ray_poll_buf_free(payload);
            if (uz) ray_release(uz);
            /* the hook may itself have closed this handle — revalidate
             * before touching cd */
            ray_selector_t* cur = ray_poll_get(poll, id);
            if (!cur || cur->data != (void*)cd) return NULL;
            if (cd->sync_waiting && !cd->sync_ready) {
                /* deposit 'badmsg; the waiter closes after consuming (2,3) */
                cd->sync_resp   = ray_error("badmsg", NULL);
                cd->sync_ready  = true;
                cd->sync_badmsg = true;
            } else {
                ray_poll_deregister(poll, id);
            }
            return NULL;
        }
        if (payload) ray_poll_buf_free(payload);
        if (uz) ray_release(uz);
        if (async_taken) {
            cd->sync_resp  = obj;
            cd->sync_ready = true;
        } else if (cd->sync_owed) {
            cd->sync_owed--;
            if (RAY_IS_ERR(obj)) ray_error_free(obj);
            else if (obj != RAY_NULL_OBJ) ray_release(obj);
        } else if (cd->sync_waiting && !cd->sync_async && !cd->sync_ready) {
            cd->sync_resp  = obj;
            cd->sync_ready = true;
        } else {
            fprintf(stderr, "ipc: dropping unexpected response frame "
                            "(handle=%lld)\n", (long long)id);
            if (RAY_IS_ERR(obj)) ray_error_free(obj);
            else if (obj != RAY_NULL_OBJ) ray_release(obj);
        }
        return NULL;
    }

    bool prev_restricted = ray_eval_get_restricted(), prev_blocked = ray_eval_get_blocked();
    ray_eval_set_restricted(cd->restricted);
    ray_eval_set_blocked(cd->blocked);

    /* Expose this connection's selector id to `.ipc.handle` (and its
     * poll to handle resolution) for the duration of any hook that
     * runs inside the dispatch.  Save/restore so a hook that itself
     * opens a nested IPC round-trip doesn't leave the wrong handle
     * visible when its caller resumes. */
    int64_t prev_handle = ipc_ctx_handle();
    ray_poll_t* prev_poll = ipc_ctx_poll();
    ipc_ctx_set(id, poll);
    int64_t prev_seq = cd->cur_sync_seq;
    int64_t seq      = msgtype == RAY_IPC_MSG_SYNC ? ++cd->sync_seq : 0;
    cd->cur_sync_seq = seq;

    ray_t* result = NULL;
    int rc = zbad ? -1 : ipc_dispatch(msgtype, pdata, (size_t)plen, swap, &result);

    ipc_ctx_set(prev_handle, prev_poll);
    ray_eval_set_restricted(prev_restricted);
    ray_eval_set_blocked(prev_blocked);
    /* the eval may have closed this very connection — revalidate before
     * touching cd again */
    ray_selector_t* cur = ray_poll_get(poll, id);
    bool live = cur && cur->data == (void*)cd;
    if (live) cd->cur_sync_seq = prev_seq;

    if (rc != 0) {           /* malformed data structure — .z.bm (dotz.md) */
        hook_call_badmsg(poll, id, sel->fd, cd->open_ns, pdata, (size_t)plen);      /* (1) */
        if (msgtype == RAY_IPC_MSG_SYNC) {
            /* bare 'badmsg to the requester (3) — the hook may have closed
             * this handle, so revalidate before writing to its fd */
            cur = ray_poll_get(poll, id);
            if (cur && cur->data == (void*)cd) {
                ray_t* e = ray_error("badmsg", NULL);
                queue_response(poll, cur, e, conn_zip_ok(cd));
                ray_error_free(e);
            }
        }
        if (payload) ray_poll_buf_free(payload);
        if (uz) ray_release(uz);
        ray_poll_deregister(poll, id);        /* close + .z.pc (2) */
        return NULL;
    }
    if (payload) ray_poll_buf_free(payload);
    if (uz) ray_release(uz);

    /* Send response for sync messages — unless the callback deferred THIS
     * frame's (`-30!(::)`): its reply is owed later by handle, or already went
     * out inside the request. */
    if (msgtype == RAY_IPC_MSG_SYNC && live) {
        if (cd->defer_seq != seq)
            queue_response(poll, cur, result, conn_zip_ok(cd));
        else if (cd->defer_replied)
            cd->defer_seq = 0;
    }
    if (RAY_IS_ERR(result)) ray_error_free(result);
    else if (result != RAY_NULL_OBJ) ray_release(result);

    return NULL;
}

/* A frame deposited for a waiter that never consumed it would otherwise leak. */
static void sync_drop_resp(ray_ipc_conn_data_t* cd)
{
    if (!cd->sync_resp) return;
    if (RAY_IS_ERR(cd->sync_resp)) ray_error_free(cd->sync_resp);
    else if (cd->sync_resp != RAY_NULL_OBJ) ray_release(cd->sync_resp);
    cd->sync_resp = NULL;
}

static void ipc_on_close(ray_poll_t* poll, ray_selector_t* sel)
{
    bool conn = sel->data != NULL;
    /* Fire `.z.pc` BEFORE tearing the per-conn state down so a
     * hook reading `.ipc.handle` still sees this connection's id, and
     * before the listener's own close path (which would otherwise also
     * route through here) runs the hook with a stale fd.  Guard on:
     *   - sel->data: the listener itself has no conn data.
     *   - phase ≥ HEADER: the connection completed its handshake — an
     *     outbound conn is born there, so `.z.pc` fires whether this side
     *     opened or accepted it (ref/dotz.md:583; the inbound-only pairing
     *     with on.open was retired 2026-09-18, D46).
     *   - !local_close: this side's own q `hclose` fires none (ref/dotz.md:611). */
    if (sel->data) {
        ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)sel->data;
        /* this side's hclose drops what is unsent (kdbx/ref/hopen.md:163); any other close writes what the socket
         * takes without blocking — a reply to a peer that half-closed after its request, a WebSocket close frame */
        if (!cd->local_close && sel->tx.head) ray_poll_tx_write(sel);
        if (!cd->local_close && (cd->phase == RAY_IPC_PHASE_HEADER ||
                                 cd->phase == RAY_IPC_PHASE_PAYLOAD)) {
            /* closed BEFORE the hook runs: gone from `.z.W`, `.z.w` is 0i
             * and `.z.u`/`.z.a` are local (the read_fn filter every
             * collector and conn_resolve share) */
            sel->rx.read_fn = NULL;
            hook_call_lifecycle(poll, IPC_HOOK_CLOSE, sel->id, sel->fd, cd->open_ns);
        }
        if (cd->http_buf) {     /* HTTP-mode request accumulator */
            ray_sys_free(cd->http_buf);
            cd->http_buf = NULL;
        }
        if (cd->ws) {           /* WS frame state + `.z.wc` (fires AFTER close
                                 * semantics, dotz.md — no handle ctx set) */
            if (cd->phase == RAY_IPC_PHASE_WS)
                q_ws_on_close(sel->fd);
            q_ws_conn_free((q_ws_conn_t*)cd->ws);
            cd->ws = NULL;
        }
        sync_drop_resp(cd);     /* the connection died mid-round-trip */
        /* A negotiation abandoned mid-flight still owns an SSL/ctx pair; a
         * COMPLETED session is the overlay's and ray_sock_close frees that. */
        q_tls_server_handshake_abort(&cd->tls_hs);
        ray_sys_free(sel->data);
        sel->data = NULL;
    }
    ray_sock_close((ray_sock_t)sel->fd);
    if (conn && g_closed_fn) g_closed_fn(sel->fd);
}

/* the link a worker serves is its whole life: once it closes, the poll loop ends */
static void ipc_on_link_close(ray_poll_t* poll, ray_selector_t* sel)
{
    ipc_on_close(poll, sel);
    ray_poll_exit(poll, 0);
}

int64_t ray_ipc_listen(ray_poll_t* poll, uint16_t port)
{
    return ray_ipc_listen_at(poll, htonl(INADDR_ANY), port, false);
}

int64_t ray_ipc_listen_at(ray_poll_t* poll, uint32_t ip, uint16_t port, bool reuseport)
{
    if (!poll) return -1;

    ray_sock_t fd = ray_sock_listen_at(ip, port, reuseport);
    if (fd == RAY_INVALID_SOCK) return -1;
    ray_sock_set_nonblocking(fd);

    ray_poll_reg_t reg = {0};
    reg.fd       = (int64_t)fd;
    reg.type     = RAY_SEL_SOCKET;
    reg.read_fn  = ipc_accept;
    reg.close_fn = ipc_on_close;

    int64_t id = ray_poll_register(poll, &reg);
    if (id < 0) {
        ray_sock_close(fd);
        return -1;
    }
    return id;
}

/* ======================================================================
 * Server API (legacy — wraps its own poll; used by C test fixtures)
 * ====================================================================== */

static void conn_close(ray_ipc_server_t* srv, ray_ipc_conn_t* c)
{
    /* `.z.pc` fires only for conns that were actually opened —
     * a slot whose phase never advanced past HANDSHAKE was never
     * announced via on.open and so shouldn't be announced via on.close.
     * Keeps the pair balanced for the user. */
    if (c->phase == RAY_IPC_PHASE_HEADER ||
        c->phase == RAY_IPC_PHASE_PAYLOAD) {
        hook_call_lifecycle(NULL, IPC_HOOK_CLOSE, (int64_t)(c - srv->conns), (int64_t)c->fd, 0);
    }

#if defined(__linux__)
    epoll_ctl(srv->poll_fd, EPOLL_CTL_DEL, c->fd, NULL);
#elif defined(__APPLE__)
    struct kevent kev;
    EV_SET(&kev, c->fd, EVFILT_READ, EV_DELETE, 0, 0, NULL);
    kevent(srv->poll_fd, &kev, 1, NULL, 0, NULL);
#else
    (void)srv;
#endif

    ray_sock_close(c->fd);
    if (c->rx_buf) ray_sys_free(c->rx_buf);
    c->fd      = RAY_INVALID_SOCK;
    c->rx_buf  = NULL;
    c->rx_len  = 0;
    c->rx_need = 0;
    c->hs_len  = 0;

    uint32_t idx = (uint32_t)(c - srv->conns);
    if (idx + 1 < srv->n_conns)
        srv->conns[idx] = srv->conns[srv->n_conns - 1];
    if (srv->n_conns > 0) srv->n_conns--;
}

/* One handshake byte at a time (see the poll path): accumulate into
 * c->hs until the NUL terminator, then authenticate + reply/close. */
static void conn_on_handshake(ray_ipc_server_t* srv, ray_ipc_conn_t* c)
{
    uint8_t b = c->rx_buf[0];
    c->rx_len = 0;                       /* reuse the 1-byte buffer */

    if (b != 0x00) {
        if (c->hs_len >= KDB_HS_MAX) { conn_close(srv, c); return; }
        c->hs[c->hs_len++] = b;
        return;
    }

    bool auth_req = (srv->auth_secret[0] != '\0') || g_auth_file;
    /* Legacy C-fixture server (ray_ipc_conn_t): this struct tracks neither
     * peer capability nor locality, so it cannot compute
     * the emit-compression policy — by design it never compresses (see the
     * send_response call below).  An intentional limitation of the legacy
     * path, not an assumed invariant; the negotiated capability is unused. */
    if (!kdb_handshake_complete(NULL, (int64_t)(c - srv->conns), c->fd, NULL,
                                c->hs, c->hs_len, auth_req,
                                srv->auth_secret, NULL)) {
        conn_close(srv, c);
        return;
    }

    ray_sys_free(c->rx_buf);
    c->rx_buf  = NULL;
    c->rx_len  = 0;
    c->rx_need = KDB_HDR_LEN;
    c->phase   = RAY_IPC_PHASE_HEADER;
    hook_call_lifecycle(NULL, IPC_HOOK_OPEN, (int64_t)(c - srv->conns), (int64_t)c->fd, 0);
}

static void conn_on_header(ray_ipc_server_t* srv, ray_ipc_conn_t* c)
{
    uint8_t msgtype; int swap; uint8_t zip; uint32_t plen;
    if (kdb_hdr_parse(c->rx_buf, &msgtype, &swap, &zip, &plen) != 0) {
        conn_close(srv, c);
        return;
    }
    c->msgtype = msgtype;
    c->swap    = (uint8_t)swap;
    c->zip     = zip;
    c->plen    = plen;

    ray_sys_free(c->rx_buf);
    c->rx_buf = (uint8_t*)ray_sys_alloc((size_t)plen);
    if (!c->rx_buf) { conn_close(srv, c); return; }
    c->rx_len  = 0;
    c->rx_need = (size_t)plen;
    c->phase   = RAY_IPC_PHASE_PAYLOAD;
}

static void conn_on_payload(ray_ipc_server_t* srv, ray_ipc_conn_t* c)
{
    /* Compressed frame (Phase F): decompress before dispatch, mirroring
     * the poll path.  Corrupt frames close the connection. */
    uint8_t* pdata = c->rx_buf;
    size_t   pdlen = c->rx_len;
    ray_t*   uz    = NULL;
    if (c->zip) {
        uz = q_wire_uncompress_payload(c->rx_buf, c->rx_len, c->swap);
        if (!uz || RAY_IS_ERR(uz)) {
            if (uz) ray_error_free(uz);
            conn_close(srv, c);
            return;
        }
        pdata = (uint8_t*)ray_data(uz);
        pdlen = (size_t)uz->len;
    }

    bool prev = ray_eval_get_restricted();
    ray_eval_set_restricted(srv->restricted);

    /* Conn-array index doubles as the handle on the legacy path —
     * stable for the connection's lifetime, distinct across active
     * connections, freed back to the pool on close.  Mirrored shape
     * of the poll path's sel->id. */
    int64_t prev_handle = ipc_ctx_handle();
    ray_poll_t* prev_poll = ipc_ctx_poll();
    ipc_ctx_set((int64_t)(c - srv->conns), prev_poll);

    ray_t* result = NULL;
    int rc = ipc_dispatch(c->msgtype, pdata, pdlen, c->swap, &result);

    ipc_ctx_set(prev_handle, prev_poll);
    ray_eval_set_restricted(prev);
    if (uz) ray_release(uz);

    if (rc != 0) { conn_close(srv, c); return; }   /* protocol corruption */

    if (c->msgtype == RAY_IPC_MSG_SYNC)
        send_response(c->fd, result);   /* legacy path: no emit compression (see conn_on_handshake) */
    if (RAY_IS_ERR(result)) ray_error_free(result);
    else if (result != RAY_NULL_OBJ) ray_release(result);

    ray_sys_free(c->rx_buf);
    c->rx_buf  = NULL;
    c->rx_len  = 0;
    c->rx_need = KDB_HDR_LEN;
    c->phase   = RAY_IPC_PHASE_HEADER;
}

static void conn_on_readable(ray_ipc_server_t* srv, ray_ipc_conn_t* c)
{
    if (!c->rx_buf) {
        c->rx_buf = (uint8_t*)ray_sys_alloc(c->rx_need);
        if (!c->rx_buf) { conn_close(srv, c); return; }
    }

    int64_t n = ray_sock_recv(c->fd, c->rx_buf + c->rx_len,
                              c->rx_need - c->rx_len);
    if (n <= 0) { conn_close(srv, c); return; }
    c->rx_len += (size_t)n;

    if (c->rx_len < c->rx_need) return;

    switch (c->phase) {
    case RAY_IPC_PHASE_HANDSHAKE: conn_on_handshake(srv, c); break;
    case RAY_IPC_PHASE_HEADER:    conn_on_header(srv, c);    break;
    case RAY_IPC_PHASE_PAYLOAD:   conn_on_payload(srv, c);   break;
    }
}

ray_err_t ray_ipc_server_init(ray_ipc_server_t* srv, uint16_t port)
{
    memset(srv, 0, sizeof(*srv));
    srv->listen_fd = ray_sock_listen(port);
    if (srv->listen_fd == RAY_INVALID_SOCK) return RAY_ERR_IO;
    ray_sock_set_nonblocking(srv->listen_fd);

#if defined(__linux__)
    srv->poll_fd = epoll_create1(EPOLL_CLOEXEC);
    if (srv->poll_fd < 0) {
        ray_sock_close(srv->listen_fd);
        return RAY_ERR_IO;
    }
    struct epoll_event ev = { .events = EPOLLIN, .data.fd = srv->listen_fd };
    epoll_ctl(srv->poll_fd, EPOLL_CTL_ADD, srv->listen_fd, &ev);
#elif defined(__APPLE__)
    srv->poll_fd = kqueue();
    if (srv->poll_fd < 0) {
        ray_sock_close(srv->listen_fd);
        return RAY_ERR_IO;
    }
    struct kevent kev;
    EV_SET(&kev, srv->listen_fd, EVFILT_READ, EV_ADD, 0, 0, NULL);
    kevent(srv->poll_fd, &kev, 1, NULL, 0, NULL);
#else
    srv->poll_fd = -1;
#endif

    srv->running = true;
    return RAY_OK;
}

void ray_ipc_server_destroy(ray_ipc_server_t* srv)
{
    for (uint32_t i = 0; i < srv->n_conns; i++) {
        ray_ipc_conn_t* c = &srv->conns[i];
        if (c->fd != RAY_INVALID_SOCK) {
            if (c->rx_buf) ray_sys_free(c->rx_buf);
            ray_sock_close(c->fd);
        }
    }
    srv->n_conns = 0;

    ray_sock_close(srv->listen_fd);
    srv->listen_fd = RAY_INVALID_SOCK;

    if (srv->poll_fd >= 0) {
#ifndef RAY_OS_WINDOWS
        close(srv->poll_fd);
#endif
    }
    srv->poll_fd = -1;
    srv->running = false;
}

int ray_ipc_poll(ray_ipc_server_t* srv, int timeout_ms)
{
    int ready = 0;

#if defined(__linux__)
    struct epoll_event events[RAY_IPC_MAX_EVENTS];
    int nfds = epoll_wait(srv->poll_fd, events, RAY_IPC_MAX_EVENTS, timeout_ms);
    if (nfds < 0) return (errno == EINTR) ? 0 : -1;

    for (int i = 0; i < nfds; i++) {
        int fd = events[i].data.fd;

        if (fd == srv->listen_fd) {
            ray_sock_t new_fd = ray_sock_accept(srv->listen_fd);
            if (new_fd == RAY_INVALID_SOCK) continue;
            ray_sock_set_nonblocking(new_fd);
            if (srv->n_conns >= RAY_IPC_MAX_CONNS) {
                ray_sock_close(new_fd);
                continue;
            }
            ray_ipc_conn_t* c = &srv->conns[srv->n_conns++];
            memset(c, 0, sizeof(*c));
            c->fd      = new_fd;
            c->rx_need = 1;                     /* handshake: byte-at-a-time */
            c->phase   = RAY_IPC_PHASE_HANDSHAKE;
            struct epoll_event cev = { .events = EPOLLIN, .data.fd = new_fd };
            epoll_ctl(srv->poll_fd, EPOLL_CTL_ADD, new_fd, &cev);
        } else {
            bool found = false;
            for (uint32_t j = 0; j < srv->n_conns; j++) {
                if (srv->conns[j].fd == fd) {
                    conn_on_readable(srv, &srv->conns[j]);
                    found = true;
                    break;
                }
            }
            if (!found) ready++;
        }
    }

#elif defined(__APPLE__)
    struct kevent events[RAY_IPC_MAX_EVENTS];
    struct timespec ts;
    struct timespec* tsp = NULL;
    if (timeout_ms >= 0) {
        ts.tv_sec  = timeout_ms / 1000;
        ts.tv_nsec = (timeout_ms % 1000) * 1000000L;
        tsp = &ts;
    }
    int nfds = kevent(srv->poll_fd, NULL, 0, events, RAY_IPC_MAX_EVENTS, tsp);
    if (nfds < 0) return (errno == EINTR) ? 0 : -1;

    for (int i = 0; i < nfds; i++) {
        int fd = (int)events[i].ident;

        if (fd == srv->listen_fd) {
            ray_sock_t new_fd = ray_sock_accept(srv->listen_fd);
            if (new_fd == RAY_INVALID_SOCK) continue;
            ray_sock_set_nonblocking(new_fd);
            if (srv->n_conns >= RAY_IPC_MAX_CONNS) {
                ray_sock_close(new_fd);
                continue;
            }
            ray_ipc_conn_t* c = &srv->conns[srv->n_conns++];
            memset(c, 0, sizeof(*c));
            c->fd      = new_fd;
            c->rx_need = 1;                     /* handshake: byte-at-a-time */
            c->phase   = RAY_IPC_PHASE_HANDSHAKE;
            struct kevent kev;
            EV_SET(&kev, new_fd, EVFILT_READ, EV_ADD, 0, 0, NULL);
            kevent(srv->poll_fd, &kev, 1, NULL, 0, NULL);
        } else {
            bool found = false;
            for (uint32_t j = 0; j < srv->n_conns; j++) {
                if (srv->conns[j].fd == fd) {
                    conn_on_readable(srv, &srv->conns[j]);
                    found = true;
                    break;
                }
            }
            if (!found) ready++;
        }
    }

#else  /* Windows: select-based fallback */
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(srv->listen_fd, &rfds);
    ray_sock_t maxfd = srv->listen_fd;
    for (uint32_t i = 0; i < srv->n_conns; i++) {
        FD_SET(srv->conns[i].fd, &rfds);
        if (srv->conns[i].fd > maxfd) maxfd = srv->conns[i].fd;
    }

    struct timeval tv;
    struct timeval* tvp = NULL;
    if (timeout_ms >= 0) {
        tv.tv_sec  = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        tvp = &tv;
    }

    int nfds = select((int)(maxfd + 1), &rfds, NULL, NULL, tvp);
    if (nfds < 0) return (errno == EINTR) ? 0 : -1;

    if (FD_ISSET(srv->listen_fd, &rfds)) {
        ray_sock_t new_fd = ray_sock_accept(srv->listen_fd);
        if (new_fd != RAY_INVALID_SOCK) {
            ray_sock_set_nonblocking(new_fd);
            if (srv->n_conns >= RAY_IPC_MAX_CONNS) {
                ray_sock_close(new_fd);
            } else {
                ray_ipc_conn_t* c = &srv->conns[srv->n_conns++];
                memset(c, 0, sizeof(*c));
                c->fd      = new_fd;
                c->rx_need = 1;                 /* handshake: byte-at-a-time */
                c->phase   = RAY_IPC_PHASE_HANDSHAKE;
            }
        }
    }

    for (uint32_t i = srv->n_conns; i > 0; ) {
        --i;
        if (srv->conns[i].fd != RAY_INVALID_SOCK && FD_ISSET(srv->conns[i].fd, &rfds))
            conn_on_readable(srv, &srv->conns[i]);
    }
#endif

    return ready;
}

/* ===== Connection-handle API =====
 *
 * One handle namespace: a handle is the poll selector id of an IPC
 * connection — inbound (accepted by a listener) or outbound (opened by
 * ray_ipc_connect).  Every entry point below resolves the handle in the
 * "active" poll (the poll dispatching the current hook/eval, else the
 * runtime's main poll), so server-side code can write to the very
 * handles its hooks receive — server-initiated push. */

/* Resolve `handle` to a handshake-complete IPC connection selector in
 * the active poll.  Rejects anything else living in the selector table
 * (listeners, the REPL's stdin, conns still mid-handshake) so a stray
 * integer can never write to a non-IPC fd. */
static ray_selector_t* conn_resolve(ray_poll_t** poll_out, int64_t handle)
{
    ray_poll_t* poll = ipc_active_poll();
    if (!poll) return NULL;
    ray_selector_t* sel = ray_poll_get(poll, handle);
    if (!sel || sel->type != RAY_SEL_SOCKET || !sel->data) return NULL;
    if (sel->rx.read_fn != ipc_read_header &&
        sel->rx.read_fn != ipc_read_payload &&
        sel->rx.read_fn != ipc_read_ws) return NULL;   /* WS handles resolve too */
    if (poll_out) *poll_out = poll;
    return sel;
}

/* q-layer support: map a connection handle (poll selector id) to its
 * underlying OS socket fd (kdb presents the handle AS the fd), and back.
 * ray_ipc_fd_of_handle resolves through conn_resolve so only a live,
 * handshake-complete IPC connection yields a fd; ray_ipc_handle_of_fd walks
 * the active poll's selector table for the IPC connection whose fd matches,
 * applying the same read_fn filter conn_resolve uses so a listener/stdin fd
 * can never be selected.  Both return -1 on no match.  These do NOT alter
 * ray_ipc_connect's return value — rayfall still sees the selector id. */
int64_t ray_ipc_fd_of_handle(int64_t handle)
{
    ray_selector_t* sel = conn_resolve(NULL, handle);
    return sel ? sel->fd : -1;
}

int64_t ray_ipc_handle_of_fd(int64_t fd)
{
    ray_poll_t* poll = ipc_active_poll();
    if (!poll || fd < 0) return -1;
    for (uint32_t i = 0; i < poll->n_sels; i++) {
        ray_selector_t* sel = poll->sels[i];
        if (sel && sel->fd == fd && sel->type == RAY_SEL_SOCKET && sel->data &&
            (sel->rx.read_fn == ipc_read_header ||
             sel->rx.read_fn == ipc_read_payload ||
             sel->rx.read_fn == ipc_read_ws))
            return sel->id;
    }
    return -1;
}

/* Enumerate live handshake-complete IPC connections in the active poll —
 * the SAME read_fn filter as conn_resolve, so exactly the handles the send
 * paths accept are the ones the q connection collector lists. */
int64_t ray_ipc_conn_list(ray_ipc_conn_info_t* out, int64_t cap)
{
    ray_poll_t* poll = ipc_active_poll();
    if (!poll) return 0;
    int64_t n = 0;
    for (uint32_t i = 0; i < poll->n_sels; i++) {
        ray_selector_t* sel = poll->sels[i];
        if (!sel || sel->type != RAY_SEL_SOCKET || !sel->data) continue;
        if (sel->rx.read_fn != ipc_read_header &&
            sel->rx.read_fn != ipc_read_payload &&
            sel->rx.read_fn != ipc_read_ws) continue;
        ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)sel->data;
        if (out && n < cap) {
            out[n].fd        = sel->fd;
            out[n].inbound   = cd->listener_id != -1;
            out[n].ws        = sel->rx.read_fn == ipc_read_ws;
            out[n].zip       = out[n].ws ? q_ws_conn_deflate((q_ws_conn_t*)cd->ws) : conn_zip_ok(cd);
            out[n].open_ns   = cd->open_ns;
            out[n].user_sym  = conn_user_sym(cd);
            out[n].peer_addr = cd->peer_addr;
            out[n].is_unix   = cd->peer_unix != 0;
            out[n].queued_msgs  = sel->tx.msgs;
            out[n].queued_bytes = sel->tx.bytes;
        }
        n++;
    }
    return n;
}

bool ray_ipc_conn_identity(int64_t handle, ray_ipc_conn_ident_t* out)
{
    ray_poll_t* poll = ipc_active_poll();
    ray_selector_t* sel = poll ? ray_poll_get(poll, handle) : NULL;
    if (!sel || sel->type != RAY_SEL_SOCKET || !sel->data) return false;
    ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)sel->data;
    /* conn_list's filter + the handshake phase (the `.z.u`-inside-`.z.pw` case) + an HTTP request `.z.ac` accepted */
    if (sel->rx.read_fn != ipc_read_handshake &&
        sel->rx.read_fn != ipc_read_header &&
        sel->rx.read_fn != ipc_read_payload &&
        sel->rx.read_fn != ipc_read_ws &&
        !(sel->rx.read_fn == ipc_read_http && cd->user_ok)) return false;
    out->user_sym  = conn_user_sym(cd);
    out->peer_addr = cd->peer_addr;
    out->is_unix   = cd->peer_unix != 0;
    out->inbound   = cd->listener_id != -1;
    return true;
}

bool ray_ipc_set_user(int64_t handle, const char* user, size_t n)
{
    ray_poll_t* poll = ipc_active_poll();
    ray_selector_t* sel = poll ? ray_poll_get(poll, handle) : NULL;
    if (!sel || sel->type != RAY_SEL_SOCKET || !sel->data || sel->rx.read_fn != ipc_read_http) return false;
    ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)sel->data;
    cd->user_sym = ray_sym_intern_runtime(user, n);
    cd->user_ok  = 1;
    return true;
}

/* Drain whatever is available on one connection's socket through its rx
 * state machine WITHOUT blocking: fill the requested rx buffer, invoke
 * read_fn for each completed phase, repeat until the socket is dry.
 * Mirrors the per-event rx loop in the poll backends; used by sync
 * sends to wait for their RESP while still dispatching any interleaved
 * frames (pushed ASYNCs, nested SYNC requests).  Returns 0 when the
 * socket has no more data right now, -1 if the selector was
 * deregistered (peer closed or protocol error). */
static int conn_pump(ray_poll_t* poll, int64_t id)
{
    for (;;) {
        ray_selector_t* sel = ray_poll_get(poll, id);
        if (!sel) return -1;
        if (!sel->rx.buf || !sel->rx.recv_fn || !sel->rx.read_fn) return 0;
        while (sel->rx.buf->offset < sel->rx.buf->size) {
            int64_t nr = sel->rx.recv_fn(sel->fd,
                                         sel->rx.buf->data + sel->rx.buf->offset,
                                         sel->rx.buf->size - sel->rx.buf->offset);
            if (nr <= 0) {
                if (nr < 0 && errno == EINTR) continue;
                if (nr < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
                    return 0;  /* drained — caller decides whether to wait */
                ray_poll_deregister(poll, id);  /* error or peer closed */
                return -1;
            }
            sel->rx.buf->offset += nr;
        }
        /* Phase buffer complete — advance the state machine.  read_fn
         * may deregister the selector or re-arm it for the next phase;
         * the loop re-validates from scratch either way. */
        sel->rx.read_fn(poll, sel);
        /* Surface a deposited RESP to the waiter driving this pump before
         * draining more — an EOF right behind the response would deregister
         * the conn and free the deposit ('io masking a delivered answer). */
        sel = ray_poll_get(poll, id);
        if (sel && sel->data &&
            ((ray_ipc_conn_data_t*)sel->data)->sync_ready)
            return 0;
    }
}

int64_t ray_ipc_conn_stamp(int64_t fd, bool drain)
{
    int64_t id = ray_ipc_handle_of_fd(fd);
    ray_poll_t* poll;
    ray_selector_t* sel = id < 0 ? NULL : conn_resolve(&poll, id);
    if (!sel) return -1;
    ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)sel->data;
    /* a pending EOF is the peer already gone: reading it closes the conn
     * (and fires `.z.pc`) before the caller trusts the handle */
    if (drain && !cd->sync_waiting && conn_pump(poll, id) < 0) return -1;
    sel = ray_poll_get(poll, id);
    return sel && sel->data == (void*)cd ? cd->open_ns : -1;
}

static int64_t ipc_connect(const char* host, uint16_t port, const char* user, const char* password,
                           int timeout_ms, ray_ipc_upgrade_fn up, void* ctx)
{
    /* The connection lives in the active poll's selector table — its
     * selector id IS the handle.  No poll, no handle namespace: refuse
     * up front rather than hand out an integer nothing can resolve. */
    if (!ipc_active_poll()) return -1;

    ray_sock_t fd = ray_sock_connect(host, port, timeout_ms);
    if (fd == RAY_INVALID_SOCK) return errno == ETIMEDOUT ? -5 : errno == ENXIO ? -6 : -1;
    if (up && up(fd, host, ctx) != 0) { ray_sock_close(fd); return -8; }
    return ray_ipc_adopt_client(fd, user, password);
}

int64_t ray_ipc_connect(const char* host, uint16_t port, const char* user, const char* password, int timeout_ms)
{
    return ipc_connect(host, port, user, password, timeout_ms, NULL, NULL);
}

int64_t ray_ipc_connect_desc(const char* s, size_t n, int timeout_ms)
{
    return ray_ipc_connect_desc_over(s, n, timeout_ms, NULL, NULL);
}

int64_t ray_ipc_connect_desc_over(const char* s, size_t n, int timeout_ms, ray_ipc_upgrade_fn up, void* ctx)
{
    const char* f[4] = {0};
    size_t fl[4] = {0};
    int nf = 0;
    for (size_t i = 0, st = 0; i <= n && nf < 4; i++)
        if (i == n || s[i] == ':') { f[nf] = s + st; fl[nf++] = i - st; st = i + 1; }
    char host[256], user[128], pass[128];
    int64_t port;
    if (nf < 2 || fl[0] >= sizeof host || (nf > 2 && fl[2] >= sizeof user) || (nf > 3 && fl[3] >= sizeof pass) ||
        !fl[1] || ray_parse_i64(f[1], fl[1], &port) != fl[1] || port <= 0 || port > 65535)
        return -7;
    memcpy(host, f[0], fl[0]); host[fl[0]] = '\0';
    if (nf > 2) { memcpy(user, f[2], fl[2]); user[fl[2]] = '\0'; }
    if (nf > 3) { memcpy(pass, f[3], fl[3]); pass[fl[3]] = '\0'; }
    return ipc_connect(host, (uint16_t)port, nf > 2 ? user : NULL, nf > 3 ? pass : NULL, timeout_ms, up, ctx);
}

int64_t ray_ipc_adopt_client(ray_sock_t fd, const char* user, const char* password)
{
    ray_poll_t* poll = ipc_active_poll();
    if (!poll) { ray_sock_close(fd); return -1; }

    /* kdb handshake: "user:password" + capability byte + NUL; a lone user goes colon-less; no user is the OS login */
    if (!user) user = q_dotz_os_user();
    char cred[300];
    int n = snprintf(cred, sizeof(cred) - 2, "%s%s%s", user, password ? ":" : "", password ? password : "");
    if (n < 0 || n >= (int)sizeof(cred) - 2) { ray_sock_close(fd); return -1; }
    cred[n++] = KDB_CAPABILITY;
    cred[n++] = 0x00;
    if (ray_sock_send(fd, cred, (size_t)n) < 0) {
        ray_sock_close(fd);
        return -1;
    }

    /* Accept = one common-capability byte; reject = the server closes
     * the connection without sending anything (kdb behaviour). */
    uint8_t common;
    int64_t got = ray_sock_io_active(fd) || ray_sock_wait_recv(fd) > 0 ? ray_sock_recv(fd, &common, 1) : -1;
    if (got != 1) {
        /* the handshake SO_RCVTIMEO expiring is a silent server, not a rejection; an overlay that fails rather than
         * closes is the transport refusing (a TLS 1.3 server judges the client certificate only after the handshake) */
        bool timed_out = got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == ETIMEDOUT);
        bool refused   = got < 0 && errno == EIO && ray_sock_io_active(fd);
        bool stopped   = got < 0 && errno == EINTR;
        ray_sock_close(fd);
        return timed_out ? -5 : refused ? -8 : stopped ? -1 : -3;
    }
    /* A compliant kdb server replies with the NEGOTIATED capability =
     * min(client, server), so it can never exceed what we offered.  A byte
     * above KDB_CAPABILITY means the peer is not speaking our protocol (or a
     * non-kdb service that accepted the TCP connection): refuse rather than
     * register a live handle that would hang on the first request.  We still
     * do not otherwise ACT on the level (no >2GB frames / no compression yet
     * — Phase F), so any value in [0, KDB_CAPABILITY] is accepted. */
    if (common > KDB_CAPABILITY) {
        ray_sock_close(fd);
        errno = EPROTO;
        return -1;
    }

#ifdef RAY_OS_WINDOWS
    { DWORD z = 0;
      setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const char*)&z, sizeof(z));
      setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, (const char*)&z, sizeof(z)); }
#else
    { struct timeval z = {0, 0};
      setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &z, sizeof(z));
      setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &z, sizeof(z)); }
#endif

    /* Handshake + auth done (blocking socket).  Hand the fd over to the
     * poll: nonblocking, parked on a header read, same read pump as an
     * inbound connection — which is exactly what makes pushed frames
     * from the server dispatchable on this side. */
    ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)ray_sys_alloc(
                                    sizeof(ray_ipc_conn_data_t));
    if (!cd) { ray_sock_close(fd); return -1; }
    memset(cd, 0, sizeof(*cd));
    cd->phase       = RAY_IPC_PHASE_HEADER;
    cd->listener_id = -1;               /* outbound: no `.z.po`; `.z.pc` still fires */
    cd->open_ns     = q_dotz_now_ns(0);
    cd->restricted  = poll->restricted; /* -u narrows pushed evals too */
    cd->blocked     = poll->blocked;
    cd->peer_zip    = (common >= 1);    /* negotiated compression eligibility */
    cd->local       = ray_sock_is_local(fd);   /* emit-zip gate */
    cd->user_sym    = -1;
    conn_stamp_peer(cd, fd);

    ray_sock_set_nonblocking(fd);

    ray_poll_reg_t reg = {0};
    reg.fd       = (int64_t)fd;
    reg.type     = RAY_SEL_SOCKET;
    reg.recv_fn  = ipc_recv_fn;
    reg.send_fn  = ipc_send_fn;
    reg.read_fn  = ipc_read_header;
    reg.close_fn = ipc_on_close;
    reg.data     = cd;

    int64_t id = ray_poll_register(poll, &reg);
    if (id < 0) {
        ray_sock_close(fd);
        ray_sys_free(cd);
        return -1;
    }
    ray_selector_t* ns = ray_poll_get(poll, id);
    if (ns) ray_poll_rx_request(poll, ns, KDB_HDR_LEN);

    return id;
}

/* Register an already-open, handshake-complete outbound WebSocket socket as a
 * poll WS handle: phase RAY_IPC_PHASE_WS, ipc_read_ws pump, cd->ws = ws_conn,
 * listener_id = -1 (a client connection — no `.z.wo`, matching kb/websockets.md;
 * `.z.wc` still fires via ipc_on_close's WS arm).  Mirrors ray_ipc_connect's
 * poll-register tail.  Ownership: on a -1 return the CALLER frees ws_conn and
 * closes fd; on success (>= 0) the connection owns both (freed by ipc_on_close
 * when the handle is deregistered/closed). */
int64_t ray_ws_client_register(ray_sock_t fd, void* ws_conn)
{
    ray_poll_t* poll = ipc_active_poll();
    if (!poll) return -1;

    ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)ray_sys_alloc(
                                    sizeof(ray_ipc_conn_data_t));
    if (!cd) return -1;
    memset(cd, 0, sizeof(*cd));
    cd->phase       = RAY_IPC_PHASE_WS;
    cd->listener_id = -1;               /* outbound client — no `.z.wo` */
    cd->open_ns     = q_dotz_now_ns(0);
    cd->restricted  = poll->restricted;
    cd->blocked     = poll->blocked;
    cd->local       = ray_sock_is_local(fd);
    cd->ws          = ws_conn;
    cd->user_sym    = -1;
    conn_stamp_peer(cd, fd);

    ray_sock_set_nonblocking(fd);

    ray_poll_reg_t reg = {0};
    reg.fd       = (int64_t)fd;
    reg.type     = RAY_SEL_SOCKET;
    reg.recv_fn  = ipc_recv_fn;
    reg.send_fn  = ipc_send_fn;
    reg.read_fn  = ipc_read_ws;
    reg.close_fn = ipc_on_close;
    reg.data     = cd;

    int64_t id = ray_poll_register(poll, &reg);
    if (id < 0) { ray_sys_free(cd); return -1; }   /* caller frees ws_conn + fd */
    ray_selector_t* ns = ray_poll_get(poll, id);
    if (ns) ray_poll_rx_request(poll, ns, q_ws_want((q_ws_conn_t*)ws_conn));
    return id;
}

int64_t ray_ipc_serve_link(ray_sock_t fd)
{
    ray_poll_t* poll = ipc_active_poll();
    if (!poll) return -1;

    ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)ray_sys_alloc(
                                    sizeof(ray_ipc_conn_data_t));
    if (!cd) return -1;
    memset(cd, 0, sizeof(*cd));
    cd->phase       = RAY_IPC_PHASE_HANDSHAKE;
    cd->listener_id = IPC_LINK;
    cd->open_ns     = q_dotz_now_ns(0);
    cd->local       = true;
    cd->restricted  = poll->restricted;
    cd->blocked     = poll->blocked;
    cd->user_sym    = -1;
    conn_stamp_peer(cd, fd);

    ray_sock_set_nonblocking(fd);

    ray_poll_reg_t reg = {0};
    reg.fd       = (int64_t)fd;
    reg.type     = RAY_SEL_SOCKET;
    reg.recv_fn  = ipc_recv_fn;
    reg.send_fn  = ipc_send_fn;
    reg.read_fn  = ipc_read_handshake;
    reg.close_fn = ipc_on_link_close;
    reg.data     = cd;

    int64_t id = ray_poll_register(poll, &reg);
    if (id < 0) { ray_sys_free(cd); return -1; }
    ray_selector_t* ns = ray_poll_get(poll, id);
    if (ns) ray_poll_rx_request(poll, ns, 1);
    return id;
}

static void ipc_close(int64_t handle, bool local)
{
    ray_poll_t* poll;
    ray_selector_t* sel = conn_resolve(&poll, handle);
    if (!sel) return;
    /* Deregister fires ipc_on_close: socket closed, conn data freed,
     * and `.z.pc` unless the close is local — so a server can kick a
     * client through the same handle its hooks were given. */
    ((ray_ipc_conn_data_t*)sel->data)->local_close = local;
    ray_poll_deregister(poll, sel->id);
}

void ray_ipc_close(int64_t handle)       { ipc_close(handle, false); }
void ray_ipc_close_local(int64_t handle) { ipc_close(handle, true); }

/* Writes this conn's queue and pumps it until its waiter's frame is deposited:
 * the RESP, or with `async` the next ASYNC frame. */
static ray_t* sync_wait(ray_poll_t* poll, ray_selector_t* sel, bool async)
{
    ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)sel->data;
    cd->sync_waiting = true;
    cd->sync_async   = async;
    cd->sync_ready   = false;
    cd->sync_badmsg  = false;
    cd->sync_resp    = NULL;
    int64_t id = sel->id;

    for (;;) {
        /* Process anything already buffered/readable first, then block
         * for more.  The pump can deregister the selector (peer died) —
         * conn data is freed with it, so re-resolve every iteration.
         * The data-pointer compare also guards against this id being
         * reused by a NEW connection opened inside a dispatched eval:
         * that conn's state must not be mistaken for ours. */
        if (sel->tx.head && ray_poll_tx_drain(poll, sel) < 0)
            return ray_error("io", "connection closed");
        /* a waiter's frame deposited while this handle's queue is still going out is kept until the queue is
         * empty, and nothing more is read meanwhile: the wait writes h's queue whole
         * (kdbx/how_to/io_and_communication/async.md § The main event loop) */
        int rc = cd->sync_ready ? 0 : conn_pump(poll, id);
        sel = ray_poll_get(poll, id);
        if (!sel || sel->data != (void*)cd)
            return ray_error("io", "connection closed");
        if (cd->sync_ready && !sel->tx.head) {
            ray_t* result = cd->sync_resp;
            bool   badmsg = cd->sync_badmsg;
            cd->sync_resp    = NULL;
            cd->sync_ready   = false;
            cd->sync_badmsg  = false;
            cd->sync_waiting = false;
            cd->sync_async   = false;
            if (badmsg)                      /* local decode failure: close +
                                              * .z.pc (2), then signal (3) */
                ray_poll_deregister(poll, id);
            if (!result)
                return ray_error("io", "ipc bad response");
            return result;
        }
        if (rc < 0) {
            /* Deregistered but selector still resolves?  Can't happen —
             * defensive: treat as closed. */
            return ray_error("io", "connection closed");
        }
        /* a SIGINT stops the wait ('stop, as for any running statement); a sync answer still owed is dropped
         * when it comes, so the handle's next round trip reads its own — `h[]` is owed nothing */
        int w = cd->sync_ready ? ray_sock_wait_writable((ray_sock_t)sel->fd, 100)
                               : ray_sock_wait_io((ray_sock_t)sel->fd, sel->tx.head && !sel->tx.want_read, 100);
        if (w < 0 || (w == 0 && ray_interrupted())) {
            if (w == 0 && !cd->sync_async && !cd->sync_ready) cd->sync_owed++;
            cd->sync_waiting = false;
            cd->sync_async   = false;
            sync_drop_resp(cd);
            return w < 0 ? ray_error("io", "ipc recv failed") : ray_error("stop", "interrupted");
        }
    }
}

/* Sync round-trip on any connection handle.  Queues a SYNC frame behind
 * what the handle already holds, writes the queue out, then
 * pumps this connection's rx machinery until the matching RESP frame is
 * deposited — dispatching (not swallowing) any frames that arrive in
 * between: a pushed ASYNC gets evaluated, a nested SYNC request from
 * the peer gets evaluated and answered.  Full-duplex, either side of
 * the wire. */
static ray_t* sync_send(int64_t handle, ray_t* msg)
{
    bool owned = false;
    if (ray_is_lazy(msg)) {
        ray_retain(msg);
        msg = ray_lazy_materialize(msg); /* consumes the retain */
        if (RAY_IS_ERR(msg)) return msg;
        owned = true;
    }

    ray_poll_t* poll;
    ray_selector_t* sel = conn_resolve(&poll, handle);
    if (!sel) {
        if (owned) ray_release(msg);
        return ray_error("io", "connection closed");
    }
    ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)sel->data;
    if (cd->phase == RAY_IPC_PHASE_WS) {
        /* WS messaging is async-only (ref/dotz.md §.z.ws: sync is 'nyi) */
        if (owned) ray_release(msg);
        return ray_error("nyi", "sync send on a websocket handle");
    }
    if (cd->sync_waiting) {
        /* A sync or `h[]` wait is already pumping this conn further down
         * the stack (hook → nested send on the SAME handle).  The pump
         * holds one waiter's slot — refuse the inner one. */
        if (owned) ray_release(msg);
        return ray_error("io", "nested sync send on busy handle");
    }

    if (conn_queue_msg(sel, msg, RAY_IPC_MSG_SYNC, conn_zip_ok(cd)) < 0) {
        if (owned) ray_release(msg);
        return ray_error("io", "ipc send failed");
    }
    if (owned) ray_release(msg);

    return sync_wait(poll, sel, false);
}

/* `h[]` (basics/ipc.md:294-300): sends nothing of its own, and waits on the same pump
 * as sync_send for the next ASYNC frame from this peer, which it answers
 * instead of evaluating.  A SYNC request arriving meanwhile is served. */
ray_t* ray_ipc_recv_async(int64_t handle)
{
    ray_poll_t* poll;
    ray_selector_t* sel = conn_resolve(&poll, handle);
    if (!sel) return ray_error("io", "connection closed");
    ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)sel->data;
    if (cd->phase == RAY_IPC_PHASE_WS)
        return ray_error("nyi", "blocking receive on a websocket handle");
    if (cd->sync_waiting)
        return ray_error("io", "nested receive on busy handle");
    return sync_wait(poll, sel, true);
}

ray_t* ray_ipc_send(int64_t handle, ray_t* msg)
{
    return sync_send(handle, msg);
}

ray_t* ray_ipc_flush(int64_t handle)
{
    ray_poll_t* poll;
    if (!conn_resolve(&poll, handle)) return ray_error("io", "connection closed");
    for (;;) {
        ray_selector_t* sel = ray_poll_get(poll, handle);
        int rc = sel ? ray_poll_tx_drain(poll, sel) : -1;
        if (rc < 0) return ray_error("io", "connection closed");
        if (rc == 0) return RAY_NULL_OBJ;
        int w = sel->tx.want_read ? ray_sock_wait_readable((ray_sock_t)sel->fd, 100)
                                  : ray_sock_wait_writable((ray_sock_t)sel->fd, 100);
        if (w < 0) return ray_error("io", "ipc send failed");
        if (w == 0 && ray_interrupted()) return ray_error("stop", "interrupted");
    }
}

void ray_ipc_drain_all(void)
{
    ray_poll_t* poll = ipc_active_poll();
    for (uint32_t i = 0; poll && i < poll->n_sels; i++)
        if (poll->sels[i] && poll->sels[i]->tx.head) ray_poll_tx_write(poll->sels[i]);
}

int ray_ipc_queue_raw(ray_sock_t fd, ray_t* frame)
{
    int64_t id = ray_ipc_handle_of_fd((int64_t)fd);
    ray_selector_t* sel = id < 0 ? NULL : conn_resolve(NULL, id);
    return sel ? ray_poll_tx_push(sel, frame) : 1;
}

ray_err_t ray_ipc_send_async(int64_t handle, ray_t* msg)
{
    bool owned = false;
    if (ray_is_lazy(msg)) {
        ray_retain(msg);
        msg = ray_lazy_materialize(msg); /* consumes the retain */
        if (RAY_IS_ERR(msg)) {
            ray_err_t code = ray_err_from_obj(msg);
            ray_error_free(msg);
            return code;
        }
        owned = true;
    }
    ray_selector_t* sel = conn_resolve(NULL, handle);
    /* A WS-marked handle FRAMES the payload (text/binary, q_ws.c) instead of queueing
     * kdb-IPC bytes — the `neg[h] msg` reply path (ref/dotz.md §.z.ws). */
    ray_err_t rc;
    if (sel && ((ray_ipc_conn_data_t*)sel->data)->phase == RAY_IPC_PHASE_WS)
        rc = q_ws_send((q_ws_conn_t*)((ray_ipc_conn_data_t*)sel->data)->ws, (ray_sock_t)sel->fd, msg);
    else
        rc = (!sel || conn_queue_msg(sel, msg, RAY_IPC_MSG_ASYNC,
                                     conn_zip_ok((ray_ipc_conn_data_t*)sel->data)) < 0)
             ? RAY_ERR_IO : RAY_OK;
    if (owned) ray_release(msg);
    return rc;
}

/* `-25!(handles;msg)` (kdbx/ref/internal.md:284-286).  Every handle is checked, and the kdb frame serialized,
 * BEFORE anything is queued, which is what makes "no messages will have been sent" on failure true.  The kdb
 * handles share that one frame (and one compressed copy of it); a WS handle gets its own framing (q_ws.c).
 * RAY_ERR_TYPE for a bad handle or a message a WS handle cannot carry (RAY_ERR_UTF8 for text that is not UTF-8), the
 * serializer's own code for a value with
 * no wire form, RAY_ERR_OOM when a queue node cannot be allocated. */
ray_err_t ray_ipc_send_async_many(const int64_t* handles, int64_t n, ray_t* msg)
{
    bool owned = false;
    if (ray_is_lazy(msg)) {
        ray_retain(msg);
        msg = ray_lazy_materialize(msg); /* consumes the retain */
        if (RAY_IS_ERR(msg)) {
            ray_err_t code = ray_err_from_obj(msg);
            ray_error_free(msg);
            return code;
        }
        owned = true;
    }
    ray_err_t rc = RAY_OK;
    bool kdb = false;
    for (int64_t i = 0; i < n && rc == RAY_OK; i++) {
        ray_selector_t* sel = conn_resolve(NULL, handles[i]);
        bool ws = sel && ((ray_ipc_conn_data_t*)sel->data)->phase == RAY_IPC_PHASE_WS;
        rc = !sel ? RAY_ERR_TYPE : ws ? q_ws_check(msg) : RAY_OK;
        kdb |= !ws;
    }
    ray_t* frame = (rc == RAY_OK && kdb) ? q_wire_serialize(msg, RAY_IPC_MSG_ASYNC) : NULL;
    if (rc == RAY_OK && kdb && !frame) rc = RAY_ERR_OOM;
    if (frame && RAY_IS_ERR(frame)) {
        rc = ray_err_from_obj(frame);
        ray_error_free(frame);
        frame = NULL;
    }
    ray_t* zipped = NULL;
    for (int64_t i = 0; i < n && rc == RAY_OK; i++) {
        ray_selector_t* sel = conn_resolve(NULL, handles[i]);
        ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)sel->data;
        if (cd->phase == RAY_IPC_PHASE_WS) {
            rc = q_ws_send((q_ws_conn_t*)cd->ws, (ray_sock_t)sel->fd, msg);
            continue;
        }
        if (conn_zip_ok(cd) && !zipped) { ray_retain(frame); zipped = frame_apply_zip(frame, true); }
        if (ray_poll_tx_push(sel, conn_zip_ok(cd) ? zipped : frame) < 0) rc = RAY_ERR_OOM;
    }
    if (zipped) ray_release(zipped);
    if (frame) ray_release(frame);
    if (owned) ray_release(msg);
    return rc;
}

/* `-30!(::)` (basics/internal.md): the SYNC request executing on the current
 * connection completes without a reply.  RAY_ERR_DOMAIN when the executing
 * frame is not one (an async message, a timer, the console) — the probe TorQ
 * gateway.q:466 relies on — or when an earlier request's reply is still owed
 * on this connection (a pipelining peer; kdb clients block, so the doc's model
 * is one outstanding sync per connection).  Deferring twice is a no-op. */
ray_err_t ray_ipc_defer_response(void)
{
    int64_t h = ipc_ctx_handle();
    ray_poll_t* poll = ipc_active_poll();
    ray_selector_t* sel = (h >= 0 && poll) ? ray_poll_get(poll, h) : NULL;
    if (!sel || sel->type != RAY_SEL_SOCKET || !sel->data) return RAY_ERR_DOMAIN;
    ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)sel->data;
    int64_t seq = cd->cur_sync_seq;
    if (!seq) return RAY_ERR_DOMAIN;
    if (cd->defer_seq == seq) return RAY_OK;
    if (cd->defer_seq && !cd->defer_replied) return RAY_ERR_DOMAIN;
    cd->defer_seq     = seq;
    cd->defer_replied = false;
    return RAY_OK;
}

/* `-30!(handle;0b;msg)` / `-30!(handle;1b;err)`: the RESP frame the deferred
 * request is still owed, sent by handle.  `msg` may be an error object — it
 * crosses the wire as -128h exactly as an erroring `.z.pg` return does.
 * RAY_ERR_DOMAIN for a handle that is not a live connection, RAY_ERR_RANGE for
 * one not expecting a response. */
ray_err_t ray_ipc_send_deferred(int64_t handle, ray_t* msg)
{
    ray_poll_t* poll;
    ray_selector_t* sel = conn_resolve(&poll, handle);
    if (!sel) return RAY_ERR_DOMAIN;
    ray_ipc_conn_data_t* cd = (ray_ipc_conn_data_t*)sel->data;
    if (cd->phase == RAY_IPC_PHASE_WS || !cd->defer_seq || cd->defer_replied)
        return RAY_ERR_RANGE;
    bool owned = false;
    if (ray_is_lazy(msg)) {
        ray_retain(msg);
        msg = ray_lazy_materialize(msg); /* consumes the retain */
        if (RAY_IS_ERR(msg)) {
            ray_err_t code = ray_err_from_obj(msg);
            ray_error_free(msg);
            return code;
        }
        owned = true;
    }
    cd->defer_replied = true;   /* the frame clears defer_seq at its end; a stale one yields to the next defer */
    queue_response(poll, sel, msg, conn_zip_ok(cd));
    if (owned) ray_release(msg);
    return RAY_OK;
}

/* Remote-REPL sync send.  The kdb wire has no output-capture flag — the
 * server prints `show`/display output on ITS console, exactly like kdb.
 * The [captured_str, result] response SHAPE is preserved for repl.c's
 * remote loop, with captured always "" now. */
ray_t* ray_ipc_send_verbose(int64_t handle, ray_t* msg)
{
    ray_t* r = sync_send(handle, msg);
    if (r && RAY_IS_ERR(r)) return r;
    ray_t* cap = ray_str("", 0);
    if (!cap || RAY_IS_ERR(cap)) {
        if (cap) ray_release(cap);
        return r;
    }
    ray_t* out = ray_list_new(2);
    if (!out) { ray_release(cap); return r; }
    ray_list_append(out, cap);
    ray_release(cap);
    ray_list_append(out, r);
    if (r != RAY_NULL_OBJ) ray_release(r);
    return out;
}
