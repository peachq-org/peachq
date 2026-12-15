/* q_wire — kdb IPC wire-format codec: ray_t* ⇄ kdb bytes, both directions.
 *
 * CLEAN ROOM: implemented from the published reference docs only —
 * qdocs/docs/docs/docs/kb/serialization.md (golden byte dumps) and
 * qdocs/docs/docs/docs/basics/ipc.md (8-byte header, handshake), with
 * javakdb c.java (Apache-2.0, github.com/KxSystems/javakdb) as the cleared
 * interactive reference (2026-07-06).  Never derived from a kdb+ binary.
 *
 * Message layout (basics/ipc.md):
 *   byte 0    endianness of the encoder: 0x01 little, 0x00 big
 *   byte 1    msgtype: 0 async, 1 sync, 2 response
 *   byte 2    compressed flag — set by q_wire_compress (Phase F codec below)
 *             when ipc.c's send path elects to compress; inbound 0x01
 *             decompresses.  q_wire_serialize itself always emits 0 (it has
 *             no connection context); compression is a send-path decision.
 *   byte 3    bits 32-39 of the total length (capability 5; 0 below 4 GiB)
 *   bytes 4-7 low 32 bits of the total message length (includes these 8 header bytes)
 *   bytes 8.. payload (one serialized object)
 *
 * Object grammar (kb/serialization.md):
 *   atom     := typebyte(int8, negative) payload      ; no attribute byte
 *   vector   := typebyte(1..19) attrs(1) count(int32) payload
 *   list 0h  := 0x00 attrs(1) count(int32) object*
 *   dict 99h := 0x63 object(keys) object(vals)        ; 0x7f = the sorted (`s#) dict
 *   table    := 0x62 attrs(1) 0x63 symvector(names) list(columns)
 *   lambda   := 0x64 context-cstr(root = "\0") charvector(source)
 *   error    := 0x80 cstr(code)
 *   (::)     := 0x65 0x00                             ; generic null 101h
 *
 * openq mapping notes (q-observable target, divergences documented):
 *   - Type tags are ALREADY kdb's numbers (include/rayforce.h) — no seam.
 *     Char vectors ARE RAY_CHARV (tag 10, string-C3 1b): emit is the raw
 *     tag, decode of 10h/-10h builds charv/char atoms.  Internal RAY_STR
 *     atoms (length 1 -> -10h, else 10h) still emit kdb-true bytes; on the
 *     live wire into a PURE-RAYFALL process (no q runtime) decode keeps the
 *     legacy 1-char-string form (the dialect seam, eval.h probe).
 *   - A RAY_STR *vector* (string column) emits a general list of char
 *     vectors (kdb's list-of-strings shape); decoding yields the boxed
 *     list-of-charv form; byte-level roundtrip identity holds.
 *   - RAY_TIMESTAMP is i64 nanoseconds since 2000-01-01 in every live
 *     producer path — identical to kdb 12h; raw payload, no conversion.
 *     RAY_DATE (days since 2000-01-01) and RAY_TIME (ms since midnight)
 *     are also bit-identical to kdb 14h/19h.
 *   - Sentinel nulls map 1:1 (INT_MIN family / NaN).  ±Inf floats pass
 *     through raw in BOTH directions (live-infinity model 2026-07-28); the
 *     reader sets RAY_ATTR_HAS_NULLS when a decoded fixed-width vector
 *     contains sentinels (invariant 16.4, vec.h).
 *   - Attribute bytes carry kdb's letter (0 none, 1 `s, 2 `u, 3 `p, 4 `g) in
 *     BOTH directions, DERIVED through q_attr_letter rather than copied from
 *     the colliding attrs bitfield. Indexed attributes rebuild their indexes.
 *     A sorted dict uses the 0x7f tag.
 *   - Lambdas serialize their SOURCE text (the .q.lambda carrier's `src`);
 *     decoding re-evaluates it (q_parse → q_eval), so it
 *     requires a warm q registry (runtime-only, like the `value` wrapper).
 *   - A library native (a C binding under a namespace path) or a `2:`
 *     function travels as its closed `2:` call, a root 100h lambda the
 *     decoder hands back as the process's own value when it holds it (D501a).
 *   - Engine values with no kdb tag (unmapped builtins,
 *     RAY_INDEX, lazies) refuse the wire with 'nyi.
 */
#ifndef Q_WIRE_H
#define Q_WIRE_H

#include <rayforce.h>
#include <stddef.h>
#include <stdint.h>

/* msgtype byte values (kdb protocol) */
enum { Q_WIRE_ASYNC = 0, Q_WIRE_SYNC = 1, Q_WIRE_RESP = 2 };

#define Q_WIRE_SORTED_DICT 127

/* Serialize x into a complete kdb IPC message (8-byte LE header + payload).
 * Returns an owned RAY_U8 vector, or a RAY_ERROR ('nyi for unwireable
 * values, 'limit for a frame over 1 TB, or over max). */
ray_t* q_wire_serialize(ray_t* x, uint8_t msgtype);
ray_t* q_wire_serialize_max(ray_t* x, uint8_t msgtype, uint64_t max);

/* `-22!x`: the byte length q_wire_serialize would return, without building the
 * frame.  Owned i64 atom, or the same 'nyi / 'limit errors. */
ray_t* q_wire_serialize_len(ray_t* x);

/* Deserialize a complete kdb IPC message.  Accepts either endianness
 * (header byte 0) and compressed frames (byte 2 == 1); the payload must
 * decode to exactly one object consuming the whole frame.  `bytes` must
 * be a RAY_U8 vector.  Returns an owned value or a RAY_ERROR. */
ray_t* q_wire_deserialize(ray_t* bytes);
/* As above; *sent_err says an error result is the message's own -128h payload, not a decode failure. */
ray_t* q_wire_deserialize_ex(ray_t* bytes, int* sent_err);

/* The largest frame, header included: below capability 5 the signed 32-bit length (basics/ipc.md:360-369); at 5
 * the 40-bit one, 1 TB (capiref.md b9; PyKX ipc.py:970-983 reads byte 3 as the high byte). */
#define Q_WIRE_HDR_LEN  8
#define Q_WIRE_MSG_MAX  ((uint64_t)INT32_MAX)
#define Q_WIRE_MSG_MAX5 (((uint64_t)1 << 40) - 1)   /* a frame is one heap block: past ~128 GB (heap.h) 'wsfull */

typedef struct q_wire_hdr {
    uint8_t  msgtype, zip;
    int      frame_be;
    uint64_t total;      /* header included */
} q_wire_hdr_t;

/* The one header reader: 0, or -1 for a bad endian or compression byte, or a total below 9 or above max.
 * Inline, with the byte orders spelled out, because every frame pays for it (the tickerplant path). */
static inline int q_wire_hdr_read(const uint8_t h[Q_WIRE_HDR_LEN], uint64_t max, q_wire_hdr_t* out) {
    if (h[0] > 1 || h[2] > 1) return -1;
    out->frame_be = h[0] == 0;
    out->msgtype  = h[1];
    out->zip      = h[2];
    uint32_t lo = h[0] ? (uint32_t)h[4] | (uint32_t)h[5] << 8 | (uint32_t)h[6] << 16 | (uint32_t)h[7] << 24
                       : (uint32_t)h[7] | (uint32_t)h[6] << 8 | (uint32_t)h[5] << 16 | (uint32_t)h[4] << 24;
    out->total = (uint64_t)h[3] << 32 | lo;
    return out->total < Q_WIRE_HDR_LEN + 1 || out->total > max ? -1 : 0;
}

/* Writes total into bytes 3-7 in the byte order h[0] names. */
static inline void q_wire_hdr_set_len(uint8_t h[Q_WIRE_HDR_LEN], uint64_t total) {
    uint8_t b[4] = { (uint8_t)total, (uint8_t)(total >> 8), (uint8_t)(total >> 16), (uint8_t)(total >> 24) };
    h[3] = (uint8_t)(total >> 32);
    if (h[0]) { h[4] = b[0]; h[5] = b[1]; h[6] = b[2]; h[7] = b[3]; }
    else      { h[4] = b[3]; h[5] = b[2]; h[6] = b[1]; h[7] = b[0]; }
}

/* ---- Phase F compression codec (javakdb c.java scheme) ----
 * Compress a complete frame: returns the compressed frame when its serialized
 * data (the frame less its 8-byte header) exceeds 2000 bytes AND compresses to
 * under half, else the input retained unchanged (kdb's threshold / give-up
 * rules).  Owned RAY_U8 or RAY_ERROR. */
ray_t* q_wire_compress(ray_t* frame);

/* Decompress a compressed frame's payload (the bytes AFTER the 8-byte
 * header).  Bounds-checked against corrupt/bomb frames ('domain).  Returns
 * an owned byte vector holding the uncompressed payload, or a RAY_ERROR. */
ray_t* q_wire_uncompress_payload(const uint8_t* pl, size_t plen, int frame_be);

/* The same payload decoded into the caller's `cap` bytes: allocation-free and async-signal-safe (the splay fault
 * handler decodes kxzipped algorithm-1 blocks with it).  The uncompressed length, or -1 for a corrupt stream. */
int64_t q_wire_uncompress_into(const uint8_t* pl, size_t plen, int frame_be, uint8_t* out, size_t cap);

/* The same payload decoded on demand: only a `window`-byte history (514 bytes to 256 KiB) and a 257-byte snapshot per
 * back-reference slot exist at once.  open: NULL for a refused header or no memory.  read: the next n bytes, -1 once
 * the stream is corrupt or short.  close: decodes the rest, frees, and answers whether the whole stream was valid. */
typedef struct q_wire_lz q_wire_lz_t;
q_wire_lz_t* q_wire_lz_open(const uint8_t* pl, size_t plen, int frame_be, size_t window);
int  q_wire_lz_read(q_wire_lz_t* z, uint8_t* dst, size_t n);
bool q_wire_lz_close(q_wire_lz_t* z);

/* A compressed payload's one object, as the IPC receive path needs it.  NULL: a malformed structure, or with
 * *corrupt a corrupt compressed stream (checked to its end, so it wins over a structure fault before it).
 * *value_err: the error is the value's own; *sent_err: it is a top-level -128h error.  disposable: as for
 * q_wire_read_obj_ex, the compressed bytes a streamed decode has passed are released. */
ray_t* q_wire_read_compressed(const uint8_t* pl, size_t plen, int frame_be, bool disposable,
                              int* sent_err, int* value_err, bool* corrupt);

/* Payload-only entry points. */

/* Growable output buffer.  Zero-init, append via q_wire_write_obj, free
 * with q_wire_wbuf_free (safe after success or failure). */
typedef struct q_wire_wbuf {
    uint8_t* p;
    size_t   len, cap;
    ray_t*   err;      /* set on failure (owned RAY_ERROR) */
    bool     measure;  /* measure mode: len counts the bytes, none are written */
    bool     disk;     /* a table image bound for disk: a 20h vector keeps its domain (IPC sends its values) */
    uint64_t max;      /* nonzero: growing past it fails 'limit before allocating */
    ray_t*   root;     /* borrowed, nonzero: the message after the header, measured once if its frame grows large */
} q_wire_wbuf_t;

/* Append x's payload bytes (no message header).  0 on success; -1 on
 * failure with b->err set. */
int  q_wire_write_obj(q_wire_wbuf_t* b, ray_t* x);
/* Append only the signed 32-bit positions of an concrete enum atom or vector. */
int  q_wire_write_enum32(q_wire_wbuf_t* b, ray_t* x);
/* Transfer the error after a failed write, defaulting to 'type. */
ray_t* q_wire_wbuf_take_err(q_wire_wbuf_t* b);
void q_wire_wbuf_free(q_wire_wbuf_t* b);

/* A keyword native with no kdb primitive code travels as the root lambda that calls it, spelled by rank: writes
 * that text (`{til x}`, NUL-terminated) into out and returns its length; 0 for any other value or too small a cap. */
#define Q_WIRE_KW_LAMBDA_CAP 160
int  q_wire_keyword_lambda(ray_t* x, char* out, size_t cap);

/* Decode ONE object from buf[0..len).  swap = nonzero when the frame was
 * encoded big-endian.  On success *consumed is the byte count read.
 * Returns an owned value or a RAY_ERROR. */
ray_t* q_wire_read_obj(const uint8_t* buf, size_t len, size_t* consumed, int swap);

/* Materialize a fixed-width vector from `count` raw kdb payload elements at p,
 * which the caller has already bounds-checked; swap when the source was
 * big-endian.  Owned, with RAY_ATTR_HAS_NULLS set (invariant 16.4). */
ray_t* q_wire_fixed_vec(int8_t t, const uint8_t* p, int64_t count, int swap);

/* Disk reads decode enum domains and trust stored attributes. Live reads drop
 * a unique or parted claim contradicted by the data.  A disposable read is live, and its caller gives up buf's
 * contents whatever the outcome, so its pages are released as vector bodies and sym cells pass, once a chunk is
 * behind the cursor; a frame under one chunk keeps them all.
 * *value_err (may be NULL) says an error result is the decoded value's own ('badfunc, an unknown
 * primitive's 'nyi, a projection that fails to apply), not a malformed structure. */
typedef enum { Q_WIRE_LIVE, Q_WIRE_DISK, Q_WIRE_DISPOSABLE } q_wire_mode_t;
/* about 32 releases for a 2 GB message, and a large vector's source and destination overlap by one chunk */
#define Q_WIRE_RELEASE_CHUNK ((size_t)64 << 20)
ray_t* q_wire_read_obj_ex(const uint8_t* buf, size_t len, size_t* consumed,
                          int swap, q_wire_mode_t mode, int* value_err);
/* The same decode of a little-endian object whose `len` bytes sit at `off` in an open file: a fixed-width payload
 * lands in its final vector. With a borrowed zip reader the range ends at plaintext EOF and every block is checked,
 * even when a malformed object stops the decode early.
 * *malformed (optional) marks a conclusive structural failure, never an I/O or allocation failure. */
struct q_io_zipfd;
ray_t* q_wire_read_fd(int fd, struct q_io_zipfd* zip, int64_t off, size_t len, size_t* consumed, int* malformed);

#endif /* Q_WIRE_H */
