// SPDX-License-Identifier: BSD-2-Clause-Patent
// NativeRamBlock::doUnmap's direct branch (unmap_body.inc, cut from NativeRamBlock.cpp by test_driver.py) against a system sleep in
// concurrent mode: experimentPower's steps on the real DirectAdmission and DataPowerHold, one condition variable per wait channel.
#include "../ConcurrentDirect.h"
#include "../DirectUnmap.h"
#include "../PowerHold.h"
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <map>
#include <mutex>
#include <thread>
using namespace std::chrono_literals;

using IOReturn = int;
using UInt32 = uint32_t;
enum { kIOReturnSuccess, kIOReturnNotReady, THREAD_UNINT };
struct IOBlockStorageDeviceExtent { uint64_t blockStart, blockCount; };
struct IOLock { std::mutex mutex; std::map<const void *, std::condition_variable> channels; };
static void IOLockLock(IOLock *l) { l->mutex.lock(); }
static void IOLockUnlock(IOLock *l) { l->mutex.unlock(); }
static void IOLockSleep(IOLock *l, const void *channel, int)
{
  std::unique_lock<std::mutex> held(l->mutex, std::adopt_lock);
  l->channels[channel].wait(held);
  held.release();
}
static void IOLockWakeup(IOLock *l, const void *channel, bool) { l->channels[channel].notify_all(); }

static std::atomic<unsigned> unmaps{0};
static std::atomic<bool> suspended{false}, unmapInSuspend{false};
static int native_ufs_store_unmap(uint64_t, uint64_t) { ++unmaps; if (suspended) unmapInSuspend = true; return 1; }

struct NativeRamBlock {
  IOLock lock, *gate = &lock, commit, *commitGate = &commit;
  DirectAdmission admission;
  DataPowerHold power;
  uint64_t powerWaits = 0, capacity = 800;
  bool online = true, storeUnmap = true, directFailed = false;
  struct { bool failed() const { return false; } } writeState;
  struct { uint64_t pages = 100; bool active = true, readOnly = false; } overlay;
  struct DirectEnv {
    NativeRamBlock &disk;
    void lock() { IOLockLock(disk.gate); }
    void unlock() { IOLockUnlock(disk.gate); }
    void wait() { IOLockSleep(disk.gate, &disk.admission, THREAD_UNINT); }
    void wake() { IOLockWakeup(disk.gate, &disk.admission, false); }
  };
  IOReturn doUnmap(IOBlockStorageDeviceExtent *extents, UInt32 extentsCount)
  {
    IOLockLock(gate);
#include "unmap_body.inc"
    IOLockUnlock(gate);
    return -1;
  }
  // experimentPower: the fence is closed across the sync, the gate is not held.
  template <class During> void off(During during)
  {
    DirectEnv env{*this};
    struct { bool sync() { return true; } void veto(const char *) {} } store;
    env.lock();
    assert(admission.beginFence(env));
    env.unlock();
    during();
    const bool held = power.off(store, true);
    env.lock();
    admission.held = held;
    suspended = true;
    admission.endFence(env);
    env.unlock();
  }
  void on()
  {
    DirectEnv env{*this};
    env.lock();
    assert(admission.beginFence(env));
    suspended = false;
    admission.held = false;
    power.on();
    admission.endFence(env);
    env.unlock();
  }
};

// Two unmaps, so that neither can keep the other awake or asleep. duringSync: they arrive while the store is being synced.
static bool sleepCycle(bool duringSync)
{
  auto &disk = *new NativeRamBlock;    // a hung thread keeps it
  auto &done = *new std::atomic<unsigned>{0};
  disk.admission.configure(8, true);
  unmaps = 0;
  auto start = [&] {
    for (int i = 0; i < 2; ++i)
      std::thread([&] {
        IOBlockStorageDeviceExtent extent{80, 40};
        if (disk.doUnmap(&extent, 1) == kIOReturnSuccess) ++done;
      }).detach();
    std::this_thread::sleep_for(200ms);
  };
  if (duringSync) disk.off(start);
  else { disk.off([] {}); start(); }
  std::this_thread::sleep_for(200ms);
  if (unmaps || unmapInSuspend) { printf("unmap-suspend: UNMAP sent while the link is suspended\n"); return false; }
  disk.on();
  for (int i = 0; i < 500 && done < 2; ++i) std::this_thread::sleep_for(10ms);
  if (done < 2 || unmaps != 2) { printf("unmap-suspend: %u of 2 unmaps returned after resume\n", done.load()); return false; }
  IOLockLock(disk.gate);
  const bool clean = !disk.admission.waiting && !disk.admission.fenced;
  IOLockUnlock(disk.gate);
  return clean;
}

int main()
{
  const bool before = sleepCycle(false), during = sleepCycle(true);
  printf("unmap-suspend: during sleep %s, during the sync %s\n", before ? "ok" : "FAILED", during ? "ok" : "FAILED");
  return !(before && during);
}
