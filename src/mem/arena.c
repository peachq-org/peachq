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

#include "arena.h"
#include "heap.h"
#include <string.h>

static ray_t* arena_header_at(void* at, int8_t type) {
    ray_t* v = at;
    memset(v, 0, 32);
    v->attrs = RAY_ATTR_ARENA;
    v->rc = 1;
    v->type = type;
    return v;
}

ray_t* ray_arena_str_at(void* at, const char* s, size_t len) {
    if (len < 7) {
        ray_t* v = arena_header_at(at, -RAY_STR);
        v->slen = (uint8_t)len;
        if (len > 0) memcpy(v->sdata, s, len);
        v->sdata[len] = '\0';
        return v;
    }
    /* Layout: [U8 ray_t header (32) | data (len+1) | pad to 32 | STR header (32)].
     * 32-byte alignment keeps the atom's obj pointer low byte out of is_sso()'s 1..7 SSO range. */
    size_t chars_block = ray_arena_str_bytes(len) - 32;
    ray_t* chars = arena_header_at(at, RAY_BYTE_ONLY);
    chars->len = (int64_t)len;
    memcpy(ray_data(chars), s, len);
    ((char*)ray_data(chars))[len] = '\0';
    ray_t* v = arena_header_at((char*)at + chars_block, -RAY_STR);
    v->obj = chars;
    return v;
}
