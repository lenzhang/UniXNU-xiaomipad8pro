#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise real k27 timebase functions on the host. Supply a staged XNU tree."""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile


def function(source, name):
    """Extract a top-level definition without the platform-specific headers."""
    match = re.search(r"^(?:static (?:inline )?)?(?:uint\d+_t|bool|void)\n"
                      + name + r"\([^;]*?\n\{.*?^\}", source, re.M | re.S)
    if not match:
        raise ValueError(f"missing definition of {name}")
    return match[0]


STUBS = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NSEC_PER_SEC 1000000000ull
#define USEC_PER_SEC 1000000ull
#define USER_TIMEBASE_NONE 0
#define USER_TIMEBASE_SPEC 1
#define USER_TIMEBASE_NOSPEC 2
#define USER_TIMEBASE_NOSPEC_APPLE 3
#define __probable(x) (x)
#define panic(...) abort()
typedef uint32_t clock_usec_t;
typedef uint64_t clock_sec_t;
struct timebase_freq_t { unsigned long timebase_num, timebase_den; };
static struct { uint32_t numer, denom; } rtclock_timebase_const;
static struct { uint32_t timebase_frequency_hz; } gPEClockFrequencyInfo;
static uint32_t ml_timebase_scale_num, ml_timebase_scale_den;
static uint32_t rtclock_sec_divisor, rtclock_usec_divisor, requested;
static bool PE_parse_boot_argn(const char *key, uint32_t *value, size_t n)
{
    assert(!strcmp(key, "droidvm-timebase-hz") && n == sizeof(*value));
    *value = requested;
    return true;
}
typedef struct {
    uint32_t cpu_decrementer;
    void (*cpu_set_decrementer_func)(uint32_t);
} cpu_data_t;
static cpu_data_t cpu;
static uint64_t programmed;
#define getCpuDatap() (&cpu)
#define ml_get_interrupts_enabled() 0
#define FALSE 0
#define __builtin_arm_wsr64(reg, val) (programmed = (val))
"""

TEST = r"""
/* Ordinary finite deadline path in swift_dispatchEnqueueWithDeadline. */
static uint64_t swift_ticks(uint64_t ns)
{
    uint64_t n = ns * 3;
    uint64_t high = ((__uint128_t)n * 0x0624dd2f1a9fbe77ull) >> 64;
    return (high + ((n - high) >> 1)) >> 6;
}

static void exercise(uint32_t target)
{
    const uint32_t raw = 19200000;
    const bool scaled = target == 24000000;
    const uint32_t hz = scaled ? target : raw;
    requested = target;
    gPEClockFrequencyInfo.timebase_frequency_hz = raw;
    ml_timebase_scale_num = ml_timebase_scale_den = 1;
    droidvm_virtual_timebase();
    assert(gPEClockFrequencyInfo.timebase_frequency_hz == hz);
    assert((user_timebase_type() == USER_TIMEBASE_NONE) == scaled);
    struct timebase_freq_t freq = {hz, 1};
    timebase_callback(&freq);
    assert(rtclock_timebase_const.numer == (scaled ? 125 : 625));
    assert(rtclock_timebase_const.denom == (scaled ? 3 : 12));
    for (uint64_t t = 0; t < 65536; ++t) {
        uint64_t counter = (1ull << 55) + t;
        assert(timebase_from_counter(counter) == (__uint128_t)counter * hz / raw);
        ml_set_decrementer((uint32_t)t);
        assert(programmed == (t * raw + hz - 1) / hz);
        assert(cpu.cpu_decrementer == t);
        assert(swift_ticks(t) == t * 3 / 125);
    }
    ml_set_decrementer(INT32_MAX);
    assert(programmed == ((uint64_t)INT32_MAX * raw + hz - 1) / hz);
    uint64_t ns, period, ticks;
    clock_interval_to_absolutetime_interval(64, 1000000, &period);
    nanoseconds_to_absolutetime(64000000, &ticks);
    assert(period == ticks && period == hz * 64ull / 1000);
    absolutetime_to_nanoseconds(period, &ns);
    assert(ns == 64000000);
    /* CoreAudio uses 3/125 and 125/3 regardless of mach_timebase_info. */
    absolutetime_to_nanoseconds(64000000 * 3 / 125, &ns);
    assert(ns == (scaled ? 64000000 : 80000000));
    assert(period * 125 / 3 == (scaled ? 64000000 : 51200000));
    absolutetime_to_nanoseconds(swift_ticks(101 * NSEC_PER_SEC), &ns);
    assert(ns == (scaled ? 101000000000ull : 126250000000ull));
    clock_sec_t sec;
    clock_usec_t us;
    absolutetime_to_microtime(hz - 1, &sec, &us);
    assert(sec == 0);
    if (scaled) assert(us == 999999);
    printf("arg=%u hz=%u swift_deadline_ns=%llu last_usec=%u%s\n",
           target, hz, (unsigned long long)ns, us, us >= USEC_PER_SEC ? " (unnormalized)" : "");
}
int main(void)
{
    exercise(24000000);
    exercise(0);
    exercise(19200000);
}
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("xnu", type=Path)
    args = parser.parse_args()
    parts = [STUBS]
    for path, names in [
        ("pexpert/arm/pe_identify_machine.c", ["droidvm_virtual_timebase"]),
        ("osfmk/arm64/machine_routines.c", ["user_timebase_type", "timebase_scaled",
                                           "timebase_from_counter", "ml_set_decrementer"]),
        ("osfmk/arm/rtclock.c", ["timebase_callback", "absolutetime_to_microtime",
                                "absolutetime_to_nanoseconds", "nanoseconds_to_absolutetime",
                                "clock_interval_to_absolutetime_interval"]),
    ]:
        source = (args.xnu / path).read_text()
        parts.extend(function(source, name) for name in names)
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / "time.c"
        src.write_text("\n".join([*parts, TEST]))
        binary = src.with_suffix("")
        for flags in [["-O2"], ["-O1", "-fsanitize=address,undefined", "-fno-sanitize-recover=all"]]:
            subprocess.run(["clang", "-std=c11", "-Wall", "-Wextra", "-Werror",
                            *flags, src, "-o", binary], check=True)
            subprocess.run([binary], check=True)


if __name__ == "__main__":
    main()
