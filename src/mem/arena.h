/*
 *   Copyright (c) 2025-2026 Anton Kundenko <singaraiona@gmail.com>
 *   All rights reserved.
 *
 *   Permission is hereby granted, free of charge, to any person obtaining a copy
 *   of this software and associated documentation files (the "Software"), to deal
 *   in the Software without restriction, including without limitation the rights
 *   to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 *   copies of the Software, and to permit persons to whom the Software is
 *   furnished to do so, subject to the following conditions:
 *
 *   The above copyright notice and this permission notice shall be included in all
 *   copies or substantial portions of the Software.
 *
 *   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 *   IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 *   FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 *   AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 *   LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 *   OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 *   SOFTWARE.
 */

#ifndef RAY_ARENA_H
#define RAY_ARENA_H

#include <rayforce.h>

/* The bytes ray_arena_str_at writes for `len` bytes of text: one header
 * below 7 bytes, else a U8 block of ALIGN(32 + len + 1) and the atom's header. */
static inline size_t ray_arena_str_bytes(size_t len) {
    return len < 7 ? 32 : 32 + ((32 + len + 1 + 31) & ~(size_t)31);
}

/* Build a -RAY_STR string atom for `len` bytes at `s` in caller memory `at`
 * (32-byte aligned, ray_arena_str_bytes(len) bytes): SSO for len < 7, a fused
 * U8-vec + atom block otherwise.  The atom carries RAY_ATTR_ARENA, so
 * retain/release/free are no-ops and its owner reclaims the memory in bulk. */
ray_t* ray_arena_str_at(void* at, const char* s, size_t len);

#endif /* RAY_ARENA_H */
