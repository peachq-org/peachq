// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
#ifndef Q_ZSTD_H
#define Q_ZSTD_H

#include <rayforce.h>

/* Load the optional codec on first use.  NULL on success, otherwise an owned error.
 * Call outside the fault handler, before using either block operation. */
ray_t* q_zstd_require(void);

/* One complete frame yielding exactly plain bytes.  Returns 0 or -1 for corruption. */
int q_zstd_decode(const uint8_t* src, size_t clen, uint8_t* dst, size_t plain);

/* One independent frame in a malloc'd buffer, or NULL on allocation failure. */
uint8_t* q_zstd_encode(const uint8_t* src, size_t plain, int lvl, size_t* len);

#endif
