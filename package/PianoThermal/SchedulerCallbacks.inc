// SPDX-License-Identifier: BSD-2-Clause-Patent
// Input boost window/floor and boostInputNow adapt Snapdragon8Elite-Hackintosh SchedulerCallbacks.inc at 7e83fa0
// (commit cc1ef8e; repository LICENSE MIT, file BSD-2-Clause-Patent). See package/PianoThermal/NOTICE.
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Adapted from onepluspad-2pro-macos e96b233, drivers/soc/thermal/SchedulerCallbacks.inc.
// Origin: yzddmr6/onepluspad-2pro-macos@6b110080, same file (incoming runnable latency).
// Origin: yzddmr6/onepluspad-2pro-macos@8ba1bacd308cd8c9f370867ffa0f331450a854c4, drivers/soc/thermal/SchedulerCallbacks.inc.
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
  schedutil::Policy policy;
  // The level as accounted, and the time at each one, while the callbacks move it (since: 0 while the worker does): the worker takes
  // them over at its next pass, whenever that is, and machdep.piano_cpufreq_state adds them. mach_absolute_time units.
  uint64_t since = 0, levelTime[scmi::kMaxLevels]{};
  unsigned accounted = 0;
  uint32_t moves = 0;
  // The stall watch (StallWatch.inc). safe: the level it falls back to. wanted: the thread's mailbox request in flight, or one that was
  // never answered; the firmware may take it at any moment. held: the watch has the cluster at `level` at the most, last written at
  // `at`, until a pass whose sensors were read later takes it back (cpuPauseScheduler).
  static constexpr unsigned kNone = ~0u;
  unsigned safe = 0, wanted = kNone;
  // Input boost (PianoThermal's HID events): the fastchannel floor and the window's end, in mach time.
  uint64_t inputBoostUntilAbs = 0;
  uint32_t inputBoostFloorKhz = 0;
  struct Held {
    bool on = false;
    unsigned level = 0;
    uint64_t at = 0;
  } held;

  // A delayed callback can carry an event time before the last writer.
  // The doorbell has completed and the writer lock is still held here.
  void finishWrite()
  {
    const uint64_t completed = mach_absolute_time();
    uint64_t ns;
    absolutetime_to_nanoseconds(completed, &ns);
    set->lastWriteUs = ns / 1000;
    if (since) {
      levelTime[accounted] += completed - since;
      since = completed;
    }
  }

  uint32_t currentKhz() const { return table->levels[current].khz; }
  uint32_t maxKhz() const { return table->levels[table->count - 1].khz; }
};

struct Scheduler {
  uint64_t base = 0, halfLife = 0;
  uint64_t inputBoostDurationAbs = 0;   // input boost window (mach time), 0: none
  schedutil::CoreLoad cores[kMaxCpus]{};
  SchedDomain domains[kDomains]{};
  struct sched_perfcontrol_callbacks callbacks{};
  bool registered = false;
  bool inherited = false;
};

schedutil::CallbackGate gGate;
Scheduler *gScheduler;  // valid only inside an admitted scope
uint32_t gFcReady, gSchedutil;
uint64_t gCswUpdates, gQuantumUpdates, gFcChanges, gSaturatedSnaps;   // gSaturatedSnaps: poll decisions at saturation
schedutil::LoadArm gLoadArm;
storage::Floor<kDomains> gVideoFloor;     // independent of HID and storage
storage::Floor<kDomains> gStorageFloor;   // the clock storage asks for (StorageVote.h)
CpuHoldLease gCpuHold;                    // the floor a program asked for (CpuHoldLease.h)
uint32_t gLoadKicks;

ThreadLoad *threadLoad(struct perfcontrol_thread_data *thread)
{
  return thread && thread->perfctl_class != PERFCONTROL_CLASS_IDLE ?
      static_cast<ThreadLoad *>(thread->perfctl_state) : nullptr;
}

// The level a cluster is held at now, 0 none: the fastest at or under the lease's clock, as the sweep's pin.
unsigned cpuHoldLevel(const scmi::Domain &table, uint64_t now)
{
  const uint32_t khz = gCpuHold.khz(now);
  return khz ? scmi::fastestAtMost(table, khz) : 0;
}

// The poll and both callbacks see the same demand. A busy handoff may lower
// the clock as soon as the previous request expires.
unsigned schedTarget(const Scheduler &sched, const SchedDomain &ds, const schedutil::Policy &policy, uint64_t now,
                     bool *saturated = nullptr)
{
  uint32_t peak = 0;
  if (saturated) *saturated = false;
  for (uint64_t m = ds.mask; m; m &= m - 1) {
    const auto &core = sched.cores[__builtin_ctzll(m)];
    const auto khz = core.demandKhz(now, sched.halfLife, ds.currentKhz(), ds.maxKhz(), saturated);
    if (khz > peak) peak = khz;
  }
  unsigned demand = scmi::slowestAtLeast(*ds.table, peak);
  // Use the same HID stamp as the thermal pass. Its sleep reset and
  // overlapping gestures therefore apply to both callers.
  const uint64_t input = __atomic_load_n(&gInputNs, __ATOMIC_ACQUIRE);
  uint64_t ns = 0;
  if (input) absolutetime_to_nanoseconds(now, &ns);
  const bool active = perf::boostRemainingNs(ns, input, gArgs.inputMs) != 0;
  if (const unsigned level = gVideoFloor.level(ds.index); demand < level) demand = level;
  if (const unsigned level = gStorageFloor.level(ds.index, active); demand < level) demand = level;
  // Idle too: here the demand of an idle cluster is 0, and nothing but these floors and the ceiling decides its clock.
  if (const unsigned level = cpuHoldLevel(*ds.table, now); demand < level) demand = level;
  // The input boost's floor holds while its window is open; the policy clamps it under the thermal ceiling.
  if (__atomic_load_n(&ds.inputBoostUntilAbs, __ATOMIC_ACQUIRE) > now) {
    const uint32_t floorKhz = __atomic_load_n(&ds.inputBoostFloorKhz, __ATOMIC_RELAXED);
    if (floorKhz) {
      const unsigned level = scmi::slowestAtLeast(*ds.table, floorKhz);
      if (demand < level) demand = level;
    }
  }
  return policy.target(demand);
}

// Compute a target only after the shared channel becomes available.
template <typename Target>
bool schedCommit(SchedDomain &ds, FastRequest request, Target choose)
{
  // The poll owns the channel during policy changes and firmware
  // transactions. Continue tracking handoffs while writes are paused.
  if (!ds.policy.enabled || !__atomic_load_n(&gSchedutil, __ATOMIC_ACQUIRE)) return false;
  const uint64_t us = scmiNowUs(nullptr);
  auto &fc = *ds.set;
  const unsigned target = choose();
  if (!ds.policy.permits(request, target, ds.current, gPerfMax.pending())) return false;
  const uint32_t limitUs = target > ds.current ? schedutil::upRateLimitUs(*ds.table, fc.rateLimitUs)
                                               : schedutil::downRateLimitUs(*ds.table, fc.rateLimitUs);
  if (fc.wrote && (us < fc.lastWriteUs || us - fc.lastWriteUs < limitUs)) return false;
  if (scmi::fastLevelSet(fc, *ds.table, target, us)) {
    ds.finishWrite();
    ds.current = ds.accounted = target;
    ds.changed = true;
    ++ds.moves;
    __atomic_store_n(&gPd[ds.index].set, target, __ATOMIC_RELAXED);
    __atomic_fetch_add(&gFcChanges, 1ull, __ATOMIC_RELAXED);
    return true;
  }
  return false;
}

// Under the domain's lock: its clock to what its cores and storage ask for now. True when it moved: the caller says so to the
// memory's voter (cpuBus::need) once the lock is free.
bool schedMove(const Scheduler &sched, SchedDomain &ds, FastRequest request, uint64_t stamp)
{
  const bool moved = schedCommit(ds, request, [&] { return schedTarget(sched, ds, ds.policy, stamp); });
  if (moved) {
    auto &updates = request == FastRequest::Demand ? gCswUpdates : gQuantumUpdates;
    __atomic_fetch_add(&updates, 1ull, __ATOMIC_RELAXED);
  }
  return moved;
}

// HID reports, video and storage commands arrive in thread context. They
// can raise a clock, never lower one. Release changes demand only.
inline void raiseToBoost(bool video = false)
{
  CallbackScope scope(gGate);
  if (!scope.admitted || !gScheduler) return;
  for (auto &ds : gScheduler->domains) {
    bool moved = false;
    schedutil::withWriter(ds.lock, FastRequest::Demand, [&] {
      const unsigned floor = video ? gVideoFloor.level(ds.index) : gStorageFloor.level(ds.index, true);
      if (floor > ds.current)
        moved = schedCommit(ds, FastRequest::RiseOnly, [&] { return ds.policy.target(floor); });
    });
    if (moved) cpuBus::need();
  }
}

// The lease began, ended or moved: each cluster to what it asks for now, up or down. An idle cluster has no switch of its own that
// would do it. False when one is not there: a pass has the clocks, the callbacks do not set them, or the last write was just now.
inline bool cpuHoldApply()
{
  CallbackScope scope(gGate);
  if (!scope.admitted || !gScheduler) return false;
  bool there = true;
  for (auto &ds : gScheduler->domains) {
    bool moved = false;
    schedutil::withWriter(ds.lock, FastRequest::Demand, [&] {
      const uint64_t now = mach_absolute_time();
      const auto want = [&] { return schedTarget(*gScheduler, ds, ds.policy, now); };
      moved = schedCommit(ds, FastRequest::Demand, want);
      if (!ds.policy.enabled || (!moved && ds.current != want())) there = false;
    });
    if (moved) cpuBus::need();
  }
  return there;
}

// Immediate sub-millisecond fastchannel ramp on HID events: stamp the input-boost window and push every domain
// straight to its input floor (clamped by the policy ceilings), serialised by the 500 us up-rate limit.
inline void boostInputNow()
{
  CallbackScope scope(gGate);
  if (!scope.admitted || !gScheduler) return;
  const uint64_t duration = __atomic_load_n(&gScheduler->inputBoostDurationAbs, __ATOMIC_ACQUIRE);
  if (!duration) return;
  const uint64_t now = mach_absolute_time();
  for (auto &ds : gScheduler->domains) {
    if (!ds.table || !ds.set || !ds.policy.enabled) continue;
    const uint32_t floorKhz = __atomic_load_n(&ds.inputBoostFloorKhz, __ATOMIC_RELAXED);
    if (!floorKhz) continue;
    schedutil::withWriter(ds.lock, FastRequest::RiseOnly, [&] {
      const uint64_t until = now + duration;
      uint64_t prev = __atomic_load_n(&ds.inputBoostUntilAbs, __ATOMIC_RELAXED);
      while (until > prev && !__atomic_compare_exchange_n(&ds.inputBoostUntilAbs, &prev, until, true, __ATOMIC_RELEASE,
                                                          __ATOMIC_RELAXED)) {
      }
      if (!ds.set->ready()) return;
      const unsigned target = ds.policy.target(scmi::slowestAtLeast(*ds.table, floorKhz));
      if (target > ds.current)
        schedCommit(ds, FastRequest::RiseOnly, [&] { return target; });
    });
  }
}

// The thermal side clears the window when boosts stop being allowed (sysctlBoost 0, skin/battery gate).
inline void clearInputBoost()
{
  CallbackScope scope(gGate);
  if (!scope.admitted || !gScheduler) return;
  for (auto &ds : gScheduler->domains)
    __atomic_store_n(&ds.inputBoostUntilAbs, 0ULL, __ATOMIC_RELEASE);
}

void stallLook(uint64_t stamp, uint32_t cpu);   // StallWatch.inc

void schedulerEvent(FastRequest request, uint32_t cpu, uint64_t stamp, ThreadLoad *off, ThreadLoad *on,
                    uint64_t runnable, bool floorEligible)
{
  CallbackScope scope(gGate);
  if (!scope.admitted || cpu >= kMaxCpus || stamp <= gScheduler->base) return;
  if (gStall.late(stamp)) stallLook(stamp, cpu);   // no pass of the thermal thread within its limit; before any domain's lock
  auto &sched = *gScheduler;
  const uint64_t bit = uint64_t(1) << cpu;
  for (auto &ds : sched.domains) {
    if (!(ds.mask & bit)) continue;
    bool loaded = false, moved = false;
    schedutil::withWriter(ds.lock, request, [&] {
      if (request == FastRequest::Demand) {
        const uint32_t scale = uint32_t(uint64_t(ds.currentKhz()) * schedutil::kUtilOne / ds.maxKhz());
        sched.cores[cpu].contextSwitch(stamp, sched.halfLife, off, on, scale, runnable, floorEligible);
      }
      const auto &core = sched.cores[cpu];
      loaded = gLoadArm.armed() && core.running && gLoadArm.fire(core.busyPermille(stamp, sched.halfLife));
      moved = schedMove(sched, ds, request, stamp);
    });
    // The wake-ups take the scheduler's locks: only here, with the domain's released. Neither callout holds a thread or run queue
    // lock (thread_dispatch calls the switch callout first; thread_quantum_expire has dropped its own by then).
    if (moved) cpuBus::need();   // of two callers the later one reads the last clock
    if (loaded) {
      __atomic_fetch_add(&gLoadKicks, 1u, __ATOMIC_RELAXED);
      gStall.pull(stamp, stall::Pace::load);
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
  ThreadLoad *incoming = threadLoad(on);
  const bool eligible = incoming && on->perfctl_class != PERFCONTROL_CLASS_BACKGROUND &&
                        on->perfctl_class != PERFCONTROL_CLASS_UTILITY;
  schedulerEvent(FastRequest::Demand, cpu, stamp, threadLoad(off), incoming,
                 incoming ? on->scheduling_latency_at_same_basepri : 0, eligible);
}

void stateUpdate(perfcontrol_event event, uint32_t cpu, uint64_t stamp, uint32_t,
                 struct perfcontrol_thread_data *thread, uint64_t *)
{
  if (event == QUANTUM_EXPIRY && threadLoad(thread))
    schedulerEvent(FastRequest::RiseOnly, cpu, stamp, nullptr, nullptr, 0, false);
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
