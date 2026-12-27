// SPDX-License-Identifier: GPL-2.0-or-later
// macOS's clock for the drivers' host tests, in nanoseconds.
#pragma once
#include <stdint.h>
#include <time.h>
static inline uint64_t mach_absolute_time(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000u + (uint64_t)now.tv_nsec;
}
