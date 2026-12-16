// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* Raw Snappy per github.com/google/snappy/blob/1.2.2/format_description.txt.
 * One stream per kxzip block is a working assumption pending a kdb witness. */
#include "qlang/q_count.h"
#include "qlang/io/q_snappy.h"
#include <string.h>

int q_snappy_decode(const uint8_t* src, size_t clen, uint8_t* dst, size_t plain) {
    size_t i = 0, out = 0;
    uint32_t declared = 0;
    for (unsigned shift = 0; ; shift += 7) {
        if (i == clen) return -1;
        uint8_t b = src[i++];
        if (shift == 28 && b > 15) return -1;
        declared |= (uint32_t)(b & 127) << shift;
        if (!(b & 128)) break;
    }
    if (declared != plain) return -1;

    while (i < clen) {
        unsigned tag = src[i++], kind = tag & 3, code = tag >> 2;
        /* Little-endian operand: literal length minus one, or copy offset. */
        unsigned bytes = kind ? 1u << (kind - 1) : code < 60 ? 0 : code - 59;
        if (bytes > clen - i) return -1;
        uint32_t arg = 0;
        for (unsigned j = 0; j < bytes; j++) arg |= (uint32_t)src[i++] << (8 * j);
        if (!kind) {
            size_t last = bytes ? arg : code;
            if (last >= plain - out || last >= clen - i) return -1;
            memcpy(dst + out, src + i, last + 1);
            out += last + 1;
            i += last + 1;
        } else {
            size_t len = code + 1;
            if (kind == 1) {
                len = 4 + (code & 7);
                arg |= (code >> 3) << 8;
            }
            if (!arg || arg > out || len > plain - out) return -1;
            /* Overlap repeats bytes just produced, even at distance one. */
            for (size_t j = 0; j < len; j++) dst[out + j] = dst[out + j - arg];
            out += len;
        }
    }
    return out == plain ? 0 : -1;
}

/* Advance the output cursor, saturating at plain to request storage. */
static size_t snappy_literal(uint8_t* dst, size_t out, size_t plain, const uint8_t* src, size_t len) {
    if (!len) return out;
    size_t last = len - 1;
    unsigned bytes = len <= 60 ? 0 : last <= UINT8_MAX ? 1 : last <= UINT16_MAX ? 2 : 3;
    if (1 + bytes + len >= plain - out) return plain;
    dst += out;
    dst[0] = (uint8_t)((bytes ? 59 + bytes : last) << 2);
    for (unsigned j = 0; j < bytes; j++) dst[1 + j] = (uint8_t)(last >> (8 * j));
    memcpy(dst + 1 + bytes, src, len);
    return out + 1 + bytes + len;
}

size_t q_snappy_encode(const uint8_t* src, size_t plain, uint8_t* dst) {
    size_t out = 0;
    for (size_t n = plain; n; n >>= 7)
        dst[out++] = (uint8_t)((n & 127) | (n >= 128 ? 128 : 0));

    /* Keep one candidate per four-byte hash. Emit only two-byte offsets
     * (4..64 bytes per match); zero-initialized slots try position zero. */
    enum { HASH_BITS = 12 };
    const uint32_t golden_ratio = 2654435761u; /* Knuth multiplicative hash */
    uint32_t prev[1u << HASH_BITS] = {0};
    size_t start = 0, i = 1;
    while (i + 4 <= plain) {
        uint32_t word;
        memcpy(&word, src + i, 4);
        uint32_t slot = (word * golden_ratio) >> (32 - HASH_BITS);
        size_t pos = prev[slot], distance = i - pos;
        prev[slot] = (uint32_t)i;
        if (distance > UINT16_MAX || memcmp(src + pos, src + i, 4)) {
            i++;
            continue;
        }
        out = snappy_literal(dst, out, plain, src + start, i - start);
        if (plain - out <= 3) return plain;
        size_t len = 4;
        while (len < 64 && i + len < plain && src[pos + len] == src[i + len]) len++;
        dst[out++] = (uint8_t)(((len - 1) << 2) | 2);
        dst[out++] = (uint8_t)distance;
        dst[out++] = (uint8_t)(distance >> 8);
        i += len;
        start = i;
    }
    return snappy_literal(dst, out, plain, src + start, plain - start);
}
