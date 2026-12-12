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

#ifndef RAY_IPC_H
#define RAY_IPC_H

#include <rayforce.h>
#include "core/poll.h"
#include "core/sock.h"
#include "store/serde.h"

/* ===== Compression =====
 *
 * WIRE-DEAD since Phase C: the kdb wire never compresses in either
 * direction (compression is deferred — Phase F; a compressed inbound
 * frame is refused).  Exported API, kept for out-of-tree readers of
 * Phase-B-era frames. */

#define RAY_IPC_COMPRESS_THRESHOLD 2000

size_t ray_ipc_compress(const uint8_t* src, size_t len,
                        uint8_t* dst, size_t dst_cap);
size_t ray_ipc_decompress(const uint8_t* src, size_t clen,
                          uint8_t* dst, size_t dst_len);

/* ===== Message types ===== */

#define RAY_IPC_MSG_ASYNC  0
#define RAY_IPC_MSG_SYNC   1
#define RAY_IPC_MSG_RESP   2

#define RAY_IPC_FLAG_COMPRESSED 0x01
#define RAY_IPC_FLAG_RESTRICTED 0x02
/* NB: both flags name bits of ray_ipc_header_t's flags byte, which no
 * live path writes or reads — the kdb socket wire (Phase C) has no
 * flags byte at all (its 8-byte header carries endian/msgtype/
 * compressed only), and the write-ahead journal that persisted the
 * 16-byte header as its frame envelope is gone. */
#define RAY_IPC_MAX_CONNS 256

/* ===== Connection hooks (.z.p*) ===== */

/* Current connection handle, readable from Rayfall via the `.ipc.handle`
 * builtin while a `.z.p*` hook is on the stack.  Set/restored by the
 * server around every hook invocation; defaults to -1 outside any hook.
 * Thread-local — IPC dispatch is single-threaded today, but the storage
 * class keeps the value scoped to the dispatch thread should that ever
 * change. */
int64_t ray_ipc_current_handle(void);

/* The SOCKET fd behind the current connection, whatever protocol phase it is
 * in (`.z.e` asks about the transport, not the IPC handle namespace, so this
 * deliberately skips the send-target filter ray_ipc_fd_of_handle applies).
 * -1 when no connection is on the stack. */
int64_t ray_ipc_current_fd(void);

/* ===== Poll-based IPC (new API) ===== */

/* Register IPC listener on poll. Returns selector id or -1. */
int64_t ray_ipc_listen(ray_poll_t* poll, uint16_t port);
/* The same on one IPv4 address (network order, ray_sock_resolve4), SO_REUSEPORT on request. */
int64_t ray_ipc_listen_at(ray_poll_t* poll, uint32_t ip, uint16_t port, bool reuseport);

/* The kdb `-u`/`-U` password file (user:password per line; plain or md5/sha1 hex).  Process-wide.  0, or -1 + errno. */
int ray_ipc_auth_file_load(const char* path);
bool ray_ipc_auth_file_loaded(void);

/* ===== Legacy server API (wraps poll internally for tests) ===== */

typedef struct ray_ipc_conn {
    ray_sock_t        fd;
    uint8_t*          rx_buf;
    size_t            rx_len;
    size_t            rx_need;
    uint8_t           phase;
    /* current kdb frame (8-byte header already parsed) */
    uint8_t           msgtype;
    uint8_t           swap;       /* frame is big-endian */
    uint8_t           zip;        /* frame is compressed */
    uint32_t          plen;       /* payload length (excl. header) */
    /* handshake creds accumulator ("user:pass" + cap byte, NUL-terminated
     * on the wire; stored without the NUL) */
    uint8_t           hs[512];
    uint16_t          hs_len;
} ray_ipc_conn_t;

typedef struct ray_ipc_server {
    ray_sock_t        listen_fd;
    int               poll_fd;
    ray_ipc_conn_t    conns[RAY_IPC_MAX_CONNS];
    uint32_t          n_conns;
    bool              running;
    char              auth_secret[256]; /* password from -u/-U */
    bool              restricted;       /* -u mode */
} ray_ipc_server_t;

ray_err_t ray_ipc_server_init(ray_ipc_server_t* srv, uint16_t port);
void      ray_ipc_server_destroy(ray_ipc_server_t* srv);
int       ray_ipc_poll(ray_ipc_server_t* srv, int timeout_ms);

/* ===== Connection-handle API =====
 *
 * One handle namespace: a handle is the poll selector id of an IPC
 * connection, inbound or outbound.  ray_ipc_connect registers the new
 * connection in the active poll (the poll dispatching the current
 * hook/eval, else the runtime's main poll) and returns its selector
 * id; send/close resolve handles the same way, so server-side hooks
 * can write back through the handles they receive.  Sync sends pump
 * the connection's rx machinery while waiting, dispatching any
 * interleaved async/sync frames from the peer. */

/* timeout_ms > 0 bounds the TCP connect and the handshake I/O; <= 0 uses
 * the default budget.  Returns the handle (>= 0) or a negative code:
 * -1 refused/error (errno says why), -3 auth rejected (kdb servers reject by
 * closing the connection without a capability byte), -5 connect or handshake
 * timed out, -6 the host does not resolve.
 * (The old -2 "auth required" and -4 "wire version mismatch" codes died
 * with the native protocol: the kdb handshake always carries creds and
 * has no version byte.) */
int64_t   ray_ipc_connect(const char* host, uint16_t port,
                           const char* user, const char* password,
                           int timeout_ms);
/* ray_ipc_connect on a "host:port[:user[:password]]" descriptor; -7 when it is malformed. */
int64_t   ray_ipc_connect_desc(const char* s, size_t n, int timeout_ms);
/* Runs on the connected socket before the kdb handshake (TLS lives above the base): 0 to go on, else -8 — also
 * the code when the overlay it attached fails, rather than closes, during the handshake. */
typedef int (*ray_ipc_upgrade_fn)(ray_sock_t fd, const char* host, void* ctx);
int64_t   ray_ipc_connect_desc_over(const char* s, size_t n, int timeout_ms, ray_ipc_upgrade_fn up, void* ctx);
void      ray_ipc_close(int64_t handle);
/* The same close, initiated by this side's q `hclose`: `.z.pc` does not fire. */
void      ray_ipc_close_local(int64_t handle);

/* Maps a connection (socket fd, open stamp) to the int its q hooks receive;
 * installed by the q runtime (NULL = the fd itself). */
typedef int64_t (*ray_ipc_hook_fd_fn)(int64_t fd, int64_t stamp);
void      ray_ipc_set_hook_fd_fn(ray_ipc_hook_fd_fn fn);

/* Told the socket fd of every IPC connection this process closes, after the socket is closed; installed by the q
 * runtime (NULL = nobody). */
typedef void (*ray_ipc_closed_fn)(int64_t fd);
void      ray_ipc_set_closed_fn(ray_ipc_closed_fn fn);

/* The kdb handshake as the CLIENT on a socket already connected (blocking, under the socket's own timeouts), then an
 * OUTBOUND connection in the active poll.  Consumes fd whatever happens; the handle, or ray_ipc_connect's -1 / -3 / -5. */
int64_t   ray_ipc_adopt_client(ray_sock_t fd, const char* user, const char* password);

/* Serve a connected socket as an INBOUND connection with no listener (a worker's link to the process that made it):
 * it starts at the kdb handshake, asks no credentials, and when it closes the active poll's run loop returns 0.
 * Returns the handle, or -1 (fd left open). */
int64_t   ray_ipc_serve_link(ray_sock_t fd);

/* Register an already-open, handshake-complete outbound WebSocket socket as a
 * poll WS handle (phase RAY_IPC_PHASE_WS, ipc_read_ws pump, cd->ws = ws_conn;
 * the HTTP Upgrade was done by the caller).  `ws_conn` is an opaque
 * q_ws_conn_t*.  Returns the selector id (>= 0) or -1; on -1 the caller frees
 * ws_conn + closes fd, on success the connection owns them (kb/websockets.md
 * client). */
int64_t   ray_ws_client_register(ray_sock_t fd, void* ws_conn);

/* Every outbound frame is QUEUED on its connection, one FIFO per handle, replies included (basics/ipc.md:196,216;
 * kdbx/how_to/io_and_communication/async.md § The main event loop).  An async send only queues: the run loop
 * writes each queue before it waits and on writable readiness.  A sync send, `h[]` and a flush write that one
 * handle's queue first, blocking; a reply is queued and written as far as the socket takes it; closing a handle
 * from this side drops what is unsent (kdbx/ref/hopen.md:163). */
ray_t*    ray_ipc_send(int64_t handle, ray_t* msg);
ray_t*    ray_ipc_recv_async(int64_t handle);
ray_err_t ray_ipc_send_async(int64_t handle, ray_t* msg);
/* `neg[h][]`: block until the handle's queue is written.  RAY_NULL_OBJ, an owned 'io error when the peer is gone
 * (the connection is closed), or 'stop on an interrupt. */
ray_t*    ray_ipc_flush(int64_t handle);
/* Clean exit: write what every queue's socket takes without blocking. */
void      ray_ipc_drain_all(void);
/* Queue a frame built outside the kdb codec (a WebSocket frame) on the connection whose socket is fd: 0 queued
 * (retained), -1 no memory, 1 when fd is no live connection of the poll and the caller writes it itself. */
int       ray_ipc_queue_raw(ray_sock_t fd, ray_t* frame);
/* One async message to every handle in `handles` (q `-25!`, kdbx/ref/internal.md:284-286).  Every handle is
 * validated and the kdb frame built before anything is queued, so RAY_ERR_TYPE (a handle is not a live
 * connection, or a WS handle cannot carry msg) and the serializer's error for an unwireable msg mean nothing was
 * queued.  The kdb handles share the one serialized frame; a WS handle is framed for itself. */
ray_err_t ray_ipc_send_async_many(const int64_t* handles, int64_t n, ray_t* msg);
/* `-30!` deferred response (basics/internal.md).  ray_ipc_defer_response: the
 * SYNC request executing on the current connection gets no reply from the
 * dispatcher; RAY_ERR_DOMAIN when none is executing.  ray_ipc_send_deferred:
 * send that owed reply by handle — `msg` may be an error object, which the
 * client raises; RAY_ERR_DOMAIN when the handle is not a live connection,
 * RAY_ERR_RANGE when it is one not expecting a response. */
ray_err_t ray_ipc_defer_response(void);
ray_err_t ray_ipc_send_deferred(int64_t handle, ray_t* msg);

/* Remote-REPL helper.  The kdb wire has no output-capture flag: the
 * server prints display output on ITS console (kdb behaviour), so
 * captured_str is now always "".  The 2-element [captured_str, result]
 * response SHAPE is preserved for the `-h` client loop in main.c. */
ray_t*    ray_ipc_send_verbose(int64_t handle, ray_t* msg);

/* ===== q-layer handle<->fd accessors =====
 *
 * The rayfall handle namespace above is the poll SELECTOR ID; those ids
 * are dense array indices starting at 0 and are NOT the underlying socket
 * fd.  kdb, by contrast, presents a connection handle AS its OS socket fd
 * (0/1/2 reserved for console/stdout/stderr, so connections land at 3+ and
 * never collide with the std streams — qdocs basics/handles.md).  The q
 * wrapper therefore shows the socket fd and translates it back to the
 * selector id the .ipc.* primitives expect.  These accessors surface that
 * mapping WITHOUT changing what ray_ipc_connect/.ipc.open return (rayfall
 * behaviour is unchanged; only the q layer presents the fd).  Both resolve
 * in the active poll, exactly like the .ipc.* primitives.  Return -1 when
 * the handle/fd is not a live handshake-complete IPC connection. */
int64_t   ray_ipc_fd_of_handle(int64_t handle);
int64_t   ray_ipc_handle_of_fd(int64_t fd);

/* One live handshake-complete IPC socket (either direction) for the q
 * connection collector (qlang/io/q_conn.c). */
typedef struct {
    int64_t fd;
    bool    inbound;   /* accepted by a listener */
    bool    ws;        /* WebSocket-upgraded */
    bool    zip;       /* compresses what it sends (-38! z) */
    int64_t open_ns;   /* GMT ns since 2000.01.01 at open; 0 = unknown */
    int64_t user_sym;  /* interned handshake userid; -1 = none captured */
    int32_t peer_addr; /* peer IPv4, host order (the .z.a law); 0 = unknown */
    bool    is_unix;   /* peer is an AF_UNIX endpoint */
    int64_t queued_msgs;  /* frames not fully written (-38! n) */
    int64_t queued_bytes; /* bytes still to write (.z.W, -38! m) */
} ray_ipc_conn_info_t;

/* Fill up to `cap` entries; returns the live-connection count (may exceed
 * cap).  out==NULL/cap==0 is a count query. */
int64_t   ray_ipc_conn_list(ray_ipc_conn_info_t* out, int64_t cap);

/* The open stamp (open_ns) of the live connection on socket fd `fd`, or -1:
 * a handle number outlives its socket, so (fd, stamp) is what identifies ONE
 * connection.  `drain` reads whatever the socket already holds first — a
 * peer that has gone is then reported gone (its `.z.pc` fires here), not on
 * the next write. */
int64_t   ray_ipc_conn_stamp(int64_t fd, bool drain);

/* Identity of ONE connection by rayfall handle (selector id — what
 * ray_ipc_current_handle returns), for the connection-context .z.u/.z.a.
 * Resolves during the handshake too, so `.z.u` is right inside `.z.pw`.
 * false = handle is not a live IPC connection in the active poll. */
typedef struct {
    int64_t user_sym;  /* as ray_ipc_conn_info_t */
    int32_t peer_addr;
    bool    is_unix;
    bool    inbound;
} ray_ipc_conn_ident_t;
bool      ray_ipc_conn_identity(int64_t handle, ray_ipc_conn_ident_t* out);

/* The userid an inbound HTTP request's `.z.ac` accepted (ref/dotz.md:143-146) becomes
 * the connection's `.z.u`, in the HTTP handler and after an upgrade; false when
 * handle is not one in its HTTP phase. */
bool      ray_ipc_set_user(int64_t handle, const char* user, size_t n);
/* An HTTP request's "user:password" through the IPC handshake's check (the -u/-U file or secret when
 * auth_required, then `.z.pw`) on the current connection; on success a named user becomes its `.z.u`. */
bool      ray_ipc_authenticate(const uint8_t* creds, size_t len, bool auth_required);

#endif /* RAY_IPC_H */
