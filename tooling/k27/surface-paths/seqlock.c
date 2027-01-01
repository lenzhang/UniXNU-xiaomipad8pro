// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2027 UniXNU-piano contributors
// The sequence lock of osfmk/kern/recount.c (k27 0234) on real CPUs: one writer, three readers, eight figures that always agree.
// The functions come from the patched file (seqlock.h, cut out by test-k27-surface-paths.py). usage: seqlock MILLISECONDS
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define OS_ALWAYS_INLINE __attribute__((always_inline)) inline
#define __improbable(x) __builtin_expect(!!(x), 0)
#define DMB_ISHST 0xa
#define relaxed __ATOMIC_RELAXED
#define acquire __ATOMIC_ACQUIRE
#define release __ATOMIC_RELEASE
#define os_atomic_load(p, order) __atomic_load_n(p, order)
#define os_atomic_store(p, v, order) __atomic_store_n(p, v, order)
#define os_atomic_thread_fence(order) __atomic_thread_fence(order)
#define assert3u(a, op, b) do { if (!((a) op (b))) { fprintf(stderr, "the count is %u\n", (unsigned)(a)); exit(3); } } while (0)
static void disable_preemption(void) {}
static void enable_preemption(void) {}
static uint32_t hw_wait_while_equals32(uint32_t *p, uint32_t was)
{
    uint32_t v;
    while ((v = __atomic_load_n(p, __ATOMIC_RELAXED)) == was) {}
    return v;
}
#include "seqlock.h"

enum { FIGURES = 8 };
static struct { _Alignas(128) uint32_t count; _Alignas(128) uint64_t figure[FIGURES * 16]; } track;
static atomic_int stop;
static atomic_ulong torn, reads;

static void *reader(void *x)
{
    unsigned long n = 0;
    while (!stop) {
        uint64_t seen[FIGURES];
        uintptr_t on_enter;
        do {
            on_enter = _seqlock_shared_lock(&track.count);
            for (int i = 0; i < FIGURES; ++i) seen[i] = ((volatile uint64_t *)track.figure)[i * 16];
        } while (!_seqlock_shared_try_unlock(&track.count, on_enter));
        for (int i = 1; i < FIGURES; ++i) if (seen[i] != seen[0]) { atomic_fetch_add(&torn, 1); break; }
        ++n;
    }
    atomic_fetch_add(&reads, n);
    return x;
}

int main(int c, char **v)
{
    const long ms = c > 1 ? atol(v[1]) : 1000;
    pthread_t t[3];
    struct timespec a, b;
    unsigned long writes = 0;
    for (int i = 0; i < 3; ++i) pthread_create(&t[i], 0, reader, 0);
    clock_gettime(CLOCK_MONOTONIC, &a);
    do {
        for (int k = 0; k < 1000; ++k, ++writes) {
            _seqlock_excl_lock_relaxed(&track.count);
            _seqlock_excl_commit();
            for (int i = 0; i < FIGURES; ++i) ((volatile uint64_t *)track.figure)[((i * 5) % FIGURES) * 16]++;
            _seqlock_excl_commit();
            _seqlock_excl_unlock_relaxed(&track.count);
            for (volatile int i = 0; i < 20; ++i) {}
        }
        clock_gettime(CLOCK_MONOTONIC, &b);
    } while ((b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000 < ms);
    stop = 1;
    for (int i = 0; i < 3; ++i) pthread_join(t[i], 0);
    printf("%lu changes, %lu reads, %lu torn\n", writes, reads, torn);
    return torn || track.count != (uint32_t)(2 * writes) || !reads;
}
