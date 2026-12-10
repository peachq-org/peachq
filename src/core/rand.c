// SPDX-FileCopyrightText: 2025-2026 TimeStored Ltd
// SPDX-License-Identifier: BUSL-1.1
/* SplitMix64, counter-based (see rand.h).  The epoch is what lets a seed REACH a
 * counter the seeding thread does not own: a thread with a stale epoch rederives
 * its counter from the current seed on its next draw.  Reproducibility is the
 * seeding thread's alone; the others are keyed by a monotonically increasing
 * stream id, because two threads handed the SAME counter would draw alike. */
#include "core/rand.h"

static __thread uint64_t rng_ctr;
static __thread uint32_t rng_epoch; /* 0 = this thread has no counter yet */

static _Atomic(int64_t) seed_word;    /* 0 until seeded: the rayforce binary never seeds */
static _Atomic(uint32_t) seed_epoch = 1;
static _Atomic(uint64_t) seed_stream = 1;

void ray_rand_seed(int64_t n) {
    seed_word = n;
    rng_ctr = (uint64_t)n;
    rng_epoch = ++seed_epoch;
}

static void rand_sync(void) {
    uint32_t e = seed_epoch;
    if (RAY_UNLIKELY(rng_epoch != e)) {
        rng_ctr = ray_rand_at((uint64_t)seed_word, seed_stream++);
        rng_epoch = e;
    }
}

int64_t ray_rand_state(void) {
    rand_sync();
    return (int64_t)rng_ctr;
}

uint64_t ray_rand_take(int64_t n) {
    rand_sync();
    uint64_t c = rng_ctr;
    rng_ctr = c + (uint64_t)n * RAY_RAND_GAMMA;
    return c;
}

uint64_t ray_rand_u64(void) { return ray_rand_at(ray_rand_take(1), 0); }

uint64_t ray_rand_below(uint64_t m) { return ray_rand_below_at(ray_rand_take(1), 0, m); }
