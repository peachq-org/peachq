/* q_ws — RFC 6455 WebSocket server on the single listening port
 * (kb/websockets.md) and the client's codec, with permessage-deflate (RFC 7692).
 * All WS semantics (handshake, framing, `.z.w*` dispatch) live here; ipc.c only pumps bytes. */
#ifndef Q_WS_H
#define Q_WS_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <rayforce.h>
#include "core/sock.h"

/* ---- pure frame codec (unit-testable, no state) ---- */
typedef struct {
    uint8_t  fin, rsv, opcode, masked;
    uint64_t len;          /* payload length */
    uint8_t  mask[4];      /* zeroed when unmasked */
    size_t   hdr_len;      /* total header bytes (2..14) */
} q_ws_hdr_t;

/* Parse a header from b[0..n): hdr_len (>0) complete, 0 need more,
 * -1 protocol violation (MSB set / non-minimal encoding, RFC §5.2). */
int q_ws_hdr_parse(const uint8_t* b, size_t n, q_ws_hdr_t* h);

/* Encode an UNMASKED server frame header into out[10]; returns 2/4/10. */
size_t q_ws_hdr_encode(uint8_t* out, int fin, int opcode, uint64_t len);

/* XOR p[0..n) with key, starting at absolute payload offset off (RFC §5.3). */
void q_ws_mask_apply(uint8_t* p, size_t n, const uint8_t key[4], uint64_t off);

bool q_ws_utf8_ok(const uint8_t* p, size_t n);

/* ---- handshake ---- */
struct phr_header;   /* picohttpparser */
/* Answer an Upgrade request on fd: 101 -> Q_WS_UPGRADED, with Q_WS_DEFLATE when permessage-deflate was offered
 * and the `kxnodeflate` subprotocol was not (websockets.md:231-259), else 400/426 sent, or 501 with no `.z.ws`
 * defined -> 0.
 * Accept = base64(SHA1(key+GUID)) via .Q.sha1/.Q.btoa (needs a q runtime). */
enum { Q_WS_UPGRADED = 1, Q_WS_DEFLATE = 2 };
int q_ws_handshake(ray_sock_t fd, const struct phr_header* hdrs, size_t nh);
/* A header's first occurrence (case-insensitive name), or NULL. */
const struct phr_header* q_ws_hdr_find(const struct phr_header* hdrs, size_t nh, const char* lower);
/* Whether a header value lists the token `lower`, case-insensitively (RFC 7230 lists; `;` also splits an extension
 * from its parameters). */
bool q_ws_list_has(const char* v, size_t n, const char* lower);

/* ---- per-connection state machine (driven by ipc.c's read pump) ---- */

/* Connection role (RFC 6455 §5.1): a SERVER emits unmasked frames and requires
 * masked client input; a CLIENT emits masked frames and requires unmasked
 * server input.  The role selects both the encode-mask and the decode check. */
typedef enum { Q_WS_SERVER = 0, Q_WS_CLIENT = 1 } q_ws_role_t;

typedef struct q_ws_conn q_ws_conn_t;
q_ws_conn_t* q_ws_conn_new(q_ws_role_t role, bool deflate);
void         q_ws_conn_free(q_ws_conn_t* c);
bool         q_ws_conn_deflate(const q_ws_conn_t* c);   /* permessage-deflate negotiated: -38! z */
int64_t      q_ws_want(const q_ws_conn_t* c);   /* next rx size to request */

/* Consume exactly the wanted bytes (a DETACHED buffer; unmasked in place);
 * may write pong/close/echo frames and dispatch `.z.ws`.  Next want (>0) or
 * 0 = close.  RE-ENTRANCY: a handler may close this very conn, freeing `c` —
 * all state mutation precedes dispatch; `c` is never touched after it. */
int64_t      q_ws_feed(q_ws_conn_t* c, ray_sock_t fd,
                       uint8_t* data, size_t len);

/* neg[h] write path: string -> text frame, byte vector -> binary frame
 * (ref/dotz.md).  Frames are MASKED when c is a CLIENT conn (RFC §5.3); a
 * nil/`::` payload sends nothing.  RAY_OK queued, else q_ws_check's code or RAY_ERR_IO. */
ray_err_t q_ws_send(q_ws_conn_t* c, ray_sock_t fd, ray_t* msg);
/* What q_ws_send would refuse: RAY_ERR_TYPE for neither a string nor a byte vector, RAY_ERR_UTF8 for text that is
 * not UTF-8 (kdbx/ref/errors.md:546). */
ray_err_t q_ws_check(ray_t* msg);

/* ---- lifecycle (called from ipc.c) ---- */
void q_ws_on_open(int64_t qhandle);    /* fires `.z.wo` if set */
void q_ws_on_close(int64_t qhandle);   /* fires `.z.wc` if set */

/* ---- WS client open (kb/websockets.md lines 111-185) ----
 * `:ws://[user:pass@]host:port` (a file-symbol hsym) applied to a raw HTTP
 * request string opens a WebSocket CLIENT: connect, inject the Upgrade/Key
 * headers, validate the 101 accept, register the fd as a poll WS handle.
 * Returns the 2-list (handle;response) on 101, (0Ni;response) on a clean
 * non-101 upgrade failure, or a signalled 'conn/'nyi/'type error.  wss:// runs
 * the same over TLS.  Owns its result. */
ray_t* q_ws_client_open(ray_t* hsym, ray_t* request);

#endif /* Q_WS_H */
