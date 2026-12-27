// SPDX-License-Identifier: GPL-2.0-or-later
// macOS's clock, in nanoseconds, and address type for the drivers' host tests.
#pragma once
#include <stdint.h>
#include <time.h>
typedef uint64_t mach_vm_address_t;
static inline uint64_t mach_absolute_time(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000u + (uint64_t)now.tv_nsec;
}
