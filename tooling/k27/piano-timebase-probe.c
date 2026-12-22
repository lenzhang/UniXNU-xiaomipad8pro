// SPDX-License-Identifier: GPL-2.0-or-later
// SM8750 k273 probe for the installed 24 MHz Mach clock. A reference file
// must come from an earlier run on the same awake boot.
#include <errno.h>
#include <inttypes.h>
#include <mach/mach_time.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const uint64_t counter_hz = 19200000;
static const uint64_t bracket_samples = 10000;

struct offset {
    int64_t lo, hi;
};

static uint64_t raw_counter(void)
{
    uint64_t value;
    __asm__ volatile("isb\n\tmrs %0, CNTVCT_EL0\n\tisb" : "=r"(value) :: "memory");
    return value;
}

static uint64_t mach_ticks(uint64_t count)
{
    return count + (count >> 2);
}

static bool reference_matches(FILE *reference, const char *clock, struct offset offset)
{
    char line[256], name[32];
    struct offset saved;
    if (!fgets(line, sizeof(line), reference) ||
        sscanf(line, "%31s %" SCNd64 " %" SCNd64, name, &saved.lo, &saved.hi) != 3 ||
        strcmp(name, clock) || saved.lo > saved.hi) {
        fprintf(stderr, "%s: invalid reference row\n", clock);
        return false;
    }
    // Each phase brackets the possible offset. Allow one 24 MHz tick for
    // comparison after quantizing samples from the 19.2 MHz counter.
    if ((__int128)saved.lo > (__int128)offset.hi + 1 ||
        (__int128)offset.lo > (__int128)saved.hi + 1) {
        fprintf(stderr, "%s: candidate and reference offsets differ\n", clock);
        return false;
    }
    return true;
}

static bool probe(const char *name, uint64_t (*read_clock)(void), uint64_t count, FILE *reference)
{
    uint64_t previous = read_clock();
    const uint64_t start = raw_counter();
    for (uint64_t i = 0; i < count; ++i) {
        const uint64_t value = read_clock();
        if (value < previous) {
            fprintf(stderr, "%s: clock went backwards at read %" PRIu64 "\n", name, i);
            return false;
        }
        previous = value;
    }
    const uint64_t end = raw_counter();
    if (end <= start) {
        fprintf(stderr, "%s: throughput interval did not advance\n", name);
        return false;
    }

    struct offset offset = {INT64_MIN, INT64_MAX};
    uint64_t widest_bracket = 0;
    for (uint64_t i = 0; i < bracket_samples; ++i) {
        const uint64_t before = raw_counter();
        const uint64_t value = read_clock();
        const uint64_t after = raw_counter();
        if (after < before || value < previous) {
            fprintf(stderr, "%s: raw or Mach clock went backwards in the offset samples\n", name);
            return false;
        }
        previous = value;
        // The epoch can be a negative offset, represented modulo 2^64 in XNU.
        const int64_t lo = (int64_t)(value - mach_ticks(after));
        const int64_t hi = (int64_t)(value - mach_ticks(before));
        if (lo > offset.lo) offset.lo = lo;
        if (hi < offset.hi) offset.hi = hi;
        if (after - before > widest_bracket) widest_bracket = after - before;
    }
    if (offset.lo > offset.hi) {
        fprintf(stderr, "%s: inconsistent Mach-to-counter offset within this run\n", name);
        return false;
    }
    const double ns = (double)(end - start) * (1e9 / counter_hz);
    printf("%s %" PRId64 " %" PRId64 " reads=%" PRIu64 " reads_per_sec=%.0f ns_per_read=%.2f"
           " bracket_samples=%" PRIu64 " max_bracket_ns=%.0f monotonic=yes\n",
           name, offset.lo, offset.hi, count, (double)count * 1e9 / ns, ns / count,
           bracket_samples, widest_bracket * (1e9 / counter_hz));
    return !reference || reference_matches(reference, name, offset);
}

int main(int argc, char **argv)
{
    uint64_t count = 10000000;
    if (argc > 1) {
        char *end;
        errno = 0;
        count = strtoull(argv[1], &end, 10);
        if (argc > 3 || !count || argv[1][0] < '0' || argv[1][0] > '9' || *end || errno) {
            fprintf(stderr, "usage: %s [reads [same-boot-reference.txt]]\n", argv[0]);
            return 2;
        }
    }
    mach_timebase_info_data_t tb;
    if (mach_timebase_info(&tb) != KERN_SUCCESS || tb.numer != 125 || tb.denom != 3) {
        fputs("expected the installed 24 MHz Mach timebase (125/3 ns per tick)\n", stderr);
        return 2;
    }
    uint64_t frequency;
    __asm__ volatile("mrs %0, CNTFRQ_EL0" : "=r"(frequency));
    if (frequency != counter_hz) {
        fputs("expected the SM8750 19.2 MHz architected counter\n", stderr);
        return 2;
    }

    FILE *reference = argc == 3 ? fopen(argv[2], "r") : NULL;
    if (argc == 3 && !reference) {
        perror(argv[2]);
        return 2;
    }
    const bool absolute = probe("absolute", mach_absolute_time, count, reference);
    const bool continuous = probe("continuous", mach_continuous_time, count, reference);
    if (reference) fclose(reference);
    return absolute && continuous ? 0 : 1;
}
