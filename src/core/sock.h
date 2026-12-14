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

#ifndef RAY_SOCK_H
#define RAY_SOCK_H

#include <rayforce.h>

/* ===== Socket Abstraction ===== */

#ifdef RAY_OS_WINDOWS
  typedef intptr_t ray_sock_t;
  #define RAY_INVALID_SOCK ((ray_sock_t)-1)
#else
  typedef int ray_sock_t;
  #define RAY_INVALID_SOCK (-1)
#endif

ray_sock_t ray_sock_listen(uint16_t port);
/* ip is IPv4 in network order (ray_sock_resolve4).  reuseport sets SO_REUSEPORT; Windows has none and binds exclusively. */
ray_sock_t ray_sock_listen_at(uint32_t ip, uint16_t port, bool reuseport);
#if defined(__linux__) || defined(__APPLE__)
#define RAY_SOCK_HAS_UDS 1
/* Length of the Unix socket name, 0 when disabled, -1 with errno on failure. */
int        ray_sock_uds_path(uint16_t port, char* path, size_t cap);
/* Bind a stream at that name, or compare it with a bound listener. */
ray_sock_t ray_sock_listen_uds(const char* path);
bool       ray_sock_uds_matches(ray_sock_t listener, uint16_t port);
ray_sock_t ray_sock_connect_uds(uint16_t port, int timeout_ms);
#endif
/* Close a bound listener and unlink its socket file on macOS. */
void       ray_sock_close_listener(ray_sock_t fd);
/* host's first IPv4 address, network order; NULL or "" is every interface.  0, or -1 + errno. */
int        ray_sock_resolve4(const char* host, uint32_t* ip);
/* The tcp port a /etc/services name stands for; 0 when unknown. */
uint16_t   ray_sock_service_port(const char* name);
ray_sock_t ray_sock_accept(ray_sock_t srv);
/* Two connected stream sockets, neither inherited by a child process; 0, or -1 + errno. */
int        ray_sock_pair(ray_sock_t sv[2]);
/* As ray_sock_pair, but AF_UNIX on every platform, so no TCP port ever exists; on Windows it needs 10 1803+ and is
 * -1 + errno where the OS has no AF_UNIX. */
int        ray_sock_pair_unix(ray_sock_t sv[2]);
/* A second descriptor for the socket s, not inherited by a child process; RAY_INVALID_SOCK + errno on failure. */
ray_sock_t ray_sock_dup(ray_sock_t s);
/* No more sends on s: its peer reads end of stream once what was sent has arrived.  s stays open for reading. */
void       ray_sock_shutdown_send(ray_sock_t s);
/* Connect to host:port.  timeout_ms > 0 bounds the connect: the socket
 * connects non-blocking and waits at most timeout_ms for completion (a
 * blocking connect() ignores SO_*TIMEO and would otherwise hang for the
 * OS default), then the same value is applied as SO_RCVTIMEO/SO_SNDTIMEO
 * for the subsequent handshake I/O.  timeout_ms <= 0 = blocking connect,
 * no I/O timeout.  On a connect timeout, errno is set to ETIMEDOUT and
 * RAY_INVALID_SOCK is returned; a host that does not resolve sets ENXIO. */
ray_sock_t ray_sock_connect(const char* host, uint16_t port, int timeout_ms);
int64_t    ray_sock_send(ray_sock_t s, const void* buf, size_t len);
int64_t    ray_sock_recv(ray_sock_t s, void* buf, size_t len);
/* One attempt on a non-blocking socket, for the outbound queue: bytes written, -1 with errno EAGAIN when it would
 * block, RAY_SOCK_WANT_READ when an overlay must read before it can write (a TLS renegotiation). */
#define RAY_SOCK_WANT_READ (-2)
int64_t    ray_sock_send_some(ray_sock_t s, const void* buf, size_t len);
/* ray_sock_send / ray_sock_recv without the overlay: the plain socket, callable from any thread. */
int64_t    ray_sock_send_plain(ray_sock_t s, const void* buf, size_t len);
int64_t    ray_sock_recv_plain(ray_sock_t s, void* buf, size_t len);

/* Overlay transport: send/recv replacements a socket may carry, so every
 * consumer of ray_sock_send/ray_sock_recv inherits TLS from one seam.  The
 * implementation lives in the q layer (qlang/net/q_tls.c) — this file keeps no
 * crypto and no link-time OpenSSL dependency.  MAIN-THREAD ONLY, as kdb also
 * restricts TLS (kb/ssl.md). */
typedef struct ray_sock_io_s {
    void*   ctx;
    int64_t (*send)(void* ctx, const void* buf, size_t len);
    int64_t (*recv)(void* ctx, void* buf, size_t len);
    void    (*close)(void* ctx);       /* frees ctx; must NOT close the fd */
    size_t  (*pending)(void* ctx);     /* decrypted bytes poll() cannot see */
    /* The caller's send deadline, in ms, or <= 0 for unbounded — set through
     * ray_sock_set_timeout so ONE call bounds the raw socket and the overlay
     * alike.  Without it an overlay send would wait forever where the plain
     * path it replaced was bounded, which is a bounded-send policy silently
     * deleted by attaching TLS. */
    int     timeout_ms;
    int64_t (*send_some)(void* ctx, const void* buf, size_t len);   /* ray_sock_send_some's contract */
} ray_sock_io_t;

int    ray_sock_io_attach(ray_sock_t s, const ray_sock_io_t* io);  /* 0 / -1 full */
bool   ray_sock_io_active(ray_sock_t s);
size_t ray_sock_io_pending(ray_sock_t s);
void   ray_sock_io_detach(ray_sock_t s);
/* The attached overlay's ctx, or NULL.  Only q_tls.c attaches overlays, so it
 * alone may interpret this (per-handle `.z.e` / `-26!handle` read it back). */
void*  ray_sock_io_ctx(ray_sock_t s);
int    ray_sock_io_timeout(ray_sock_t s);   /* the bound above; 0 = unbounded */
/* True when s's connected peer is this host: loopback (127.0.0.0/8, ::1,
 * ::ffff:127.x), s's own address, or AF_UNIX.  kdb never compresses outbound
 * messages on a local link (basics/ipc.md:380-387); a getpeername failure
 * returns true so the caller stays on the safe side when the peer is unknown. */
bool       ray_sock_is_local(ray_sock_t s);
/* Block until s is readable (or hung up).  timeout_ms < 0 = no timeout.
 * Returns 1 readable, 0 timed out, -1 error. */
int        ray_sock_wait_readable(ray_sock_t s, int timeout_ms);
int        ray_sock_wait_writable(ray_sock_t s, int timeout_ms);   /* same contract */
int        ray_sock_wait_io(ray_sock_t s, bool want_write, int timeout_ms);   /* readable, or writable too */
/* Absolute monotonic deadline in ms from SO_RCVTIMEO, zero for unbounded. */
int64_t    ray_sock_recv_deadline(ray_sock_t s);
/* Wait for read or write until deadline (zero for unbounded), checking interrupts each slice.
 * 1 ready, 0 timed out (ETIMEDOUT), -1 error or interrupted (EINTR). */
int        ray_sock_wait_stoppable(ray_sock_t s, bool write, int64_t deadline);
/* Read without consuming (MSG_PEEK): bytes peeked, 0 peer closed, -1 error.
 * The accept-side TLS mode sniff needs the first byte left in the kernel for
 * OpenSSL (or for the plain protocol) to read again. */
int64_t    ray_sock_peek(ray_sock_t s, void* buf, size_t len);
/* Bound send/recv on s to ms: SO_SNDTIMEO/SO_RCVTIMEO for the raw socket AND
 * the attached overlay's own waits (see ray_sock_io_t.timeout_ms), so one call
 * expresses one policy whether or not the socket carries TLS.  ms <= 0 clears
 * the bound.  Callers with a deadline are expected to clear it afterwards. */
void       ray_sock_set_timeout(ray_sock_t s, int ms);
void       ray_sock_close(ray_sock_t s);
ray_err_t  ray_sock_set_nonblocking(ray_sock_t s);
ray_err_t  ray_sock_set_blocking(ray_sock_t s);

#endif /* RAY_SOCK_H */
