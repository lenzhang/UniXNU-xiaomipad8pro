// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Adapted from onepluspad-2pro-macos e96b233 and f49481a2, drivers/soc/thermal/SchedulerCallbacks.inc.
// Included in PianoThermal.cpp's anonymous namespace after topology and lease state.
using schedutil::FastRequest;
using schedutil::ThreadLoad;
using CallbackScope = schedutil::CallbackGate::CallbackScope;

struct FcLock {
  IOSimpleLock *raw = nullptr;
  bool tryLock() { return IOSimpleLockTryLock(raw); }
  void unlock() { IOSimpleLockUnlock(raw); }
  IOInterruptState lockDisableInterrupt() { return IOSimpleLockLockDisableInterrupt(raw); }
  void unlockEnableInterrupt(IOInterruptState irq) { IOSimpleLockUnlockEnableInterrupt(raw, irq); }
};

struct SchedDomain {
  FcLock lock;
  const scmi::Domain *table = nullptr;
  scmi::FastChannel *set = nullptr;
  uint64_t mask = 0;
  unsigned current = 0;
  bool changed = false;
  bool idleSinceUpdate = true;
  schedutil::Policy policy;

  uint32_t currentKhz() const { return table->levels[current].khz; }
  uint32_t maxKhz() const { return table->levels[table->count - 1].khz; }
};

struct Scheduler {
  uint64_t base = 0, halfLife = 0;
  schedutil::CoreLoad cores[kMaxCpus]{};
  SchedDomain domains[kDomains]{};
  struct sched_perfcontrol_callbacks callbacks{};
  bool registered = false;
  bool inherited = false;
};

schedutil::CallbackGate gGate;
Scheduler *gScheduler;  // valid only inside an admitted scope
uint32_t gFcReady, gSchedutil;
uint64_t gCswUpdates, gQuantumUpdates, gFcChanges, gSaturatedSnaps;   // gSaturatedSnaps: poll decisions on the curve's top rung

ThreadLoad *threadLoad(struct perfcontrol_thread_data *thread)
{
  return thread && thread->perfctl_class != PERFCONTROL_CLASS_IDLE ?
      static_cast<ThreadLoad *>(thread->perfctl_state) : nullptr;
}

bool interactiveFloorEligible(const struct perfcontrol_thread_data *thread)
{
  return thread && thread->perfctl_class != PERFCONTROL_CLASS_IDLE &&
      thread->perfctl_class != PERFCONTROL_CLASS_BACKGROUND &&
      thread->perfctl_class != PERFCONTROL_CLASS_UTILITY;
}

// The poll refresh and both callbacks make the same sugov_hold_freq decision.
// A fully idle domain can immediately release a boost or a stale floor.
// Each core's demand carries its saturation floor (Schedutil.h saturationFloorKhz); topRung: a core of the domain is on the
// curve's top rung (run >= one half-life).
unsigned schedTarget(const Scheduler &sched, const SchedDomain &ds, const schedutil::Policy &policy, uint64_t now,
                     bool *topRung = nullptr)
{
  uint32_t peak = 0;
  bool active = false, top = false;
  for (uint64_t m = ds.mask; m; m &= m - 1) {
    const auto &core = sched.cores[__builtin_ctzll(m)];
    active |= core.running;
    const auto khz = core.demandKhz(now, sched.halfLife, ds.currentKhz(), ds.maxKhz(), policy.ordinaryPermille);
    if (khz > peak) peak = khz;
    top |= core.saturationKhz(now, sched.halfLife, ds.maxKhz()) >= ds.maxKhz();
  }
  if (topRung) *topRung = top;
  const unsigned demand = scmi::slowestAtLeast(*ds.table, peak);
  return policy.target(demand, ds.current, active && !ds.idleSinceUpdate);
}

void schedulerEvent(FastRequest request, uint32_t cpu, uint64_t stamp, ThreadLoad *off, ThreadLoad *on,
                    bool floorEligible)
{
  CallbackScope scope(gGate);
  if (!scope.admitted || cpu >= kMaxCpus || stamp <= gScheduler->base) return;
  auto &sched = *gScheduler;
  const uint64_t bit = uint64_t(1) << cpu;
  for (auto &ds : sched.domains) {
    if (!(ds.mask & bit)) continue;
    schedutil::withWriter(ds.lock, request, [&] {
      if (request == FastRequest::Demand) {
        const uint32_t scale = uint32_t(uint64_t(ds.currentKhz()) * schedutil::kUtilOne / ds.maxKhz());
        sched.cores[cpu].contextSwitch(stamp, sched.halfLife, off, on, scale, floorEligible);
        if (!on) ds.idleSinceUpdate = true;
        __atomic_fetch_add(&gCswUpdates, 1ull, __ATOMIC_RELAXED);
      } else {
        __atomic_fetch_add(&gQuantumUpdates, 1ull, __ATOMIC_RELAXED);
      }
      // The poll owns the channel during policy changes and firmware
      // transactions. Continue tracking handoffs while writes are paused.
      if (!ds.policy.enabled || !__atomic_load_n(&gSchedutil, __ATOMIC_ACQUIRE)) return;
      const uint64_t us = scmiNowUs(nullptr);
      auto &fc = *ds.set;
      if (fc.wrote && us >= fc.lastWriteUs && us - fc.lastWriteUs < fc.rateLimitUs) return;
      const unsigned target = schedTarget(sched, ds, ds.policy, stamp);
      if (request == FastRequest::Demand) ds.idleSinceUpdate = false;
      if (!ds.policy.permits(request, target, ds.current, gPerfMax.pending())) return;
      if (scmi::fastLevelSet(fc, *ds.table, target, us)) {
        fc.lastWriteUs = scmiNowUs(nullptr);  // space from the completed doorbell
        ds.current = target;
        ds.changed = true;
        __atomic_fetch_add(&gFcChanges, 1ull, __ATOMIC_RELAXED);
      }
    });
    return;
  }
}

void contextSwitch(perfcontrol_event, uint32_t cpu, uint64_t stamp, uint32_t,
                   struct perfcontrol_thread_data *off, struct perfcontrol_thread_data *on,
                   struct perfcontrol_cpu_counters *, uint64_t *)
{
  schedulerEvent(FastRequest::Demand, cpu, stamp, threadLoad(off), threadLoad(on), interactiveFloorEligible(on));
}

void stateUpdate(perfcontrol_event event, uint32_t cpu, uint64_t stamp, uint32_t,
                 struct perfcontrol_thread_data *thread, uint64_t *)
{
  if (event == QUANTUM_EXPIRY && threadLoad(thread))
    schedulerEvent(FastRequest::RiseOnly, cpu, stamp, nullptr, nullptr, false);
}

void inheritRecommendation(bool inherit)
{
  // XNU maps THREAD_QOS_UTILITY / THREAD_QOS_BACKGROUND to these classes.
  // Passing the raw QoS enum to this KPI panics on AMP.
  sched_perfcontrol_inherit_recommendation_from_tg(PERFCONTROL_CLASS_UTILITY, inherit);
  sched_perfcontrol_inherit_recommendation_from_tg(PERFCONTROL_CLASS_BACKGROUND, inherit);
}

void registerPerfcontrol(Scheduler &sched, bool enabled)
{
  sched.callbacks.version = SCHED_PERFCONTROL_CALLBACKS_VERSION_5;
  sched.callbacks.csw = contextSwitch;
  sched.callbacks.state_update = stateUpdate;
  gScheduler = &sched;
  sched.registered = true;
  __atomic_store_n(&gSchedutil, unsigned(enabled), __ATOMIC_RELEASE);
  gGate.open();
  sched_perfcontrol_register_callbacks(&sched.callbacks, sizeof(ThreadLoad));
  __atomic_store_n(&gFcReady, 1u, __ATOMIC_RELEASE);
}

// A completed disable or maximum request excludes writers that passed
// their final policy check before the sysctl changed.
void synchronizeWriters()
{
  for (auto &ds : gScheduler->domains) schedutil::withWriter(ds.lock, FastRequest::Demand, [] {});
}

void unregisterPerfcontrol(Scheduler &sched)
{
  if (sched.registered) {
    gGate.close();
    __atomic_store_n(&gSchedutil, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gFcReady, 0u, __ATOMIC_RELEASE);
    sched_perfcontrol_register_callbacks(nullptr, 0);
    // Cross the IRQ-masked callback pointer loads, then drain even the
    // secondaries that could schedule before accepting their first IPI.
    cpu_broadcast_xcall_simple(FALSE, [](void *) {}, nullptr);
    while (!gGate.drained()) IOSleep(1);
    __atomic_store_n(&gSchedutil, 0u, __ATOMIC_RELEASE);
    gScheduler = nullptr;
    sched.registered = false;
  }
  if (sched.inherited) {
    inheritRecommendation(false);
    sched.inherited = false;
  }
}
