// SPDX-License-Identifier: GPL-2.0-or-later
// The two thread calls and their order are onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4,
// drivers/soc/gpu/Sm8750Gpu/adreno830/platform/sm8750/Sm8750BandwidthVotes.cpp (MIT; UPSTREAM).
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <sys/errno.h>
#include "PianoCpuIcc.h"
#include "../include/PianoDdrGears.h"
#include "../PianoPower/CpuIcc.h"
#include "../PianoA830/adreno830/platform/sm8750/Sm8750BandwidthVotes.h"

namespace pianothermal::cpuBus {
namespace {

// linux-sm8750-piano sm8750.dtsi: aop-cmd-db@81c60000 and apps_rsc drv-2.
constexpr uint64_t kCmdDb = 0x81c60000, kDrv2 = 0x16520000;
constexpr uint32_t kDrv2Bytes = 0x10000;

IOMemoryMap *gRsc;
cpuicc::Path gPath;
Peak gPeak;

struct Port {
  IOSimpleLock *state = nullptr;
  IOLock *sending = nullptr;
  thread_call_t soon = nullptr, later = nullptr;
  IOInterruptState irq = 0;   // under state

  uint64_t now() const { return mach_absolute_time(); }
  uint64_t ticks(uint32_t ms) const
  {
    uint64_t t = 0;
    clock_interval_to_absolutetime_interval(ms, kMillisecondScale, &t);
    return t;
  }
  void lock()
  {
    const IOInterruptState was = IOSimpleLockLockDisableInterrupt(state);
    irq = was;
  }
  void unlock() { IOSimpleLockUnlockEnableInterrupt(state, irq); }
  void sendLock() { IOLockLock(sending); }
  void sendUnlock() { IOLockUnlock(sending); }
  uint32_t peak(unsigned cluster) const { return gPeak(cluster); }
  int send(uint32_t peak);
  void enter() { thread_call_enter(soon); }
  void enterAt(uint64_t at) { thread_call_enter_delayed(later, at); }
  void cancel() { thread_call_cancel(later); }
};
using Votes = Sm8750ClusterVotes<Port, 2>;
constinit Port gPort;
constinit Votes gVotes{gPort};
uint32_t gReady, gParkFailures;
int32_t gError;                // why it did not start

IOMemoryMap *map(uint64_t base, uint32_t bytes)
{
  IODeviceMemory *memory = IODeviceMemory::withRange(base, bytes);
  IOMemoryMap *mapped = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (memory) memory->release();
  return mapped;
}

uint32_t read(void *context, uint32_t offset)
{
  const uintptr_t base = reinterpret_cast<uintptr_t>(context);
  uint32_t value;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(value) : "r"(base + offset) : "memory");
  return value;
}

void write(void *context, uint32_t offset, uint32_t value)
{
  const uintptr_t base = reinterpret_cast<uintptr_t>(context);
  __asm__ volatile("str %w0, [%1]" : : "r"(value), "r"(base + offset) : "memory");
  __builtin_arm_dsb(0xf);
}

void delay(void *, unsigned us)
{
  if (us >= 1000) IOSleep(us / 1000);
  else IODelay(us);
}

[[clang::noinline]] int Port::send(uint32_t peak)
{
  const Sm8750RpmhIo io{reinterpret_cast<void *>(uintptr_t(gRsc->getVirtualAddress())), read, write, delay};
  uint32_t maskVotes = 0;
  const auto vote = gPath.request(peak, maskVotes);
  static Sm8750RpmhResult detail;   // one sender (sendLock): off the 384-byte kernel stack
  detail = Sm8750RpmhResult{};
  return Sm8750RpmhCpuIcc(&io, peak ? &vote : nullptr, maskVotes, &detail);
}

void settleCall(thread_call_param_t, thread_call_param_t) { gVotes.settle(); }

bool ready() { return __atomic_load_n(&gReady, __ATOMIC_ACQUIRE) != 0; }

bool allocate()
{
  gRsc = map(kDrv2, kDrv2Bytes);
  gPort.state = IOSimpleLockAlloc();
  gPort.sending = IOLockAlloc();
  // Not in the boot guard's group of thread calls (docs/drivers/thermal.md 18.5): a vote may wait for the RSC.
  gPort.soon = thread_call_allocate_with_options(settleCall, nullptr, THREAD_CALL_PRIORITY_HIGH, THREAD_CALL_OPTIONS_ONCE);
  gPort.later = thread_call_allocate_with_options(settleCall, nullptr, THREAD_CALL_PRIORITY_HIGH, THREAD_CALL_OPTIONS_ONCE);
  if (gRsc && gPort.state && gPort.sending && gPort.soon && gPort.later) return true;
  if (gPort.later) thread_call_free(gPort.later);
  if (gPort.soon) thread_call_free(gPort.soon);
  if (gPort.sending) IOLockFree(gPort.sending);
  if (gPort.state) IOSimpleLockFree(gPort.state);
  if (gRsc) gRsc->release();
  return false;
}

void leaveOutGears()
{
  for (const auto &bcm : gPath.resources) {
    if (bcm.busWidth != Sm8750RpmhMc0BusWidth) continue;
    const PianoDdrGears asked = pianoDdrGears(bcm.addr, bcm.unit, bcm.width);
    uint32_t skip = 0, max = 0;
    Sm8750RpmhDdrLeftOut(&skip, &max);
    if (asked.skip || asked.max)
      IOLog("PianoThermal: DDR gears left out: skip=%u max=%u MHz (piano-ddr-skip=%u piano-ddr-max=%u; 0: none; no gear of this DDR: ignored)\n",
            skip, max, asked.skip, asked.max);
  }
}

}  // namespace

void start(Peak peak)
{
  IOMemoryMap *dbMap = map(kCmdDb, Sm8750CmdDbBytes);
  auto *db = static_cast<Sm8750CmdDb *>(IOMallocData(sizeof(Sm8750CmdDb)));
  int rc = db && dbMap ? 0 : -ENXIO;
  if (!rc) {
    const Sm8750RpmhIo dbIo{reinterpret_cast<void *>(uintptr_t(dbMap->getVirtualAddress())), read, nullptr, nullptr};
    rc = Sm8750CmdDbCopy(&dbIo, db);
    if (!rc) rc = gPath.discover(*db);
  }
  if (db) IOFreeData(db, sizeof(*db));
  if (dbMap) dbMap->release();
  if (!rc && !allocate()) rc = -ENXIO;
  __atomic_store_n(&gError, rc, __ATOMIC_RELAXED);
  if (rc) return;
  leaveOutGears();
  gPeak = peak;
  __atomic_store_n(&gReady, 1u, __ATOMIC_RELEASE);
  if (gVotes.withdraw(Votes::NotStarted, false)) gPort.enter();
}

void need()
{
  if (ready()) gVotes.need();
}

void allow(bool allowed)
{
  if (ready() && gVotes.withdraw(Votes::Heat, !allowed)) gPort.enter();
}

void park()
{
  if (!ready()) return;
  gVotes.withdraw(Votes::Sleep, true);
  if (gVotes.settle()) __atomic_fetch_add(&gParkFailures, 1u, __ATOMIC_RELAXED);
}

void resume()
{
  if (ready() && gVotes.withdraw(Votes::Sleep, false)) gPort.enter();
}

Status status()
{
  Status result{};
  result.ready = ready();
  result.error = __atomic_load_n(&gError, __ATOMIC_RELAXED);
  Sm8750RpmhDdrLeftOut(&result.ddrSkipMhz, &result.ddrMaxMhz);
  // The ready publication above acquires the immutable, VCD-sorted path.
  if (!result.ready) return result;
  const auto report = gVotes.report();
  result.requestedKBps = report.wanted;
  result.appliedKBps = report.sent;
  result.changes = report.raised + report.lowered;
  result.failures = report.failed;
  result.parkFailures = __atomic_load_n(&gParkFailures, __ATOMIC_RELAXED);
  result.error = report.error;
  for (const auto &resource : gPath.resources) {
    if (!resource.busWidth) continue;
    auto &bcm = resource.busWidth == 4 ? result.mc0 : result.sh0;
    bcm = {resource.width, resource.unit, resource.peakField(result.appliedKBps)};
  }
  return result;
}

}  // namespace pianothermal::cpuBus
