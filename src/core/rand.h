// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* rand — THE owner of pseudo-random words: every random draw in the process
 * comes from here, so one seed reaches all of them.  A stream is one 64-bit
 * counter c; its draw k is ray_rand_at(c, k), a pure function of the pair, so
 * a caller that takes n draws may compute them in any order on any thread.
 * Counters are per-thread; the thread that seeds owns the reproducible one. */
#ifndef RAY_CORE_RAND_H
#define RAY_CORE_RAND_H

#include <stdint.h>
#include "core/platform.h" /* RAY_UNLIKELY */

#define RAY_RAND_GAMMA 0x9e3779b97f4a7c15ULL

/* Set the CALLING thread's counter to n and publish n as the seed other
 * threads' counters derive from. */
void ray_rand_seed(int64_t n);
int64_t ray_rand_state(void);                 /* the calling thread's counter */
uint64_t ray_rand_take(int64_t n);            /* the counter, then advanced past n draws */

/* Inline so a fill loop over k compiles to one tight loop. */
static inline uint64_t ray_rand_at(uint64_t c, uint64_t k) {
    uint64_t z = c + (k + 1) * RAY_RAND_GAMMA;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

/* Uniform [0,m), 0 when m=0.  Lemire: the 128-bit product's high word IS the
 * draw; only a low word under (-m)%m biases it.  A rejected draw x redraws from
 * the side stream keyed by x, so draw k stays a pure function of (c, k). */
static inline uint64_t ray_rand_below_at(uint64_t c, uint64_t k, uint64_t m) {
    uint64_t x = ray_rand_at(c, k);
    __uint128_t w = (__uint128_t)x * m;
    if (RAY_UNLIKELY((uint64_t)w < m)) {
        uint64_t t = (0 - m) % m;
        for (uint64_t j = 0; (uint64_t)w < t; j++) w = (__uint128_t)ray_rand_at(x, j) * m;
    }
    return (uint64_t)(w >> 64);
}

uint64_t ray_rand_u64(void);
uint64_t ray_rand_below(uint64_t m);

#endif /* RAY_CORE_RAND_H */
