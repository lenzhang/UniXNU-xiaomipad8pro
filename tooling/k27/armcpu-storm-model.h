// SPDX-License-Identifier: GPL-2.0-or-later
// test-armcpu-idle.py: a GICv3 distributor and the kernel calls of ArmCpu's SPI code, for the host. The code under test follows this
// text in the same file, then armcpu-storm-world.h.
#pragma once
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#define ARMCPU_SMP_SLOTS 8
#define FALSE 0
#define panic(...) (fprintf(stderr, __VA_ARGS__), abort())
typedef int IOReturn;
typedef int boolean_t;
enum { kIOReturnSuccess, kIOReturnNotReady, kIOReturnBadArgument, kIOReturnExclusiveAccess, kIOReturnNoResources, kIOReturnTimeout,
       kIOReturnIOError, kIOReturnNotFound };

// The clock: 24 MHz ticks, moved by the world only.
static constexpr uint64_t kHz = 24000000;
static uint64_t now = kHz;
static constexpr uint64_t ms(uint64_t n) { return n * (kHz / 1000); }
static uint64_t mach_absolute_time() { return now; }
static void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *ticks) { *ticks = ns * 3 / 125; }
static void absolutetime_to_nanoseconds(uint64_t ticks, uint64_t *ns) { *ns = ticks * 125 / 3; }

// The distributor: enable bits through ICENABLER / ISENABLER, the level of every line, one word per other register.
static std::atomic<uint32_t> gEnable[32];
static bool level[1024], deafController;
static std::map<uint32_t, uint32_t> gWords;
static volatile uint8_t gPriority[1024];
static uint64_t gRoute[1024];
static uintptr_t gDist = 0x10000;
static uint32_t armcpu_gic_ready = 1;
static bool enabled(uint32_t id) { return gEnable[id / 32] >> (id % 32) & 1; }
static void write32(uintptr_t base, uint32_t offset, uint32_t value)
{
  assert(base == gDist);
  if (offset >= 0x100 && offset < 0x180) gEnable[(offset - 0x100) / 4] |= value;
  else if (offset >= 0x180 && offset < 0x200) gEnable[(offset - 0x180) / 4] &= ~value;
  else gWords[offset] = value;
}
static uint32_t read32(uintptr_t base, uint32_t offset)
{
  assert(base == gDist);
  if (offset == 4) return 31;
  if (offset >= 0x100 && offset < 0x180) return gEnable[(offset - 0x100) / 4];
  return gWords.count(offset) ? gWords[offset] : 0;
}
static bool waitClear(uintptr_t, uint32_t, uint32_t) { return true; }

// The kernel's calls. One thread call; it runs when the world lets threads run.
typedef void *thread_call_param_t;
struct Call { void (*work)(thread_call_param_t, thread_call_param_t); uint64_t due; bool queued; };
typedef Call *thread_call_t;
static Call gCall;
static thread_call_t thread_call_allocate(void (*work)(thread_call_param_t, thread_call_param_t), void *) { gCall = {work, 0, false}; return &gCall; }
static void thread_call_enter(thread_call_t call) { call->due = now; call->queued = true; }
static void thread_call_enter_delayed(thread_call_t call, uint64_t due) { call->due = due; call->queued = true; }
static thread_local bool gInterrupts = true;
static boolean_t ml_set_interrupts_enabled(boolean_t enable) { const bool was = gInterrupts; gInterrupts = enable; return was; }
struct IOLock { std::mutex m; };
static IOLock *IOLockAlloc() { static IOLock lock; return &lock; }
static void IOLockFree(IOLock *) {}
static void IOLockLock(IOLock *lock) { lock->m.lock(); }
static void IOLockUnlock(IOLock *lock) { lock->m.unlock(); }
static unsigned logged;
static void __attribute__((format(printf, 1, 2))) IOLog(const char *format, ...) { ++logged; assert(gInterrupts && format); }
namespace pianoirqaffinity {
static uint32_t preferred(uint32_t) { return 0; }
static uint64_t route(uint64_t boot, uint32_t, int, uint32_t) { return boot; }
}
static int ml_get_cpu_number(uint32_t) { return 0; }

// What ArmCpu::interrupt uses besides.
static uint64_t gTimerStatsHz, armcpu_irq_long_drains;
static uint64_t armcpu_timer_interrupts, armcpu_ipi_interrupts, armcpu_spi_unhandled;
static uint64_t armcpu_core_spi[8], armcpu_core_empty[8];
static uint32_t armcpu_irq_phase, armcpu_irq_id, armcpu_core_timer[8], armcpu_core_sgi[8], armcpu_spi_unhandled_id;
static uint32_t armcpu_irq_drain_most, armcpu_irq_drain_id;
static bool diagnosePower, gSpiIpi;
static constexpr uint32_t kIpiSpiBase = 1008;
static struct ArmCpuTimerStats { bool pendingAtIdleExit; } gTimerStats[8];
static void recordTimerInterrupt(ArmCpuTimerStats &, bool) {}
static void rtclock_intr(int) {}
static void (*ipi_handler)();
static uint64_t acknowledge();
static void endOfInterrupt(uint32_t id);
struct ArmCpu { unsigned logicalId = 0; void interrupt(); };
