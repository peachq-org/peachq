// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* q_gz — the DEFLATE seam over vendored zlib (see q_gz.h). */
#include "qlang/q_count.h"
#include "qlang/net/q_gz.h"
#define ZLIB_CONST
#include "zlib.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>

/* gzip FLG bits (RFC 1952 §2.3.1). */
#define GZ_FTEXT    0x01
#define GZ_FHCRC    0x02
#define GZ_FEXTRA   0x04
#define GZ_FNAME    0x08
#define GZ_FCOMMENT 0x10
#define GZ_FRESERVED 0xE0   /* bits 5-7 must be zero */

/* zlib counts in uInt (and uLong, 32 bits on Win64), so lengths are fed to it in
 * chunks of at most this and every count is kept here as a size_t. */
#define GZ_CHUNK ((size_t)UINT_MAX)

static void gz_wr32le(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static uInt gz_take(size_t* left) {
    size_t k = *left < GZ_CHUNK ? *left : GZ_CHUNK;
    *left -= k;
    return (uInt)k;
}

/* zs's output for src into a malloc'd buffer with `head` bytes free before it and `tail` after; *zlen is its width.
 * The buffer starts at half the input and grows; deflate's bytes do not depend on how its input or output is split.
 * Z_FINISH ends the stream; Z_SYNC_FLUSH leaves it open, done once zlib leaves output room after the last input
 * (its documented completion). */
static uint8_t* gz_deflate_run(z_stream* zs, const uint8_t* src, size_t n, int flush,
                               size_t head, size_t tail, size_t* zlen, const char** err) {
    size_t room = n / 2 + 64, done = 0, in_left = n;
    uint8_t* out = (uint8_t*)malloc(head + room + tail);
    zs->next_in = src;
    zs->avail_in = 0;
    int rc = Z_OK;
    while (out && rc == Z_OK) {
        if (done == room) {
            size_t grown = room + room / 2;
            uint8_t* bigger = grown > room ? (uint8_t*)realloc(out, head + grown + tail) : NULL;
            if (!bigger) { free(out); out = NULL; break; }
            out = bigger;
            room = grown;
        }
        if (zs->avail_in == 0) zs->avail_in = gz_take(&in_left);
        size_t free_out = room - done;
        zs->next_out = out + head + done;
        zs->avail_out = gz_take(&free_out);
        uInt before = zs->avail_out;
        rc = deflate(zs, in_left ? Z_NO_FLUSH : flush);
        done += before - zs->avail_out;
        if (rc == Z_OK && flush == Z_SYNC_FLUSH && !in_left && !zs->avail_in && zs->avail_out) rc = Z_STREAM_END;
    }
    if (!out || rc != Z_STREAM_END) { free(out); *err = "wsfull"; return NULL; }
    *zlen = done;
    return out;
}

/* One whole deflate stream.  memLevel 8 and the default strategy are deflateInit's, so wbits 15 is compress2 — the
 * call kdb's blocks reproduce. */
static uint8_t* gz_deflate(const uint8_t* src, size_t n, int level, int wbits,
                           size_t head, size_t tail, size_t* zlen, const char** err) {
    z_stream zs;
    memset(&zs, 0, sizeof zs);
    if (deflateInit2(&zs, level, Z_DEFLATED, wbits, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        *err = "wsfull"; return NULL;
    }
    uint8_t* out = gz_deflate_run(&zs, src, n, Z_FINISH, head, tail, zlen, err);
    deflateEnd(&zs);
    return out;
}

typedef struct { uint8_t* base; size_t len, at; } gz_arena_t;

/* zlib's allocator over a caller's arena: a bump, freed all at once when the stream ends. */
static voidpf gz_arena_alloc(voidpf opaque, uInt items, uInt size) {
    gz_arena_t* a = (gz_arena_t*)opaque;
    size_t need = ((size_t)items * size + 15) & ~(size_t)15;
    if (need > a->len - a->at) return Z_NULL;
    voidpf p = a->base + a->at;
    a->at += need;
    return p;
}

static void gz_arena_free(voidpf opaque, voidpf p) { (void)opaque; (void)p; }

/* One stream from src into out[0..cap): 0 once it ends cleanly (zlib checks the
 * adler32 of a wbits-15 stream), with *out_len produced and *used consumed.  The
 * loop ends because zlib answers Z_BUF_ERROR once neither side can move. */
static int gz_inflate(const uint8_t* src, size_t n, int wbits, uint8_t* out, size_t cap,
                      size_t* out_len, size_t* used, const char** err, gz_arena_t* arena) {
    z_stream zs;
    memset(&zs, 0, sizeof zs);
    if (arena) { zs.zalloc = gz_arena_alloc; zs.zfree = gz_arena_free; zs.opaque = arena; }
    if (inflateInit2(&zs, wbits) != Z_OK) { *err = "wsfull"; return -1; }
    size_t in_left = n, out_left = cap;
    zs.next_in = src;
    zs.next_out = out;
    int rc;
    do {
        if (zs.avail_in == 0) zs.avail_in = gz_take(&in_left);
        if (zs.avail_out == 0) zs.avail_out = gz_take(&out_left);
        rc = inflate(&zs, Z_NO_FLUSH);
    } while (rc == Z_OK);
    *out_len = cap - out_left - zs.avail_out;
    *used = n - in_left - zs.avail_in;
    inflateEnd(&zs);
    if (rc == Z_STREAM_END) return 0;
    *err = rc == Z_MEM_ERROR ? "wsfull" : "domain";
    return -1;
}

uint8_t* q_gz_deflate(const uint8_t* src, size_t src_len, int level,
                      size_t* out_len, const char** err) {
    if (level < 1 || level > 9) { *err = "domain"; return NULL; }
    size_t defl_len = 0;
    uint8_t* out = gz_deflate(src, src_len, level, -15, 10, 8, &defl_len, err);
    if (!out) return NULL;
    /* 10-byte header: magic, CM=deflate, no flags, mtime=0, XFL=0, OS=255 — by hand,
     * because zlib's windowBits+16 mode writes the build platform's OS byte. */
    out[0] = 0x1f; out[1] = 0x8b; out[2] = 8; out[3] = 0;
    out[4] = out[5] = out[6] = out[7] = 0;   /* MTIME */
    out[8] = 0;                              /* XFL */
    out[9] = 0xff;                           /* OS = unknown */
    /* CRC-32 of the uncompressed data, then ISIZE (input length mod 2^32). */
    gz_wr32le(out + 10 + defl_len, (uint32_t)crc32_z(0L, src, src_len));
    gz_wr32le(out + 10 + defl_len + 4, (uint32_t)(src_len & 0xffffffffu));
    *out_len = 10 + defl_len + 8;
    *err = NULL;
    return out;
}

static uint8_t* gz_inflate_grow(q_gz_raw_t* z, const uint8_t* src, size_t src_len, size_t cap, int more, int cut,
                                size_t* out_len, const char** err);
static uint8_t* gz_inflate_run(q_gz_raw_t* z, const uint8_t* src, size_t src_len, size_t cap, int more, int cut,
                               size_t* out_len, const char** err);

/* KX csv (csv/init.q:176-182, its KDB-X CI) reads .Q.gz of a file cut short as what inflated: the first member is
 * inflated until it or the input ends, and its footer goes unchecked. */
uint8_t* q_gz_inflate(const uint8_t* src, size_t src_len,
                      size_t* out_len, const char** err) {
    if (src_len < 11) { *err = "domain"; return NULL; }                 /* 10 hdr + a deflate byte */
    if (src[0] != 0x1f || src[1] != 0x8b || src[2] != 8) { *err = "domain"; return NULL; }
    uint8_t flg = src[3];
    if (flg & GZ_FRESERVED) { *err = "domain"; return NULL; }
    const size_t end = src_len;        /* a cut-short file has no footer to set aside */
    size_t pos = 10;
    if (flg & GZ_FEXTRA) {
        if (pos + 2 > end) { *err = "domain"; return NULL; }
        size_t xlen = (size_t)src[pos] | ((size_t)src[pos + 1] << 8);
        pos += 2;
        if (xlen > end - pos) { *err = "domain"; return NULL; }
        pos += xlen;
    }
    if (flg & GZ_FNAME) {
        while (pos < end && src[pos] != 0) pos++;
        if (pos >= end) { *err = "domain"; return NULL; }              /* no NUL */
        pos++;                                                          /* skip NUL */
    }
    if (flg & GZ_FCOMMENT) {
        while (pos < end && src[pos] != 0) pos++;
        if (pos >= end) { *err = "domain"; return NULL; }
        pos++;
    }
    if (flg & GZ_FHCRC) {
        if (pos + 2 > end) { *err = "domain"; return NULL; }
        uint32_t hcrc = (uint32_t)crc32_z(0L, src, pos);
        if ((hcrc & 0xffff) != ((uint32_t)src[pos] | ((uint32_t)src[pos + 1] << 8))) {
            *err = "domain"; return NULL;
        }
        pos += 2;
    }
    if (pos >= end) { *err = "domain"; return NULL; }                  /* no deflate room */
    return gz_inflate_grow(q_gz_raw_new(), src + pos, src_len - pos, Q_GZ_MAX_OUTPUT, 0, 1, out_len, err);
}

int q_gz_inflate_zlib_in(const uint8_t* src, size_t src_len,
                         uint8_t* out, size_t out_cap,
                         size_t* out_len, size_t* consumed, const char** err,
                         void* work, size_t work_len) {
    gz_arena_t arena = { (uint8_t*)work, work_len, 0 };
    if (!src || src_len < 2 || !out || out_cap == 0) { *err = "domain"; return -1; }
    if (gz_inflate(src, src_len, 15, out, out_cap, out_len, consumed, err, work ? &arena : NULL) != 0) return -1;
    *err = NULL;
    return 0;
}

int q_gz_inflate_zlib(const uint8_t* src, size_t src_len,
                      uint8_t* out, size_t out_cap,
                      size_t* out_len, size_t* consumed, const char** err) {
    return q_gz_inflate_zlib_in(src, src_len, out, out_cap, out_len, consumed, err, NULL, 0);
}

uint8_t* q_gz_deflate_zlib(const uint8_t* src, size_t src_len, int level,
                           size_t* out_len, const char** err) {
    if (level < 0 || level > 9) { *err = "domain"; return NULL; }
    uint8_t* p = gz_deflate(src, src_len, level, 15, 0, 0, out_len, err);
    if (p) *err = NULL;
    return p;
}

struct q_gz_msg { z_stream zs; };

q_gz_msg_t* q_gz_msg_new(void) {
    q_gz_msg_t* s = (q_gz_msg_t*)calloc(1, sizeof *s);
    if (s && deflateInit2(&s->zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        free(s); s = NULL;
    }
    return s;
}

uint8_t* q_gz_msg_deflate(q_gz_msg_t* s, const uint8_t* src, size_t src_len, size_t* out_len, const char** err) {
    uint8_t* p = gz_deflate_run(&s->zs, src, src_len, Z_SYNC_FLUSH, 0, 0, out_len, err);
    if (p) { *out_len -= 4; *err = NULL; }
    return p;
}

void q_gz_msg_free(q_gz_msg_t* s) {
    if (!s) return;
    deflateEnd(&s->zs);
    free(s);
}

struct q_gz_raw { z_stream zs; };

static q_gz_raw_t* gz_stream_new(int wbits) {
    q_gz_raw_t* s = (q_gz_raw_t*)calloc(1, sizeof *s);
    if (s && inflateInit2(&s->zs, wbits) != Z_OK) { free(s); s = NULL; }
    return s;
}

q_gz_raw_t* q_gz_raw_new(void) { return gz_stream_new(-15); }
q_gz_raw_t* q_gz_member_new(void) { return gz_stream_new(15 + 16); }
int q_gz_raw_reset(q_gz_raw_t* s) { return inflateReset(&s->zs) == Z_OK ? 0 : -1; }

int q_gz_raw_step(q_gz_raw_t* s, const uint8_t* in, size_t in_len, size_t* in_used,
                  uint8_t* out, size_t out_cap, size_t* out_len) {
    s->zs.next_in = in;
    s->zs.avail_in = gz_take(&in_len);
    s->zs.next_out = out;
    s->zs.avail_out = gz_take(&out_cap);
    uInt ai = s->zs.avail_in, ao = s->zs.avail_out;
    int rc = inflate(&s->zs, Z_NO_FLUSH);
    *in_used = ai - s->zs.avail_in;
    *out_len = ao - s->zs.avail_out;
    return rc == Z_STREAM_END ? 1 : (rc == Z_OK || rc == Z_BUF_ERROR) ? 0 : -1;
}

void q_gz_raw_free(q_gz_raw_t* s) {
    if (!s) return;
    inflateEnd(&s->zs);
    free(s);
}

/* z's stream from src into one malloc'd buffer of at most cap bytes, z kept.  `more`: a stream that ends before the
 * input is followed by another gzip member; `cut`: the first stream's end, or the input's, ends the read. */
static uint8_t* gz_inflate_run(q_gz_raw_t* z, const uint8_t* src, size_t src_len, size_t cap, int more, int cut,
                               size_t* out_len, const char** err) {
    size_t room = src_len < cap / 4 ? src_len * 4 + 64 : cap, at = 0, done = 0;
    if (room > cap) room = cap;
    uint8_t* out = z ? (uint8_t*)malloc(room ? room : 1) : NULL;
    *err = out ? "domain" : "wsfull";
    while (out) {
        if (done == room) {
            if (room == cap) { *err = "limit"; break; }
            size_t grown = room > cap / 2 ? cap : room * 2;
            uint8_t* bigger = (uint8_t*)realloc(out, grown);
            if (!bigger) { *err = "wsfull"; break; }
            out = bigger; room = grown;
        }
        size_t used = 0, made = 0;
        int rc = q_gz_raw_step(z, src + at, src_len - at, &used, out + done, room - done, &made);
        at += used; done += made;
        if (rc < 0) break;
        int stuck = rc == 0 && !used && !made && done < room;          /* the input ended inside a stream */
        if (cut ? rc == 1 || stuck : rc == 1 && at == src_len) {
            *out_len = done;
            *err = NULL;
            return out;
        }
        if (stuck || (rc == 1 && (!more || q_gz_raw_reset(z) != 0))) break;
    }
    free(out);
    return NULL;
}

static uint8_t* gz_inflate_grow(q_gz_raw_t* z, const uint8_t* src, size_t src_len, size_t cap, int more, int cut,
                                size_t* out_len, const char** err) {
    uint8_t* out = gz_inflate_run(z, src, src_len, cap, more, cut, out_len, err);
    q_gz_raw_free(z);
    return out;
}

uint8_t* q_gz_raw_inflate(q_gz_raw_t* s, const uint8_t* src, size_t src_len, size_t cap,
                          size_t* out_len, const char** err) {
    return gz_inflate_run(s, src, src_len, cap, 0, 1, out_len, err);
}

uint8_t* q_gz_inflate_coding(const uint8_t* src, size_t src_len, int coding, size_t cap,
                             size_t* out_len, const char** err) {
    int zlib = src_len >= 2 && (src[0] & 0x0f) == 8 && ((src[0] << 8) | src[1]) % 31 == 0;   /* RFC 1950 header */
    q_gz_raw_t* z = coding == Q_GZ_GZIP ? q_gz_member_new() : gz_stream_new(zlib ? 15 : -15);
    return gz_inflate_grow(z, src, src_len, cap, coding == Q_GZ_GZIP, 0, out_len, err);
}

uint32_t q_gz_crc32(uint32_t crc, const uint8_t* p, size_t n) { return (uint32_t)crc32_z(crc, p, n); }
