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
    uint64_t cpu_base_timebase;
    uint32_t cpu_decrementer;
    void (*cpu_set_decrementer_func)(uint32_t);
} cpu_data_t;
static cpu_data_t cpu;
static uint64_t programmed;
#define getCpuDatap() (&cpu)
#define ml_get_interrupts_enabled() 0
#define FALSE 0
#define os_compiler_barrier() __asm__ volatile("" ::: "memory")
static uint64_t raw_counter, mach_absolutetime_asleep;
static unsigned reads;
static uint64_t ml_get_hwclock(void);
#define OSMemoryBarrier() os_compiler_barrier()

/* Simulate the SVC dispatch environment. No vector, AST or hardware execution. */
typedef struct { uint64_t x[1]; int trap; } arm_saved_state_t;
static struct { int iotier_override, syscalls_mach, syscalls_unix; } thr;
typedef __typeof__(&thr) thread_t;
static unsigned traces, creds, generic, unix_calls;
#define PLATFORM_SYSCALL_TRAP_NO 0x80000000u
#define THROTTLE_LEVEL_NONE (-1)
#define get_saved_state_svc_number(s) ((s)->trap)
#define saved_state64(s) (s)
#define current_thread() (&thr)
#define syscall_trace(s) (++traces)
#define platform_syscall(s) abort()
#define current_cached_proc_cred_update() (++creds)
#define mach_syscall(s) (++generic)
#define get_bsdthreadtask_info(t) ((struct proc *)(void *)(t))
#define unix_syscall(s,t,p) (++unix_calls)
#define ARM64_BOARD_CONFIG_BCM2837 1
#define KERNEL_CNTV_TVAL_EL0 "CNTV_TVAL_EL0"
static void write_reg(const char *reg, uint64_t value) {
    assert(!strcmp(reg, KERNEL_CNTV_TVAL_EL0));
    programmed = value;
}
#define __builtin_arm_wsr64 write_reg
"""

TEST = r"""
static uint64_t ml_get_hwclock(void)
{
    /* Model a sleep-base update during the first hardware read. */
    if (++reads == 1) cpu.cpu_base_timebase += 17;
    return timebase_from_counter(raw_counter++);
}

static void check_svc(void)
{
    arm_saved_state_t s = {.trap = -3};
    cpu.cpu_base_timebase = 100;
    raw_counter = 19;
    thr.iotier_override = 5;
    handle_svc(&s);
    assert(reads == 2 && s.x[0] == 117 + 25 && thr.iotier_override == THROTTLE_LEVEL_NONE);
    mach_absolutetime_asleep = 500;
    s.trap = -4;
    handle_svc(&s);
    assert(reads == 3 && s.x[0] == 117 + 26 + 500);
    assert(!generic && !unix_calls && !thr.syscalls_mach && !thr.syscalls_unix);
    s.trap = -31;
    handle_svc(&s);
    s.trap = 20;
    handle_svc(&s);
    assert(generic == 1 && unix_calls == 1 && thr.syscalls_mach == 1 && thr.syscalls_unix == 1);
    assert(traces == 4 && creds == 4);
    puts("SVC dispatch: -3/-4, epoch retry and Mach/Unix controls passed");
}

/* Ordinary finite deadline path in swift_dispatchEnqueueWithDeadline. */
static uint64_t swift_ticks(uint64_t ns)
{
    uint64_t n = ns * 3;
    uint64_t high = ((__uint128_t)n * 0x0624dd2f1a9fbe77ull) >> 64;
    return (high + ((n - high) >> 1)) >> 6;
}

/* The first overflowing product is far below the last valid scaled time.
 * Check both boundaries and the original unsigned wrap semantics. */
static void check_scales(void)
{
    const uint32_t ratios[][2] = {{5, 4}, {1, 1}, {5, 3}, {3, 4}, {4, 5}, {25, 16}};
    const uint64_t centers[] = {0, UINT64_MAX / 5, UINT64_MAX / 5 * 4,
                                1ull << 63, UINT64_MAX};
    for (size_t i = 0; i < sizeof(ratios) / sizeof(*ratios); ++i) {
        uint32_t n = ml_timebase_scale_num = ratios[i][0];
        uint32_t d = ml_timebase_scale_den = ratios[i][1];
        for (size_t j = 0; j < sizeof(centers) / sizeof(*centers); ++j) {
            for (unsigned k = 0; k <= 64; ++k) {
                uint64_t c = centers[j] + k - 32;
                assert(timebase_from_counter(c) == (uint64_t)((__uint128_t)c * n / d));
            }
        }
    }
    puts("6 counter ratios x 325 boundary cases passed");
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
    assert(user_timebase_type() == (scaled ? USER_TIMEBASE_NONE : USER_TIMEBASE_SPEC));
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
    for (uint64_t t = 0; t < hz; ++t) {
        absolutetime_to_microtime(7ull * hz + t, &sec, &us);
        assert(sec == 7 && us == t * USEC_PER_SEC / hz);
    }
    assert(us == 999999);
    printf("arg=%u hz=%u swift_deadline_ns=%llu last_usec=%u\n",
           target, hz, (unsigned long long)ns, us);
}

int main(void)
{
    check_scales();
    exercise(24000000);
    check_svc();
    exercise(0);
    exercise(19200000);
}
"""


def test_source(xnu):
    traps = (xnu / "osfmk/mach/arm/traps.h").read_text()
    parts = [STUBS, *re.findall(r"^#define MACH_ARM_TRAP_(?:ABS|CONT)TIME\s+.*$", traps, re.M)]
    caps = (xnu / "osfmk/arm/cpu_capabilities.h").read_text()
    parts.extend(re.findall(r"^#define USER_TIMEBASE_.*$", caps, re.M))
    for path, names in [
        ("pexpert/arm/pe_identify_machine.c", ["droidvm_virtual_timebase"]),
        ("osfmk/arm64/machine_routines.c", ["user_timebase_type", "timebase_scaled",
                                           "timebase_from_counter", "ml_set_decrementer",
                                           "ml_get_timebase"]),
        ("osfmk/arm/rtclock.c", ["mach_absolute_time", "timebase_callback", "absolutetime_to_microtime",
                                "absolutetime_to_nanoseconds", "nanoseconds_to_absolutetime",
                                "clock_interval_to_absolutetime_interval"]),
        ("osfmk/kern/clock.c", ["mach_continuous_time"]),
        ("osfmk/arm64/sleh.c", ["handle_mach_absolute_time_trap",
                               "handle_mach_continuous_time_trap", "handle_svc"]),
    ]:
        source = (xnu / path).read_text()
        parts.extend(function(source, name) for name in names)
    return "\n".join([*parts, TEST])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("xnu", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / "time.c"
        src.write_text(test_source(args.xnu))
        binary = src.with_suffix("")
        for flags in [["-O2"], ["-O1", "-fsanitize=address,undefined", "-fno-sanitize-recover=all"]]:
            subprocess.run(["clang", "-std=c11", "-Wall", "-Wextra", "-Werror",
                            *flags, src, "-o", binary], check=True)
            subprocess.run([binary], check=True)


if __name__ == "__main__":
    main()
