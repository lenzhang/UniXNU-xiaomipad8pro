/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Playback.h and Sm8750AudioDevice.cpp: one clock from WRITE_DONE to
 * IOAudio2EngineStatus. All host times here are mach_absolute_time ticks. */
#pragma once
#include <stdint.h>

typedef struct {
    uint64_t prime_base, last_done;
} PianoPeriodClock;

static inline uint64_t piano_period_return(PianoPeriodClock *clock, uint64_t received, uint64_t ticks,
                                           uint32_t returned, uint32_t depth)
{
    clock->last_done = received;
    if (returned > depth) return 0;
    const uint64_t base = received - (uint64_t)returned * ticks;
    if (returned == 1 || (int64_t)(base - clock->prime_base) < 0) clock->prime_base = base;
    return clock->prime_base + (uint64_t)depth * ticks;
}

typedef struct {
    uint64_t done, anchor_sample, anchor_host;
    int64_t min_offset;
    int sampled;
} PianoOutputClock;

/* Minimum latency over the wrap rejects delayed doorbells. Correct a
 * quarter of the offset, at most the donor's 250 us per ring wrap. */
#define PIANO_OUTPUT_STEP_NS 250000u
static inline int piano_output_advance(PianoOutputClock *clock, uint32_t frames, uint64_t host,
                                       uint32_t wrap, uint64_t wrap_ticks, int64_t cap,
                                       uint64_t (*absolute)(uint64_t))
{
    const uint64_t before = clock->done;
    clock->done += frames;
    const uint64_t expected = clock->anchor_host + absolute(clock->done - clock->anchor_sample);
    const int64_t offset = (int64_t)(host - expected);
    if (!clock->sampled || offset < clock->min_offset) clock->min_offset = offset;
    clock->sampled = 1;
    if (before / wrap == clock->done / wrap) return 0;
    int64_t adjust = clock->min_offset / 4;
    if (adjust > cap) adjust = cap;
    else if (adjust < -cap) adjust = -cap;
    clock->anchor_sample = clock->done / wrap * wrap;
    clock->anchor_host += wrap_ticks + adjust;
    clock->sampled = 0;
    return 1;
}
