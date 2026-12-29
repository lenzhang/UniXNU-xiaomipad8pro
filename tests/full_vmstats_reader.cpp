// SPDX-License-Identifier: GPL-2.0-or-later
// Replay the desktop caller with a newer SDK capacity and the real XNU server.
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

using integer_t = int32_t;
using natural_t = uint32_t;
using mach_msg_type_number_t = uint32_t;
using mach_port_t = int;
using vm_size_t = size_t;
#define CPU_STATE_MAX 4
#include "abi.inc"

extern "C" void host_statistics_init();
extern "C" int host_statistics64_from_user(int, int, host_info64_t, mach_msg_type_number_t *);
constexpr int KERN_SUCCESS = 0;
constexpr uint64_t memory = 1ULL << 30;
constexpr vm_size_t page_size = 16384;
static unsigned released;

static int sysctlbyname(const char *name, void *value, size_t *size, void *, size_t)
{
    assert(!strcmp(name, "hw.memsize") && *size == sizeof(memory));
    memcpy(value, &memory, sizeof(memory));
    return 0;
}

static int mach_host_self() { return 1; }
static int mach_task_self() { return 2; }
static int host_page_size(int, vm_size_t *size) { *size = page_size; return KERN_SUCCESS; }
static void mach_port_deallocate(int task, int host)
{
    assert(task == 2 && host == 1);
    ++released;
}

#define host_statistics64 host_statistics64_from_user
namespace current {
#include "reader.inc"
}

// Model only the extra capacity. No assumptions about fields past word 62.
constexpr auto minimum = HOST_VM_INFO64_REV0_COUNT;
static_assert(minimum == 24);
#undef HOST_VM_INFO64_REV0_COUNT
#define HOST_VM_INFO64_REV0_COUNT minimum
namespace newer {
struct vm_statistics64_data_t : ::vm_statistics64_data_t {
    integer_t extra[104 - sizeof(::vm_statistics64_data_t) / sizeof(integer_t)];
};
static_assert(HOST_VM_INFO64_COUNT == 104);
#include "reader.inc"
}

int main()
{
    host_statistics_init();
    const auto native = current::readRecommendedWorkingSet();
    const auto extended = newer::readRecommendedWorkingSet();
    assert(released == 2);
    constexpr auto expected = memory - 102 * page_size;
    const bool ok = native == expected && extended == expected;
    printf("%s desktop: native=%llu newer=%llu expected=%llu releases=%u\n",
           ok ? "PASS" : "FAIL", native, extended, expected, released);
    return !ok;
}
