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
static int native_arg = -1;
static bool piano_native_timebase;
static bool PE_parse_boot_argn(const char *key, uint32_t *value, size_t n)
{
    if (!strcmp(key, "piano-native-timebase")) {
        assert(n == sizeof(*value));
        if (native_arg < 0) return false;
        *value = native_arg;
        return true;
    }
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
#define KERNEL_CNTKCTL_EL1 "CNTKCTL_EL1"
#define KERNEL_CNTV_TVAL_EL0 "CNTV_TVAL_EL0"
static uint64_t frequency, mmfr0, control;
static unsigned barriers;
static bool deny_virtual;
static uint64_t read_reg(const char *reg) {
    if (!strcmp(reg, "CNTFRQ_EL0")) return frequency;
    if (!strcmp(reg, "ID_AA64MMFR0_EL1")) return mmfr0;
    assert(!strcmp(reg, KERNEL_CNTKCTL_EL1));
    return control;
}
static void write_reg(const char *reg, uint64_t value) {
    if (!strcmp(reg, KERNEL_CNTV_TVAL_EL0)) programmed = value;
    else {
        assert(!strcmp(reg, KERNEL_CNTKCTL_EL1));
        control = deny_virtual ? value & ~2ull : value;
    }
}
#define __builtin_arm_rsr64 read_reg
#define __builtin_arm_wsr64 write_reg
#define __builtin_arm_isb(scope) (++barriers)
#define os_atomic_min(p,v,order) do { if (*(p) > (v)) *(p) = (v); } while (0)
#define os_atomic_load(p,order) (*(p))
#define os_atomic_store_wide(p,v,order) (*(p) = (v))
static bool commPagePtr;
static uint8_t page_type;
static uint64_t rtclock_base_abstime, page_base, page_sleep;
#define _COMM_PAGE_RW_OFFSET 0
#define _COMM_PAGE_USER_TIMEBASE ((uintptr_t)&page_type)
#define _COMM_PAGE_TIMEBASE_OFFSET ((uintptr_t)&page_base)
#define _COMM_PAGE_CONT_TIMEBASE ((uintptr_t)&page_sleep)
static uint32_t arm64_eventi = 4;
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
static void start(int opt, uint32_t adt, uint32_t cntfrq, uint32_t target, unsigned ecv)
{
    requested = target;
    native_arg = opt;
    frequency = cntfrq;
    gPEClockFrequencyInfo.timebase_frequency_hz = adt;
    ml_timebase_scale_num = ml_timebase_scale_den = 1;
    piano_native_timebase = commPagePtr = deny_virtual = false;
    piano_user_counter = initial_counter_type;
    mmfr0 = (uint64_t)ecv << 60;
    control = 0x100;
    barriers = 0;
    droidvm_virtual_timebase();
    wfe_timeout_init();
    assert((control & 0x14e) == 0x14e);
    commPagePtr = true;
    publish_type();
}

static void check_native(void)
{
    const uint32_t hz = 19200000, legacy = 24000000;
    for (int opt = -1; opt <= 2; ++opt) {
        if (opt == 1) continue;
        start(opt, hz, hz, legacy, 2);
        assert(!piano_native_timebase && !barriers && page_type == 0);
        assert(ml_timebase_scale_num == 5 && ml_timebase_scale_den == 4);
        start(opt, hz, hz, 0, 2);
        assert(!piano_native_timebase && page_type == 1);
    }
    start(1, hz, legacy, legacy, 2);
    assert(!piano_native_timebase && page_type == 0);
    start(1, legacy, legacy, legacy, 2);
    assert(!piano_native_timebase && page_type == 1);
    const uint32_t targets[] = {0, hz, legacy};
    for (unsigned i = 0; i < 3; ++i) {
        for (unsigned ecv = 0; ecv <= 2; ++ecv) {
            start(1, hz, hz, targets[i], ecv);
            assert(piano_native_timebase && barriers == 1 && page_type == (ecv ? 2 : 1));
            assert(ml_timebase_scale_num == 1 && ml_timebase_scale_den == 1);
            assert(gPEClockFrequencyInfo.timebase_frequency_hz == hz);
            struct timebase_freq_t freq = {gPEClockFrequencyInfo.timebase_frequency_hz, 1};
            timebase_callback(&freq);
            assert(rtclock_timebase_const.numer == 625 && rtclock_timebase_const.denom == 12);
            assert((uint64_t)hz * 625 == NSEC_PER_SEC * 12);
            for (unsigned j = 0; j < 1024; ++j) {
                /* The same virtual sample in both ELs, including a negative wake base. */
                uint64_t sample = (j & 1) ? UINT64_MAX - j : j * 19200000ull;
                cpu.cpu_base_timebase = rtclock_base_abstime = 100ull - j * 357ull;
                commpage_update_timebase();
                mach_absolutetime_asleep = j * 987654321ull;
                commpage_update_mach_continuous_time(mach_absolutetime_asleep);
                raw_counter = sample;
                assert(mach_absolute_time() == sample + page_base);
                raw_counter = sample;
                assert(mach_continuous_time() == sample + page_base + page_sleep);
            }
        }
    }
    /* Secondary CPU and wake lose register state. The shared type can only fall. */
    control = mmfr0 = 0;
    wfe_timeout_init();
    assert((control & 2) && page_type == 1 && user_timebase_type() == 1);
    control = 0;
    mmfr0 = 2ull << 60;
    wfe_timeout_init();
    assert((control & 2) && page_type == 1 && user_timebase_type() == 1);
    deny_virtual = true;
    wfe_timeout_init();
    assert(!(control & 2) && page_type == 0 && user_timebase_type() == 0);
    puts("Native clock: legacy controls, ECV, readback and 9216 paired epoch samples passed");
}

int main(void)
{
    check_scales();
    exercise(24000000);
    check_svc();
    exercise(0);
    exercise(19200000);
    check_native();
}
"""


def test_source(xnu):
    traps = (xnu / "osfmk/mach/arm/traps.h").read_text()
    parts = [STUBS, *re.findall(r"^#define MACH_ARM_TRAP_(?:ABS|CONT)TIME\s+.*$", traps, re.M)]
    regs = (xnu / "osfmk/arm64/proc_reg.h").read_text()
    parts.extend(re.findall(r"^#define (?:CNTKCTL_EL1_|ID_AA64MMFR0_EL1_ECV_).*$", regs, re.M))
    caps = (xnu / "osfmk/arm/cpu_capabilities.h").read_text()
    parts.extend(re.findall(r"^#define USER_TIMEBASE_.*$", caps, re.M))
    machine = (xnu / "osfmk/arm64/machine_routines.c").read_text()
    initial = re.search(r"^static uint8_t piano_user_counter = .*?;", machine, re.M)
    if not initial:
        raise ValueError("missing boot CPU counter policy")
    parts.extend([initial[0], initial[0].replace("piano_user_counter", "initial_counter_type")])
    for path, names in [
        ("pexpert/arm/pe_identify_machine.c", ["droidvm_virtual_timebase"]),
        ("osfmk/arm/commpage/commpage.c", ["commpage_limit_user_timebase", "commpage_update_timebase",
                                           "commpage_update_mach_continuous_time"]),
        ("osfmk/arm64/machine_routines.c", ["user_timebase_type", "timebase_scaled",
                                           "timebase_from_counter", "ml_set_decrementer",
                                           "ml_get_timebase", "_enable_timebase_event_stream",
                                           "wfe_timeout_init"]),
        ("osfmk/arm/rtclock.c", ["mach_absolute_time", "timebase_callback", "absolutetime_to_microtime",
                                "absolutetime_to_nanoseconds", "nanoseconds_to_absolutetime",
                                "clock_interval_to_absolutetime_interval"]),
        ("osfmk/kern/clock.c", ["mach_continuous_time"]),
        ("osfmk/arm64/sleh.c", ["handle_mach_absolute_time_trap",
                               "handle_mach_continuous_time_trap", "handle_svc"]),
    ]:
        source = (xnu / path).read_text()
        parts.extend(function(source, name) for name in names)
    page = (xnu / "osfmk/arm/commpage/commpage.c").read_text()
    assignment = re.search(r"^\s*\*.*_COMM_PAGE_USER_TIMEBASE.*? = .*?;", page, re.M)
    if not assignment:
        raise ValueError("missing commpage clock publication")
    parts.append("static void publish_type(void) {" + assignment[0] + "}")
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
