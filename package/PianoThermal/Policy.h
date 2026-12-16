// SPDX-License-Identifier: GPL-2.0-or-later
// PianoThermal level 2: the protection state machine over a Monitor poll (Tsens.h). Portable; host-tested by tests/thermal_host.cpp.
//
// States, worst sensor wins, each entered at its threshold and left only below threshold - hysteresis:
//   warm      any sensor >= piano-thermal-warm (default 85.0 C; hysteresis 5 C): logged, nothing else;
//   passive   any sensor >= its stock passive trip (105.0 or 118.0 C; zones without one: 105.0 C, Tsens.h passiveOf), at most 5 C
//             under the critical threshold below (no cap with margin 0: the 118 C zones pass at 118.0 C), with the zone's
//             hysteresis (5 or 8 C): a reversible GPU ceiling. cpu-* and gpuss* zones are skipped at this level: the CPU steps
//             its own per-cluster ladder (Governor.h) and gpuss uses the GPU guard's control (PianoA830), as on stock Android.
//   critical  any sensor >= its stock critical trip (125.0 C; margin 0 since 2026-12-16 - piano-thermal-margin drives only the
//             CPU ladder's cut, Cluster.h gTrips) held for criticalHoldMs (1 s) and at least two updates in a row (a single wild
//             reading is not a shutdown; hysteresis 5 C): logged loudly; with piano-thermal-shutdown=1 the kext halts the system
//             (PianoThermal.cpp).
//   unknown   (a flag next to the state) no fresh sensor at all for unknownMs (5 s) and two updates: logged loudly; the state is
//             kept.
//   gpuss0..7 use the GPU guard's own passive control. Their shared monitor threshold is the stock 125 C.
// Time-based, so the update rate may change (PianoThermal.cpp updates every 1 s, every 20 ms while a sensor is near its trip).
#ifndef PIANO_THERMAL_POLICY_H
#define PIANO_THERMAL_POLICY_H
#include "Tsens.h"

namespace pianothermal {

enum class State : uint8_t { normal, warm, passive, critical };

inline const char *stateName(State s)
{
  switch (s) {
    case State::normal: return "normal";
    case State::warm: return "warm";
    case State::passive: return "PASSIVE";
    case State::critical: return "CRITICAL";
  }
  return "?";
}

struct PolicyConfig {
  int32_t warmDeci = 850, warmHystDeci = 50;
  int32_t criticalMarginDeci = 0, criticalHystDeci = 50;   // 0: the halt is the stock critical; the margin drives only the CPU ladder
  uint32_t criticalHoldMs = 1000;
  uint32_t unknownMs = 5000;
  uint32_t criticalMaxGapMs = 1000;
};

struct PolicyEvent {
  State before, after;
  bool unknownBefore, unknownAfter;
  bool criticalPending;     // the critical threshold is met but not yet for criticalHoldMs
  bool incomplete;          // at least one expected sensor lacks a fresh reading
  // the sensor that decided (the hottest relative to the threshold of the resulting state, or the hottest overall)
  unsigned controller, sensor;
  int32_t deci;
  bool changed() const { return before != after || unknownBefore != unknownAfter; }
  // A CPU-zone trip never reaches the reversible GPU ceiling: cpu-* zones are skipped at the passive level below, so a CPU trip
  // leaves the state at warm and steps only the CPU ladder (Governor.h). Critical still parks on every zone (PianoThermal.cpp);
  // the skin-band and battery paths are unchanged.
  bool gpuLimited() const { return incomplete || after >= State::passive; }
};

class Policy {
 public:
  explicit Policy(const PolicyConfig &config = PolicyConfig()) : config_(config) {}

  int32_t criticalDeci(unsigned controller, unsigned sensor) const
  {
    const int32_t stock = kMap[controller].sensors[sensor].criticalDeci;
    return isGpuDie(controller, sensor) ? stock : stock - config_.criticalMarginDeci;
  }

  PolicyEvent update(const Monitor &m, uint64_t nowMs)
  {
    PolicyEvent e{state_, state_, unknown_, unknown_, false, !m.allFresh(), 0, 0, 0};
    if (!m.anyFresh()) {
      if (!noReading_) noReadingSinceMs_ = nowMs;
      if (noReading_ < 0xffffffffu) ++noReading_;
      if (noReading_ >= 2 && nowMs - noReadingSinceMs_ >= config_.unknownMs) unknown_ = true;
      criticalStreak_ = 0;
      e.after = state_;
      e.unknownAfter = unknown_;
      return e;
    }
    noReading_ = 0;
    unknown_ = false;
    unsigned hc = 0, hs = 0;
    int32_t hd = 0;
    m.hottestAll(hd, hc, hs);
    e.controller = hc;
    e.sensor = hs;
    e.deci = hd;

    // Which levels are entered and which are held.
    bool enter[4] = {true, false, false, false}, hold[4] = {true, false, false, false};
    unsigned who[4][2] = {};
    for (unsigned c = 0; c < kControllers; ++c)
      for (unsigned s = 0; s < kMap[c].count; ++s) {
        if (!m.fresh(c, s)) continue;
        const int32_t t = m.deci(c, s);
        const Sensor &sn = kMap[c].sensors[s];
        const int32_t critical = criticalDeci(c, s);
        // passive at most 5 C under the critical threshold: the 118 C zones' passive would otherwise come after it
        const int32_t passive = passiveOf(sn) < critical - 50 ? passiveOf(sn) : critical - 50;
        const int32_t thr[4] = {0, config_.warmDeci, passive, critical};
        const int32_t hyst[4] = {0, config_.warmHystDeci, passiveHystOf(sn), config_.criticalHystDeci};
        for (unsigned k = 1; k < 4; ++k) {
          // The GPU ceiling tracks the other zones only: gpuss uses the GPU guard's own control (PianoA830), and a cpu-* zone
          // steps its cluster's ladder (Governor.h); neither may put the state at passive (stock: cpu-* maps to cpufreq alone).
          if (k == unsigned(State::passive) && (isGpuDie(c, s) || isCpuZone(c, s))) continue;
          if (t >= thr[k] && !enter[k]) {
            enter[k] = true;
            who[k][0] = c;
            who[k][1] = s;
          }
          if (t >= thr[k] - hyst[k]) hold[k] = true;
        }
      }
    // Only an observed hot streak counts. Time spent stalled between hot polls cannot confirm the trip.
    if (enter[3]) {
      if (criticalStreak_ && nowMs - lastCriticalMs_ > config_.criticalMaxGapMs) criticalStreak_ = 0;
      lastCriticalMs_ = nowMs;
      if (!criticalStreak_) criticalSinceMs_ = nowMs;
      if (criticalStreak_ < 0xffffffffu) ++criticalStreak_;
      if ((criticalStreak_ < 2 || nowMs - criticalSinceMs_ < config_.criticalHoldMs) && state_ != State::critical) {
        enter[3] = false;
        e.criticalPending = true;
      }
    } else {
      criticalStreak_ = 0;
    }
    unsigned next = 0;
    for (unsigned k = 3; k > 0; --k)
      if (enter[k]) {
        next = k;
        break;
      }
    for (unsigned k = unsigned(state_); k > next; --k)
      if (hold[k]) {
        next = k;
        break;
      }
    if (e.incomplete && next < unsigned(state_)) next = unsigned(state_);
    state_ = State(next);
    if (next && enter[next]) {
      e.controller = who[next][0];
      e.sensor = who[next][1];
      e.deci = m.deci(e.controller, e.sensor);
    }
    e.after = state_;
    e.unknownAfter = unknown_;
    if (e.after > peak_) peak_ = e.after;
    return e;
  }

  State state() const { return state_; }
  bool unknown() const { return unknown_; }
  State peak() const { return peak_; }
  const PolicyConfig &config() const { return config_; }
  void resetCriticalStreak() { criticalStreak_ = 0; }

 private:
  static bool isGpuDie(unsigned controller, unsigned sensor)
  {
    return controller == 2 && sensor >= 1 && sensor <= 8;
  }

  // The zones with a CPU cooling map (the map's cpuFirst..cpuLast on controllers 0 and 1): cpu-0-*, cpu-1-*.
  static bool isCpuZone(unsigned controller, unsigned sensor)
  {
    const Controller &ctl = kMap[controller];
    return ctl.cpuFirst != 0 && sensor >= ctl.cpuFirst && sensor <= ctl.cpuLast;
  }

  PolicyConfig config_;
  State state_ = State::normal, peak_ = State::normal;
  bool unknown_ = false;
  uint32_t noReading_ = 0, criticalStreak_ = 0;
  uint64_t noReadingSinceMs_ = 0, criticalSinceMs_ = 0, lastCriticalMs_ = 0;
};

}  // namespace pianothermal

#endif
