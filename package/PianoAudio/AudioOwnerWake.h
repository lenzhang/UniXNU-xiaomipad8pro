// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stdint.h>

/* One owner and several event producers. The kernel wait must be registered
 * before arming. Take the events before draining the inbox or reading intent. */
enum {
    AudioWakeRx = 1u, AudioWakePlay = 2u, AudioWakeControl = 4u,
    AudioWakeState = 8u, AudioWakePm = 16u, AudioWakeDeadline = 32u,
    AudioWakeArmed = 64u, AudioWakeBatch = 128u
};
#define AUDIO_WAKE_INBOX_WATERMARK 40u

/* The deadline returned by the live tick is a full sleep slice, including the
 * two-second slice with both device paths down. Account for work since it was
 * sampled without turning an expired slice into another short poll. */
static inline uint32_t audio_owner_remaining_us(uint32_t delay_us, uint64_t elapsed_us)
{
    return elapsed_us < delay_us ? delay_us - (uint32_t)elapsed_us : 0u;
}

static inline uint32_t audio_owner_take(uint32_t *events)
{
    return __atomic_exchange_n(events, 0u, __ATOMIC_ACQ_REL) & ~(AudioWakeArmed | AudioWakeBatch);
}

static inline void audio_owner_discard_boot_events(uint32_t *events, uint64_t *rx_at_us)
{
    __atomic_store_n(rx_at_us, 0u, __ATOMIC_RELEASE);
    (void)audio_owner_take(events);
}

static inline void audio_owner_service_rx(uint64_t *rx_at_us, uint64_t *max_us, uint64_t (*clock_us)(void *))
{
    const uint64_t rx_at = __atomic_exchange_n(rx_at_us, 0u, __ATOMIC_ACQ_REL);
    if (!rx_at) return;
    const uint64_t gap = clock_us(0) - rx_at;
    if (gap > __atomic_load_n(max_us, __ATOMIC_RELAXED))
        __atomic_store_n(max_us, gap, __ATOMIC_RELAXED);
}

static inline int audio_owner_arm(uint32_t *events, int batch)
{
    uint32_t expected = 0;
    return __atomic_compare_exchange_n(events, &expected, AudioWakeArmed | (batch ? (uint32_t)AudioWakeBatch : 0u),
                                       0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

/* Returns 1 only for the producer that needs to wake the registered waiter.
 * A deferred WRITE_DONE still publishes Rx. A later state or control event
 * can always take the arm even when deferred packets already set that bit. */
static inline int audio_owner_signal(uint32_t *events, uint32_t reason, int may_batch)
{
    uint32_t old = __atomic_load_n(events, __ATOMIC_ACQUIRE);
    for (;;) {
        const int kick = (old & AudioWakeArmed) && !(may_batch && (old & AudioWakeBatch));
        const uint32_t next = (old | reason) & ~(kick ? (uint32_t)AudioWakeArmed : 0u);
        if (__atomic_compare_exchange_n(events, &old, next, 1, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return kick;
    }
}
