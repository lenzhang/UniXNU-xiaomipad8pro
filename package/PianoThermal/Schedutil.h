// SPDX-License-Identifier: BSD-2-Clause-Patent
// Input-boost floors (OPP 13) and asymmetric up/down rate limits adapted from Snapdragon8Elite-Hackintosh
// (https://github.com/mccding/Snapdragon8Elite-Hackintosh) drivers/PianoThermal/Schedutil.h at 7e83fa0 (commit cc1ef8e;
// repository LICENSE MIT, file BSD-2-Clause-Patent). See package/PianoThermal/NOTICE.
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Adapted from onepluspad-2pro-macos e96b233, drivers/soc/thermal/Governor.h.
// Origin: yzddmr6/onepluspad-2pro-macos@6b110080, same file (UTIL_EST on return).
// Origin: yzddmr6/onepluspad-2pro-macos@8ba1bacd308cd8c9f370867ffa0f331450a854c4, drivers/soc/thermal/Governor.h.
// CPU demand of an SCMI performance domain.
//
// The cores of a domain share one clock, so the domain must run fast enough
// for the most demanding task on any of its cores. Busy time per core over a
// sampling window loses a task that moves between cores: a thread that never
// stops running but hops between two cores leaves each of them partly idle,
// and the window says neither core needs the clock. The demand has to follow
// the task. The scheduler reports every context switch to the performance
// controller (sched_perfcontrol csw), with the thread's own controller state;
// from those on-core intervals each thread keeps a utilisation that travels
// with it, as Linux PELT does (kernel/sched/pelt.c): geometric decay with a
// 32 ms half-life, running time adds, waiting and sleeping time decays.
// In addition, each core maintains decaying per-CPU runqueue busy utilisation
// across multi-thread handoffs (effective_util = max(cpu_rq_util, thread_util))
// so rapid WindowServer / Metal / worker context switches do not reset core
// demand, plus a decaying ~1.69 GHz interactive activity floor subordinate to
// PianoThermal's thermal ceiling.
#pragma once
#include <stdint.h>
#include "CpuHoldLease.h"
#include "Scmi.h"
#include "StorageVote.h"

namespace pianothermal::schedutil {

constexpr unsigned kFracBits = 30;
constexpr uint64_t kOneFrac = uint64_t(1) << kFracBits;
constexpr uint32_t kUtilOne = 1u << 20;   // thread utilisation 1.0

// Interactive burst activity floor (~1.69 GHz Oryon Prime OPP 3 / 1.79 GHz Perf OPP 7),
// decaying with halfLife/4 (8 ms) back to 384 MHz idle minimum and strictly subordinate to thermalCapKhz.
constexpr uint32_t kInteractiveFloorKhz = 1689600;
constexpr uint32_t kInteractiveThreshold = 512;
constexpr uint32_t kInteractiveMax = 1024;
constexpr uint32_t kHandoffBoost = 384;
constexpr uint32_t kRapidWakeBoost = 256;

// Input-boost floors (SM8750 OPP 13): Perf 3072 MHz, Prime 3801.6 MHz. The fastchannel ramp uses them for the
// input boost's window only (200 ms default), under the thermal and policy ceilings.
constexpr uint32_t kInputBoostFloorPerfKhz = 3072000;
constexpr uint32_t kInputBoostFloorPrimeKhz = 3801600;

constexpr uint32_t effectiveTargetKhz(uint32_t thermalCapKhz, uint32_t utilFreqKhz, uint32_t interactiveFloorKhz)
{
  const uint32_t demand = utilFreqKhz > interactiveFloorKhz ? utilFreqKhz : interactiveFloorKhz;
  return (thermalCapKhz && demand > thermalCapKhz) ? thermalCapKhz : demand;
}

// 2^(-k/32), 2^(-k/1024) and 2^(-k/32768) in Q30, k = 0..31.
constexpr uint32_t kHalf32[32] = {
  1073741824, 1050733751, 1028218693, 1006186087, 984625594, 963527098, 942880699, 922676710,
  902905651, 883558244, 864625413, 846098274, 827968132, 810226483, 792865000, 775875538,
  759250125, 742980960, 727060411, 711481005, 696235434, 681316545, 666717336, 652430958,
  638450708, 624770026, 611382493, 598281827, 585461881, 572916640, 560640218, 548626854};
constexpr uint32_t kHalf1024[32] = {
  1073741824, 1073015252, 1072289173, 1071563584, 1070838486, 1070113879, 1069389763, 1068666136,
  1067942999, 1067220351, 1066498193, 1065776523, 1065055341, 1064334647, 1063614442, 1062894723,
  1062175491, 1061456746, 1060738488, 1060020715, 1059303428, 1058586627, 1057870310, 1057154479,
  1056439131, 1055724268, 1055009888, 1054295992, 1053582579, 1052869649, 1052157201, 1051445235};
constexpr uint32_t kHalf32768[32] = {
  1073741824, 1073719111, 1073696399, 1073673687, 1073650976, 1073628265, 1073605554, 1073582844,
  1073560135, 1073537426, 1073514718, 1073492010, 1073469302, 1073446595, 1073423888, 1073401182,
  1073378477, 1073355772, 1073333067, 1073310363, 1073287659, 1073264956, 1073242253, 1073219551,
  1073196849, 1073174148, 1073151447, 1073128747, 1073106047, 1073083348, 1073060649, 1073037950};

// What remains after dt of something that halves every halfLife (same units), in Q30.
inline uint64_t remains(uint64_t dt, uint64_t halfLife)
{
  if (!halfLife) return 0;
  uint64_t halvings = dt / halfLife;
  if (halvings >= kFracBits) return 0;
  uint64_t step = ((dt - halvings * halfLife) * 32768 + halfLife / 2) / halfLife;
  if (step >= 32768) { step = 0; ++halvings; }
  uint64_t f = kHalf32[step >> 10];
  f = (f * kHalf1024[(step >> 5) & 31] + kOneFrac / 2) >> kFracBits;
  f = (f * kHalf32768[step & 31] + kOneFrac / 2) >> kFracBits;
  return f >> halvings;
}

inline uint32_t grow(uint32_t util, uint32_t one, uint64_t f)
{
  return one - uint32_t((uint64_t(one - util) * f + kOneFrac / 2) >> kFracBits);
}
inline uint32_t fade(uint32_t util, uint64_t f)
{
  return uint32_t((uint64_t(util) * f + kOneFrac / 2) >> kFracBits);
}
inline uint32_t moveToward(uint32_t util, uint32_t target, uint64_t f)
{
  const uint64_t num = uint64_t(util) * f + uint64_t(target) * (kOneFrac - f) + kOneFrac / 2;
  return uint32_t(num >> kFracBits);
}

// Hardware rate limit matching Linux drivers/cpufreq/scmi-cpufreq.c + drivers/cpufreq/cpufreq.c
// cpufreq_policy_transition_delay_us(): FC rate_limit if nonzero, else SCMI domain rate_limit_us
// if nonzero, else 1.5x max-OPP transition latency (defaulting to CPUFREQ_DEFAULT_TRANSITION_LATENCY_NS = 1000 us).
constexpr uint32_t kDefaultLatencyUs = 1000;
inline uint32_t rateLimitUs(const scmi::Domain &dom, uint32_t fcRateLimitUs = 0)
{
  if (fcRateLimitUs) return fcRateLimitUs;
  if (dom.rateLimitUs) return dom.rateLimitUs;
  const uint32_t latUs = (dom.count && dom.levels[dom.count - 1].latencyUs)
                             ? dom.levels[dom.count - 1].latencyUs
                             : kDefaultLatencyUs;
  const uint32_t delayUs = latUs + (latUs >> 1);
  return delayUs ? delayUs : kDefaultLatencyUs;
}

// Asymmetric schedutil rate limits (Linux cpufreq_schedutil up/down_rate_limit_us): the 500 us ramp-up keeps bursts and
// input immediate while cutting 45 us SCMI doorbell churn between frames; the 5 ms ramp-down avoids inter-frame dips
// inside an 8.33 ms 120 Hz frame.
constexpr uint32_t kMinUpRateLimitUs = 500;
constexpr uint32_t kDownRateLimitUs = 5000;
inline uint32_t upRateLimitUs(const scmi::Domain &dom, uint32_t fcRateLimitUs = 0)
{
  const uint32_t hw = rateLimitUs(dom, fcRateLimitUs);
  return hw > kMinUpRateLimitUs ? hw : kMinUpRateLimitUs;
}
inline uint32_t downRateLimitUs(const scmi::Domain &dom, uint32_t fcRateLimitUs = 0)
{
  const uint32_t hw = rateLimitUs(dom, fcRateLimitUs);
  return hw > kDownRateLimitUs ? hw : kDownRateLimitUs;
}

// Kept in the thread's perfcontrol state (<= 64 B); only the core switching the thread touches it.
struct ThreadLoad {
  uint64_t stamp;    // last update; 0 before the first switch seen
  uint32_t util;     // wall-clock PELT, kUtilOne = always running
  uint32_t fiUtil;   // frequency-invariant PELT (kernel/sched/pelt.c), kUtilOne = 100% at max OPP
  uint32_t fiEst;    // UTIL_EST EWMA of fiUtil (kernel/sched/fair.c util_est_update)
};

static_assert(sizeof(ThreadLoad) <= 64 && alignof(ThreadLoad) <= 8, "XNU arm perfcontrol_state");
// Linux schedutil headroom and the SM8750 saturation point (Governor.h).
constexpr unsigned kTargetPermille = 800, kBoostPermille = 900;
constexpr unsigned kSatGapDiv = 32;  // one ms at a 32 ms half-life, for busyPermille

// The domain lock protects all core snapshots in the shared clock domain.
// Only the switching CPU accesses the thread's private perfcontrol state.
struct CoreLoad {
  uint64_t stamp = 0;
  uint64_t runStart = 0;   // the start of the present run without an idle gap of halfLife / kSatGapDiv
  uint32_t rqUtil = 0, rqFiUtil = 0;
  uint32_t wall = 0, fi = 0, burst = 0;
  bool running = false, floorEligible = false;
  const ThreadLoad *thread = nullptr;   // on the core now; read by the stall watch from any core

  // XNU reports the incoming thread's wait at its current base priority in
  // callback ticks. Without a wait sample, leave the estimate intact.
  void contextSwitch(uint64_t now, uint64_t halfLife, ThreadLoad *off, ThreadLoad *on, uint32_t scale,
                     uint64_t runnable = UINT64_MAX, bool eligible = true)
  {
    const uint64_t elapsed = stamp && now > stamp ? now - stamp : 0;
    const uint64_t f = remains(elapsed, halfLife);
    // A handoff advances the continuous busy interval even if the incoming
    // thread has no utilization history on this CPU.
    rqUtil = running ? grow(rqUtil, kUtilOne, f) : fade(rqUtil, f);
    rqFiUtil = moveToward(rqFiUtil, running ? scale : 0, f);
    if (off) {
      if (off->stamp && now > off->stamp) {
        const uint64_t run = remains(now - off->stamp, halfLife);
        off->util = grow(off->util, kUtilOne, run);
        off->fiUtil = moveToward(off->fiUtil, scale, run);
      }
      off->stamp = now;
      if (off->fiUtil > off->fiEst) off->fiEst = off->fiUtil;
    }

    // Preserve the outgoing load for this decision, including the first
    // preemption after migration. Only raw work survives the handoff.
    wall = off && off->util > rqUtil ? off->util : rqUtil;
    fi = off && off->fiUtil > rqFiUtil ? off->fiUtil : rqFiUtil;

    floorEligible = on && eligible;
    if (!off && on && stamp && elapsed >= halfLife / 16) burst = 0;
    else burst = fade(burst, remains(elapsed, halfLife / 4));
    if (floorEligible) {
      if (off) burst += kHandoffBoost;
      else if (stamp && elapsed < halfLife / 32) burst += kRapidWakeBoost;
    }
    if (burst > kInteractiveMax) burst = kInteractiveMax;
    if (on && !running && (!stamp || !runStart || elapsed >= halfLife / kSatGapDiv)) runStart = now;
    stamp = now;
    running = on != nullptr;
    __atomic_store_n(&thread, on, __ATOMIC_RELAXED);
    if (!on) return;
    if (!on->stamp) {
      on->util = on->fiUtil = kUtilOne / 2;
      on->fiEst = 0;
    } else if (now > on->stamp) {
      // A wait covering the whole gap preserves UTIL_EST even across CPUs.
      // A shorter same-priority wait is the wake signal (a priority change
      // can also shorten it). Take one EWMA step against the completed run.
      const uint64_t gap = now - on->stamp;
      if (gap > runnable && on->fiEst > on->fiUtil) {
        const uint32_t lead = on->fiEst - on->fiUtil;
        if (lead >= kUtilOne / 100) on->fiEst -= lead >> 2;
      }
      const uint64_t inactive = remains(gap, halfLife);
      on->util = fade(on->util, inactive);
      on->fiUtil = fade(on->fiUtil, inactive);
    }
    on->stamp = now;
    const uint32_t estimate = on->fiEst > on->fiUtil ? on->fiEst : on->fiUtil;
    if (on->util > wall) wall = on->util;
    if (estimate > fi) fi = estimate;
  }

  uint32_t interactiveFloor(uint64_t now, uint64_t halfLife) const
  {
    if (!running || !floorEligible || burst < kInteractiveThreshold) return 0;
    const uint64_t elapsed = now > stamp ? now - stamp : 0;
    return fade(burst, remains(elapsed, halfLife / 4)) >= kInteractiveThreshold ? kInteractiveFloorKhz : 0;
  }

  // How busy the core is now, per mille, for the thread that sets the limits (the DDR vote, the statistics, the sweep guard): the
  // projected wall-clock utilisation or, while running, the share of 50 ms (25/16 half-lives) that the present run has lasted,
  // whichever is more: a new load counts as fast as the 30 / 50 ms windows of Governor.h's CoreLoad saw it. The run part
  // stays within 8/5 of the utilisation, which a true run never needs: a core that only never idles for 1 ms is not busy.
  uint32_t busyPermille(uint64_t now, uint64_t halfLife) const
  {
    const uint64_t f = remains(now > stamp ? now - stamp : 0, halfLife);
    const uint32_t util = uint32_t(uint64_t(running ? grow(rqUtil, kUtilOne, f) : fade(rqUtil, f)) * 1000 / kUtilOne);
    if (!running || !runStart || now <= runStart || !halfLife) return util;
    const uint64_t full = halfLife * 25 / 16, ran = now - runStart;
    const uint32_t run = ran >= full ? 1000 : uint32_t(ran * 1000 / full), most = util * 8 / 5;
    const uint32_t share = run < most ? run : most;
    return share > util ? share : util;
  }

  // Project the snapshot without consuming it on a quantum or on a peer CPU.
  // Idle retains the decaying measured work, never UTIL_EST or a burst floor.
  uint32_t demandKhz(uint64_t now, uint64_t halfLife, uint32_t curKhz, uint32_t maxKhz,
                     bool *saturated = nullptr) const
  {
    if (!maxKhz || (!running && !wall && !fi)) return 0;
    const uint64_t f = remains(now > stamp ? now - stamp : 0, halfLife);
    const uint32_t busy = running ? grow(wall, kUtilOne, f) : fade(wall, f);
    if (busy * 1000u >= kBoostPermille * kUtilOne) {
      if (saturated) *saturated = true;
      return maxKhz;
    }
    const uint32_t current = curKhz ? curKhz : maxKhz;
    const uint32_t scale = current >= maxKhz ? kUtilOne : uint32_t(uint64_t(current) * kUtilOne / maxKhz);
    const uint32_t projected = running ? moveToward(fi, scale, f) : fade(fi, f);
    const uint64_t invariant = uint64_t(running && fi > projected ? fi : projected) * maxKhz;
    const uint64_t clocked = uint64_t(busy) * current;
    const uint32_t load = uint32_t((invariant > clocked ? invariant : clocked) * 1000 / (kTargetPermille * kUtilOne));
    return effectiveTargetKhz(maxKhz, load, interactiveFloor(now, halfLife));
  }
};

enum class FastRequest { Demand, RiseOnly };

struct Policy {
  unsigned floor = 0, ceiling = 0;
  bool enabled = false;

  unsigned target(unsigned demand) const
  {
    if (demand < floor) demand = floor;
    return demand > ceiling ? ceiling : demand;
  }

  // PerfMax owns both clusters, including its adaptive-base option and
  // bounded reassertions. Only the poll thread may change them during a lease.
  bool permits(FastRequest request, unsigned level, unsigned current, bool perfMax) const
  {
    return enabled && !perfMax && level <= ceiling && level != current &&
           (request != FastRequest::RiseOnly || level > current);
  }
};

// Load as an event for the thread that sets the limits: it arms the next level above the busiest core it has just seen; the first
// scheduler callback that finds a core at or over it wakes the thread, once. The levels are the thread's own decision points,
// up to the governor's hispeed point.
class LoadArm {
  uint32_t armed_ = 0;   // per mille; 0: none
  uint32_t set(uint32_t level)
  {
    __atomic_store_n(&armed_, level, __ATOMIC_RELEASE);
    return level;
  }

 public:
  static constexpr uint32_t kLevels[] = {200, 500, 900};

  // The level armed, 0 when the busiest core is over all of them.
  uint32_t arm(uint32_t busiest)
  {
    uint32_t next = 0;
    for (const uint32_t level : kLevels)
      if (!next && level > busiest) next = level;
    return set(next);
  }
  uint32_t disarm() { return set(0); }
  uint32_t armed() const { return __atomic_load_n(&armed_, __ATOMIC_RELAXED); }
  // In a callback, on the core's own load: true for one caller per arming.
  bool fire(uint32_t busy)
  {
    uint32_t level = __atomic_load_n(&armed_, __ATOMIC_ACQUIRE);
    return level && busy >= level && __atomic_compare_exchange_n(&armed_, &level, 0u, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
  }
};

// Admission and the active count must be changed in one operation. The gate
// outlives the service so an entrant racing unregistration can safely back out.
class CallbackGate {
  static constexpr uint32_t kOpen = 1, kUser = 2;
  uint32_t state_ = 0;

 public:
  void open() { __atomic_fetch_or(&state_, kOpen, __ATOMIC_RELEASE); }
  void close() { __atomic_fetch_and(&state_, ~kOpen, __ATOMIC_ACQ_REL); }
  bool drained() const { return __atomic_load_n(&state_, __ATOMIC_ACQUIRE) == 0; }

  class CallbackScope {
    CallbackGate &gate_;
   public:
    const bool admitted;
    explicit CallbackScope(CallbackGate &gate) : gate_(gate),
        admitted(__atomic_fetch_add(&gate.state_, kUser, __ATOMIC_ACQUIRE) & kOpen) {}
    ~CallbackScope() { __atomic_fetch_sub(&gate_.state_, kUser, __ATOMIC_RELEASE); }
    CallbackScope(const CallbackScope &) = delete;
    CallbackScope &operator=(const CallbackScope &) = delete;
  };
};

// QUANTUM_EXPIRY runs at splsched. A contended writer wins this event.
template <typename Lock, typename Work>
inline void withWriter(Lock &lock, FastRequest request, Work work)
{
  if (request == FastRequest::RiseOnly) {
    if (!lock.tryLock()) return;
    work();
    lock.unlock();
  } else {
    auto irq = lock.lockDisableInterrupt();
    work();
    lock.unlockEnableInterrupt(irq);
  }
}
}  // namespace pianothermal::schedutil
