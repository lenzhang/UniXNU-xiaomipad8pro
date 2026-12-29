// SPDX-License-Identifier: GPL-2.0-or-later
// Link XNU's host.c against deterministic inputs. No Mach calls or live counters.
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef int32_t integer_t, host_flavor_t, kern_return_t, host_t, task_t;
typedef uint32_t natural_t, mach_msg_type_number_t;
#define PRIVATE 1
#define XNU_TARGET_OS_OSX 1
#define CPU_STATE_MAX 4
// The kernel counts pages of 4 KiB and answers in the 16 KiB pages of a process.
#define PAGE_SHIFT 12
#define PAGE_MAX_SHIFT 14
#include "abi.inc"

#define host_statistics test_host_statistics
#define host_statistics64 test_host_statistics64
enum { KERN_SUCCESS, KERN_FAILURE, KERN_INVALID_HOST, KERN_INVALID_ARGUMENT, KERN_NOT_SUPPORTED };
enum { HOST_NULL, HOST };
enum { FALSE, TRUE };
static bool platform;
#define current_task() 1
#define kernel_task 0
#define task_get_platform_binary(task) (platform)
#define task_best_name(task) "reader"
#define task_pid(task) 1
#define os_atomic_load(p, order) (*(p))
// These two definitions allow the same replay against the superseded 0120.
#define os_atomic_inc_orig(p, order) ((*(p))++)
#define TUNABLE(type, name, option, value) static type name = value

#define NSEC_PER_SEC UINT64_C(1000000000)
static uint64_t now = NSEC_PER_SEC, ticks;
#define nanoseconds_to_absolutetime(ns, ptr) (*(ptr) = (ns))
#define mach_continuous_time() now
#define mach_absolute_time() ticks
#define LCK_GRP_DECLARE(name, label) int name
#define LCK_MTX_DECLARE(name, group) bool name
#define lck_mtx_lock(p) do { assert(!*(p)); *(p) = true; } while (0)
#define lck_mtx_unlock(p) do { assert(*(p)); *(p) = false; } while (0)

// Unused non-VM flavors share the dispatch switch and cache table.
enum { CPU_STATE_USER, CPU_STATE_SYSTEM, CPU_STATE_IDLE, CPU_STATE_NICE };
static integer_t avenrun[3], mach_factor[3];
typedef int processor_t;
#define PROCESSOR_NULL 0
static unsigned processor_count;
static processor_t processor_array[1];
#define processor_cpu_load_info(cpu, out) ((void)(cpu))
typedef struct {
    uint64_t task_interrupt_wakeups, task_platform_idle_wakeups;
    uint64_t task_timer_wakeups_bin_1, task_timer_wakeups_bin_2;
    uint64_t total_user, total_system, total_user_time, total_system_time, task_gpu_ns;
    uint64_t task_energy, task_ptime, total_ptime, task_pset_switches, total_pset_switches;
    struct { uint64_t task_gpu_utilisation; } gpu_energy;
} task_power_info_data_t, *task_power_info_t, task_power_info_v2_data_t, *task_power_info_v2_t;
static task_power_info_data_t dead_task_statistics;
#define TASK_POWER_INFO_COUNT (sizeof(task_power_info_data_t) / sizeof(integer_t))
#define TASK_POWER_INFO_V2_COUNT (sizeof(task_power_info_v2_data_t) / sizeof(integer_t))

static unsigned logs, traces, actual, limit, samples;
static char warning[512];
#define vm_log_error(...) do { ++logs; snprintf(warning, sizeof(warning), __VA_ARGS__); } while (0)
#define DTRACE_VM2(event, t1, a, t2, b) do { ++traces; actual = (a); limit = (b); } while (0)

static unsigned vm_page_free_count = 100, vm_page_speculative_count = 7;
static unsigned vm_page_active_count = 200, vm_page_inactive_count = 300;
static unsigned vm_page_wire_count = 400, vm_page_throttled_count = 5, vm_lopage_free_count = 6;
static unsigned vm_page_pageable_internal_count = 40, vm_page_pageable_external_count = 50;
static unsigned vm_page_swapped_count = 71;
uint32_t c_segment_pages_compressed = 72;
#define VM_PAGE_COMPRESSOR_COUNT 73
struct queue { unsigned vpl_count, vpl_internal_count, vpl_external_count; };
static struct queue queues[] = {{3, 1, 2}, {9, 6, 3}};
static struct queue *vm_page_local_q = queues;
#define zpercpu_foreach(q, base) for (struct queue *q = (base); q < queues + 2; ++q)

static uint64_t vm_statistics_zero_fill_count = 0x100000001, vm_statistics_reactivations = 2;
static uint64_t vm_statistics_pageins = 0x200000003, vm_statistics_pageouts = 4;
static uint64_t vm_statistics_faults = 0x300000005, vm_statistics_cow_faults = 6;
static uint64_t vm_statistics_lookups = 7, vm_statistics_hits = 8;
static uint64_t vm_page_purged_count = 0x400000009, vm_page_purgeable_count = 0x10000000a;
static uint64_t vm_statistics_decompressions = 0x50000000b, vm_statistics_compressions = 0x60000000c;
static uint64_t vm_statistics_swapins = 0x70000000d, vm_statistics_swapouts = 0x80000000e;
static uint64_t counter_load(uint64_t *counter)
{
    if (counter == &vm_statistics_zero_fill_count) ++samples;
    return *counter;
}

#include "server.inc"

_Static_assert(HOST_VM_INFO64_REV0_COUNT == 24 && HOST_VM_INFO64_REV1_COUNT == 38 &&
               HOST_VM_INFO64_REV2_COUNT == 40 && HOST_VM_INFO64_REV3_COUNT == 62, "VM64 ABI");
_Static_assert(HOST_VM_INFO_REV0_COUNT == 12 && HOST_VM_INFO_REV1_COUNT == 14 &&
               HOST_VM_INFO_REV2_COUNT == 15, "legacy VM ABI");

// Independent little-endian word images. The non-MTE tag counters are zero.
static const uint32_t full[62] = {
    26, 53, 75, 102, 0x40000000, 0, 0, 0, 0x80000000, 0, 1, 0, 5, 3, 6, 0, 7, 0, 8, 0,
    2, 1, 0x40000002, 1, 0x40000002, 1, 0x80000003, 1, 0xc0000003, 1, 3, 2, 18, 1, 13, 11, 18, 0, 17, 0
};
static const uint32_t legacy[] = {
    26, 53, 75, 102, 0x40000000, 0, 0x80000000, 1, UINT32_MAX, 6, 7, 8,
    0x40000002, UINT32_MAX, 1
};
typedef kern_return_t (*reader_t)(host_t, host_flavor_t, host_info_t, mach_msg_type_number_t *);
static unsigned calls;

static void check(reader_t reader, host_t host, int flavor, unsigned capacity,
                  int status, unsigned words, unsigned free_pages)
{
    // mach_types.defs allows 256 integer_t slots for host_info64_t and 68 for host_info_t.
    _Alignas(8) integer_t out[256];
    memset(out, 0xa5, sizeof(out));
    assert(capacity <= (reader == host_statistics_from_user ? 68 : 256));
    unsigned count = capacity;
    assert(reader(host, flavor, out, &count) == status);
    assert(!host_statistics_lck);
    assert(count == (status == KERN_SUCCESS ? words : capacity));
    if (words) {
        const uint32_t *expected = flavor == HOST_VM_INFO64 ? full : legacy;
        assert((unsigned)out[0] == free_pages);
        assert(!memcmp(out + 1, expected + 1, (words - 1) * sizeof(integer_t)));
    }
    for (unsigned i = words; i < 256; ++i) assert((uint32_t)out[i] == 0xa5a5a5a5);
    ++calls;
}

static void layouts(void)
{
    for (int pass = 0; pass < 2; ++pass) {
        platform = pass;
        unsigned before = samples;
        check(host_statistics64_from_user, HOST_NULL, HOST_VM_INFO64, 104, KERN_INVALID_HOST, 0, 0);
        check(host_statistics_from_user, HOST, HOST_VM_INFO64, 62, KERN_INVALID_ARGUMENT, 0, 0);
        check(host_statistics_from_user, HOST, HOST_VM_INFO, 11, KERN_FAILURE, 0, 0);
        check(host_statistics64_from_user, HOST, HOST_VM_INFO64, 23, KERN_FAILURE, 0, 0);
        check(host_statistics64_from_user, HOST, HOST_VM_INFO64, 0, KERN_FAILURE, 0, 0);
        check(host_statistics_from_user, HOST, HOST_VM_INFO, 0, KERN_FAILURE, 0, 0);
        assert(samples == before);
        for (unsigned n = 12; n <= 16; ++n) {
            unsigned words = n < 14 ? 12 : n < 15 ? 14 : 15;
            check(host_statistics_from_user, HOST, HOST_VM_INFO, n, KERN_SUCCESS, words, 26);
            check(host_statistics64_from_user, HOST, HOST_VM_INFO, n, KERN_SUCCESS, words, 26);
        }
        for (unsigned n = 24; n <= 104; ++n) {
            unsigned words = n < 38 ? 24 : n < 40 ? 38 : n < 62 ? 40 : 62;
            check(host_statistics64_from_user, HOST, HOST_VM_INFO64, n, KERN_SUCCESS, words, 26);
        }
    }
}

static bool warnings(void)
{
    platform = true;
    // Six real outliers exceed the former five-log quota. Include a byte count.
    bool ok = true;
    for (unsigned i = 0; i < 6; ++i) {
        unsigned capacity = i == 0 ? sizeof(vm_statistics64_data_t) : 105;
        check(host_statistics64_from_user, HOST, HOST_VM_INFO64, capacity, KERN_SUCCESS, 62, 26);
        char expected[64];
        snprintf(expected, sizeof(expected), "(actual:%u > 104)", capacity);
        if (actual != capacity || limit != 104 || !strstr(warning, expected)) ok = false;
    }
    return ok;
}

static void readers(void)
{
    // Exercise the minimum and maximum quotas. Different capacities with the
    // same revision share a cache. Platform reads must never replace its data.
    const unsigned quotas[] = {HOST_STATISTICS_MIN_REQUESTS, HOST_STATISTICS_MAX_REQUESTS};
    for (unsigned window = 0; window < 2; ++window) {
        unsigned quota = quotas[window];
        ticks = quota - HOST_STATISTICS_MIN_REQUESTS;
        now += host_statistics_time_window;
        unsigned before = samples;
        for (unsigned i = 1; i <= 104; ++i) {
            vm_page_free_count = 4 * i;
            platform = false;
            unsigned cached = (i > quota ? quota : i) + 1;   // and the 7 speculative pages
            check(host_statistics64_from_user, HOST, HOST_VM_INFO64, i % 2 ? 104 : 62,
                  KERN_SUCCESS, 62, cached);
            check(host_statistics64_from_user, HOST, HOST_VM_INFO64, 39, KERN_SUCCESS, 38, cached);
            check(host_statistics_from_user, HOST, HOST_VM_INFO, 15, KERN_SUCCESS, 15, cached);
            platform = true;
            check(host_statistics64_from_user, HOST, HOST_VM_INFO64, 104, KERN_SUCCESS, 62, i + 1);
        }
        assert(samples - before == 3 * quota + 104);
    }
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    host_statistics_init();
    assert(host_statistics_time_window == NSEC_PER_SEC);
    bool ok = true;
    unsigned expected = 0;
    if (!strcmp(argv[1], "layouts")) layouts();
    else if (!strcmp(argv[1], "warnings")) { ok = warnings(); expected = 6; }
    else if (!strcmp(argv[1], "readers")) readers();
    else return 2;
    ok = ok && logs == expected && traces == expected;
    printf("%s %s: calls=%u fresh=%u logs=%u traces=%u last=%u/%u\n",
           ok ? "PASS" : "FAIL", argv[1], calls, samples, logs, traces, actual, limit);
    return !ok;
}
