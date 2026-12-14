// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
#ifndef Q_SNAPPY_H
#define Q_SNAPPY_H

#include <stddef.h>
#include <stdint.h>

/* Raw Snappy blocks. Decode consumes the whole block and fills exactly plain
 * bytes (0 on success, -1 on corruption). Safe on the mapped fault path. */
int q_snappy_decode(const uint8_t* src, size_t clen, uint8_t* dst, size_t plain);

/* One kxzip block (1..1 MiB) into plain bytes of space. Returns plain if
 * the caller should store the input unchanged, else the compressed size. */
size_t q_snappy_encode(const uint8_t* src, size_t plain, uint8_t* dst);

#endif
