// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* q_exedir — see q_exedir.h.  One home, three primitives: /proc/self/exe on
 * Linux, _NSGetExecutablePath on macOS, GetModuleFileNameA on Windows.
 *
 * NOT dladdr: it reports the INVOCATION path, so `./q` answers "." and every
 * candidate built from it would resolve against the cwd instead of the binary.
 * macOS still hands back the launch spelling, hence the realpath. */
#define _POSIX_C_SOURCE 200809L
#include "qlang/q_count.h"
#include "qlang/io/q_exedir.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#include <stdlib.h>
#elif !defined(__EMSCRIPTEN__)
#include <unistd.h>
#endif

int q_exedir_path(char* dst, size_t cap) {
    dst[0] = '\0';
    char exe[1024];
#if defined(_WIN32)
    DWORD n = GetModuleFileNameA(NULL, exe, (DWORD)sizeof exe);
    if (n == 0 || n >= sizeof exe) return 0;   /* n == size means truncated */
    exe[n] = '\0';
#elif defined(__APPLE__)
    char     raw[1024];
    uint32_t rawn = (uint32_t)sizeof raw;
    if (_NSGetExecutablePath(raw, &rawn) != 0) return 0;
    char* real = realpath(raw, NULL);   /* NULL out: no PATH_MAX buffer to get wrong */
    int   rn   = snprintf(exe, sizeof exe, "%s", real ? real : raw);
    free(real);
    if (rn < 0 || (size_t)rn >= sizeof exe) return 0;
#elif defined(__EMSCRIPTEN__)
    return 0;                                   /* nothing ships beside a .wasm */
#else
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n <= 0 || (size_t)n >= sizeof exe - 1) return 0;   /* a full buffer may be truncated: never exec half a path */
    exe[n] = '\0';
#endif
    size_t len = strlen(exe);
    if (len + 1 > cap) return 0;
    memcpy(dst, exe, len + 1);
    return 1;
}

int q_exedir(char* dst, size_t cap) {
    dst[0] = '\0';
    if (cap < 2) return 0;
    char exe[1024];
    if (!q_exedir_path(exe, sizeof exe)) return 0;
    char* sep = strrchr(exe, '/');
#if defined(_WIN32)
    char* bsep = strrchr(exe, '\\');
    if (bsep && (!sep || bsep > sep)) sep = bsep;   /* never compare against NULL */
#endif
    if (!sep) return 0;
    if (sep == exe) sep++;              /* the root itself: the dir is "/" */
    *sep       = '\0';
    size_t len = strlen(exe);
    if (len + 1 > cap) return 0;
    memcpy(dst, exe, len + 1);
    return 1;
}
