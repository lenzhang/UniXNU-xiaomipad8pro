/* SPDX-License-Identifier: MIT */
/* libSystem's clock for the host tests on a host without it (run-host-tests.py links it there). */
#include <chrono>
#include <cstdint>
extern "C" uint64_t mach_absolute_time(void);
uint64_t mach_absolute_time(void)
{
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
