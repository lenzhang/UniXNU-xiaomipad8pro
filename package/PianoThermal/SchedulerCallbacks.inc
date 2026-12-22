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
  unsigned index = 0;        // the domain's own, for gPd
  unsigned current = 0;
  bool changed = false;
  bool idleSinceUpdate = true;
  schedutil::Policy policy;
  // The level as accounted, and the time at each one, while the callbacks move it (since: 0 while the worker does): the worker takes
  // them over at its next pass, whenever that is, and machdep.piano_cpufreq_state adds them. mach_absolute_time units.
  uint64_t since = 0, levelTime[scmi::kMaxLevels]{};
  unsigned accounted = 0;
  uint32_t moves = 0;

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
schedutil::LoadArm gLoadArm;
uint32_t gLoadKicks;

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
    bool loaded = false;
    schedutil::withWriter(ds.lock, request, [&] {
      if (request == FastRequest::Demand) {
        const uint32_t scale = uint32_t(uint64_t(ds.currentKhz()) * schedutil::kUtilOne / ds.maxKhz());
        sched.cores[cpu].contextSwitch(stamp, sched.halfLife, off, on, scale, floorEligible);
        if (!on) ds.idleSinceUpdate = true;
        __atomic_fetch_add(&gCswUpdates, 1ull, __ATOMIC_RELAXED);
      } else {
        __atomic_fetch_add(&gQuantumUpdates, 1ull, __ATOMIC_RELAXED);
      }
      const auto &core = sched.cores[cpu];
      loaded = gLoadArm.armed() && core.running && gLoadArm.fire(core.busyPermille(stamp, sched.halfLife));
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
        if (stamp > ds.since) {
          ds.levelTime[ds.accounted] += stamp - ds.since;
          ds.since = stamp;
        }
        ds.current = ds.accounted = target;
        ds.changed = true;
        ++ds.moves;
        __atomic_store_n(&gPd[ds.index].set, target, __ATOMIC_RELAXED);
        __atomic_fetch_add(&gFcChanges, 1ull, __ATOMIC_RELAXED);
      }
    });
    // The wake-up takes the scheduler's locks: only here, with the domain's released. Neither callout holds a thread or run queue
    // lock (thread_dispatch calls the switch callout first; thread_quantum_expire has dropped its own by then).
    if (loaded) {
      __atomic_fetch_add(&gLoadKicks, 1u, __ATOMIC_RELAXED);
      irq::hookKick();
    }
    return;
  }
}

// Every core's load now, from the scheduler's own switches: per core into gCpus[].busy, the busiest of each domain and of all.
// The worker's own short passes are in it.
[[clang::noinline]] uint32_t schedBusy(const Scheduler &sched, int32_t (&busy)[kDomains])
{
  uint32_t busiest = 0;
  for (unsigned d = 0; d < kDomains; ++d) {
    busy[d] = 0;
    auto &ds = const_cast<SchedDomain &>(sched.domains[d]);
    schedutil::withWriter(ds.lock, FastRequest::Demand, [&] {
      const uint64_t now = mach_absolute_time();
      for (unsigned i = 0; i < gCpuCount; ++i) {
        if (gCpus[i].domain != d || gCpus[i].id >= kMaxCpus) continue;
        gCpus[i].busy = int32_t(sched.cores[gCpus[i].id].busyPermille(now, sched.halfLife));
        if (gCpus[i].busy > busy[d]) busy[d] = gCpus[i].busy;
      }
    });
    if (uint32_t(busy[d]) > busiest) busiest = uint32_t(busy[d]);
  }
  return busiest;
}

// For machdep.piano_cpufreq_state: ns at each level since boot, up to now, of a domain whose level the callbacks move. False
// without them (the worker's own figures are exact then).
[[clang::noinline]] bool schedResidency(unsigned d, uint64_t *ns)
{
  CallbackScope scope(gGate);
  if (!scope.admitted) return false;
  auto &ds = gScheduler->domains[d];
  bool live = false;
  schedutil::withWriter(ds.lock, FastRequest::Demand, [&] {
    live = ds.since != 0;
    if (!live) return;
    const uint64_t now = mach_absolute_time();
    for (unsigned i = 0; i < ds.table->count; ++i) {
      uint64_t extra = 0;
      absolutetime_to_nanoseconds(ds.levelTime[i] + (i == ds.accounted && now > ds.since ? now - ds.since : 0), &extra);
      ns[i] = gPd[d].totalNs[i] + extra;
    }
  });
  return live;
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
