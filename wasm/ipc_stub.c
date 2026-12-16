/* ipc_stub — inert IPC/networking symbols for the WebAssembly build.
 *
 * src/core/ipc.c is the TCP server/client (select/fd_set/struct timeval) and
 * does not compile under emscripten's wasm sysroot, so Makefile.wasm drops it
 * from the source set. A handful of TUs that ARE retained (syscmd.c, system.c,
 * repl.c) reference a few ipc symbols along code paths the
 * browser q REPL never takes — there is no networking in a browser tab. These
 * stubs satisfy the linker and fail inertly (a handle open never succeeds, a
 * send returns an IPC error) so the reachable q eval/format path is unaffected.
 *
 * Kept in wasm/ so the native tree and the frozen base stay untouched. If the
 * retained graph ever references another ipc symbol, add its stub here. */
#include "core/ipc.h"
#include <rayforce.h>

int64_t ray_ipc_current_handle(void) { return -1; }
int64_t ray_ipc_current_fd(bool include_closed) { (void)include_closed; return -1; }

bool ray_ipc_auth_file_loaded(void) { return false; }

int64_t ray_ipc_listen(ray_poll_t* poll, uint16_t port) {
    (void)poll; (void)port;
    return -1;
}

int64_t ray_ipc_listen_at(ray_poll_t* poll, uint32_t ip, uint16_t port, bool reuseport) {
    (void)poll; (void)ip; (void)port; (void)reuseport;
    return -1;
}

int64_t ray_ipc_connect(const char* host, uint16_t port, const char* user,
                        const char* password, int timeout_ms) {
    (void)host; (void)port; (void)user; (void)password; (void)timeout_ms;
    return -1; /* refused: no networking in wasm */
}

int64_t ray_ipc_connect_desc(const char* s, size_t n, int timeout_ms) {
    (void)s; (void)n; (void)timeout_ms;
    return -1;
}

int64_t ray_ipc_connect_desc_over(const char* s, size_t n, int timeout_ms, bool uds, ray_ipc_upgrade_fn up, void* ctx) {
    (void)s; (void)n; (void)timeout_ms; (void)uds; (void)up; (void)ctx;
    return -1;
}

void ray_ipc_close(int64_t handle) { (void)handle; }

ray_t* ray_ipc_send(int64_t handle, ray_t* msg) {
    (void)handle; (void)msg;
    return ray_error("ipc", "no networking in wasm"); /* inert */
}

ray_t* ray_ipc_recv_async(int64_t handle) {
    (void)handle;
    return ray_error("ipc", "no networking in wasm");
}

ray_err_t ray_ipc_send_async(int64_t handle, ray_t* msg) {
    (void)handle; (void)msg;
    return RAY_ERR_IO;
}

/* No handle is ever open here: the real flush's own answer for a handle with no connection. */
ray_t* ray_ipc_flush(int64_t handle) {
    (void)handle;
    return ray_error("io", "connection closed");
}

void ray_ipc_drain_all(void) {}

ray_err_t ray_ipc_send_async_many(const int64_t* handles, int64_t n, ray_t* msg) {
    (void)handles; (void)msg;
    return n > 0 ? RAY_ERR_TYPE : RAY_OK;
}

ray_err_t ray_ipc_defer_response(void) { return RAY_ERR_DOMAIN; }

ray_err_t ray_ipc_send_deferred(int64_t handle, ray_t* msg) {
    (void)handle; (void)msg;
    return RAY_ERR_DOMAIN;
}

/* Poll/handle plumbing referenced by retained TUs (q_sys.c, q_handles.c, q_kafka.c among them) but backed by the
 * platform poll cores (epoll/kqueue/iocp), which compile empty on wasm — inert
 * stubs so the browser build links with no networking. */
int64_t ray_poll_register(ray_poll_t* poll, ray_poll_reg_t* reg) { (void)poll; (void)reg; return -1; }
void ray_poll_deregister(ray_poll_t* poll, int64_t id) { (void)poll; (void)id; }
int64_t ray_ipc_fd_of_handle(int64_t handle) { (void)handle; return -1; }
int64_t ray_ipc_handle_of_fd(int64_t fd) { (void)fd; return -1; }

/* q_ws_client.c is retained (it is q-layer, not networking-only), but the
 * registration it calls lives in ipc.c. A browser tab has no socket to register:
 * -1 is the real function's own failure return, so `ws://` hsym apply fails
 * inertly rather than half-opening. */
int64_t ray_ws_client_register(ray_sock_t fd, void* ws_conn) {
    (void)fd; (void)ws_conn; return -1;
}

void ray_ipc_close_local(int64_t handle) { (void)handle; }
void ray_ipc_set_hook_fd_fn(ray_ipc_hook_fd_fn fn) { (void)fn; }
void ray_ipc_set_closed_fn(ray_ipc_closed_fn fn) { (void)fn; }

/* The connection collector (q_conn.c) and the connection-context .z.u/.z.a
 * (q_dotz.c) ask the poll for live IPC sockets. A browser tab has none: zero
 * connections, and no identity to resolve. */
int64_t ray_ipc_conn_list(ray_ipc_conn_info_t* out, int64_t cap) {
    (void)out; (void)cap;
    return 0;
}

int64_t ray_ipc_conn_stamp(int64_t fd, bool drain) {
    (void)fd; (void)drain;
    return -1;
}

bool ray_ipc_conn_identity(int64_t handle, ray_ipc_conn_ident_t* out) {
    (void)handle; (void)out;
    return false;
}
