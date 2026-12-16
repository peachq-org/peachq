// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* kxzipped algorithm 5.  Only the stable one-shot API from facebook/zstd
 * v1.5.7 lib/zstd.h, including findFrameCompressedSize (since 1.4.0). */
#include "qlang/q_count.h"
#include "qlang/io/q_zstd.h"
#include "qlang/base/q_err.h"
#ifndef __EMSCRIPTEN__
#include "qlang/io/q_dl.h"
#endif
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static struct {
    size_t (*bound)(size_t);
    size_t (*compress)(void*, size_t, const void*, size_t, int);
    size_t (*frame_size)(const void*, size_t);
    size_t (*decompress)(void*, size_t, const void*, size_t);
    unsigned (*is_error)(size_t);
} zs;

#if !defined(__EMSCRIPTEN__) && !defined(RAY_STATIC_LINK)
#include "qlang/io/q_exedir.h"
#include <stdio.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#define ZSTD_LIB "zstd.dll"
#else
#include <pthread.h>
#ifdef __APPLE__
#define ZSTD_LIB "libzstd.1.dylib"
#else
#define ZSTD_LIB "libzstd.so.1"
#endif
#endif

/* Publish the whole table once, including a failed lookup.  q_dl keeps the
 * library mapped for readers in other threads and for the process lifetime. */
static const char* unavailable;
static void zstd_bind(void) {
    char dir[1024], path[1100];
    void* dl = NULL;
    if (q_exedir(dir, sizeof dir)) {
        snprintf(path, sizeof path, "%s/" ZSTD_LIB, dir);
        dl = q_dl_open(path);
    }
#ifdef _WIN32
    /* Opening a data file must never search its working directory for a DLL. */
    if (!dl) dl = (void*)LoadLibraryExA(ZSTD_LIB, NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
#else
    if (!dl) dl = q_dl_open(ZSTD_LIB);
#endif
    if (!dl) {
        unavailable = "zstd: missing " ZSTD_LIB " - install libzstd 1.4+ or use a -duckdb download";
        return;
    }
    zs.bound = (size_t (*)(size_t))(uintptr_t)q_dl_sym(dl, "ZSTD_compressBound");
    zs.compress = (size_t (*)(void*, size_t, const void*, size_t, int))(uintptr_t)q_dl_sym(dl, "ZSTD_compress");
    zs.frame_size = (size_t (*)(const void*, size_t))(uintptr_t)q_dl_sym(dl, "ZSTD_findFrameCompressedSize");
    zs.decompress = (size_t (*)(void*, size_t, const void*, size_t))(uintptr_t)q_dl_sym(dl, "ZSTD_decompress");
    zs.is_error = (unsigned (*)(size_t))(uintptr_t)q_dl_sym(dl, "ZSTD_isError");
    if (!zs.bound || !zs.compress || !zs.frame_size || !zs.decompress || !zs.is_error)
        unavailable = "zstd: incompatible " ZSTD_LIB " - libzstd 1.4+ required";
}

#ifdef _WIN32
static BOOL CALLBACK zstd_init(PINIT_ONCE once, PVOID param, PVOID* ctx) {
    (void)once; (void)param; (void)ctx;
    zstd_bind();
    return TRUE;
}
#endif
#endif

ray_t* q_zstd_require(void) {
#if defined(__EMSCRIPTEN__)
    const char* why = "zstd: unavailable in WebAssembly";
#elif defined(RAY_STATIC_LINK)
    const char* why = q_dl_unavailable();
#elif defined(_WIN32)
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    const char* why = InitOnceExecuteOnce(&once, zstd_init, NULL, NULL) ? unavailable : "zstd: initialization failed";
#else
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, zstd_bind);
    const char* why = unavailable;
#endif
    return why ? q_err_from_text(why, strlen(why)) : NULL;
}

int q_zstd_decode(const uint8_t* src, size_t clen, uint8_t* dst, size_t plain) {
    /* Require one frame per block.  ZSTD_decompress alone accepts concatenated frames. */
    if (!zs.frame_size || !zs.decompress) return -1;
    return zs.frame_size(src, clen) == clen && zs.decompress(dst, plain, src, clen) == plain ? 0 : -1;
}

uint8_t* q_zstd_encode(const uint8_t* src, size_t plain, int lvl, size_t* len) {
    /* One frame per block pending a KX witness.  Level zero selects the library default. */
    size_t cap = zs.bound(plain);
    uint8_t* dst = (uint8_t*)malloc(cap);
    if (!dst) return NULL;
    size_t got = zs.compress(dst, cap, src, plain, lvl);
    if (zs.is_error(got)) { free(dst); return NULL; }
    *len = got;
    return dst;
}
