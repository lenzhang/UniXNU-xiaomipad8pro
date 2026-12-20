// SPDX-License-Identifier: GPL-2.0-or-later
// PianoThermal: a CPU cluster's temperature against its trips (the Governor's thermal input), and the "near a trip" test that makes
// the poll fast. Portable; host-tested by tests/thermal_host.cpp.
//
// The cluster's sensors are the zones with a CPU cooling map in the stock DT: cpu-0-* (tsens0 sensors 1..12) cool cpu0's policy,
// cpu-1-* (tsens1 sensors 1..4) cpu6's (cpuss-* are monitoring only). Each sensor counts against the CPU ceiling (piano-cpufreq-hot,
// selected by the power-state knob row; at most 95 C, the stock DT's cpufreq trip, Envelope.h kMaxJunctionC) capped at its own zone's
// passive trip in the mainline board table (105 C or 118 C), with the release point
// piano-cpufreq-release (default 5 C under the ceiling; with the stock trips each zone's hysteresis, 5 or 8 C), and against the
// critical threshold (125 C - piano-thermal-margin, or piano-cpufreq-cut). hotDeci 0 is the stock trips (the old behaviour).
// With the optional proportional junction loop (ProportionalJunction.h) the Governor reads only hottestDeci, valid and cut from
// this input and its thresholds from clusterJunctionStages(); the step-wise ladder decides per zone on each zone's own reading,
// trip and release point (Governor.h thermalLadder: Linux step_wise per zone, the deepest zone target applies).
// Ubuntu's history: one prime-core load heats a zone at ~200 C/s, so Linux polls these zones every 10 ms while passive;
// PianoThermal's poll tiers are pollTier() below.
#ifndef PIANO_THERMAL_CLUSTER_H
#define PIANO_THERMAL_CLUSTER_H
#include "Governor.h"
#include "Tsens.h"

namespace pianothermal {

struct ClusterTrips {
  int32_t hotDeci = 0;       // 0: each sensor's stock passive trip; else the ceiling, capped at each sensor's stock passive trip
  int32_t releaseDeci = 0;   // 0: the trip - 5 C (a ceiling) or each sensor's passive trip - its hysteresis (the stock trips)
  int32_t cutDeci = 0;       // 0: each sensor's critical trip - marginDeci
  int32_t marginDeci = 100;
  bool coolRecovery = false;
};

constexpr int32_t kNearDeci = 100;          // fast polling within 10 C of a trip
constexpr int32_t kCeilingDeci = 900;       // the original P9 90 C ceiling used in host tests
constexpr int32_t kCeilingHystDeci = 50;    // its default release: 5 C under it
constexpr int32_t kCoolRecoveryMarginDeci = 30;  // the automatic release point needs 3 C under the trip
constexpr int32_t kDefaultJunctionDeci = 950, kDefaultFullReleaseDeci = 870;
constexpr int32_t kStockCpuHystDeci = 80;   // the stock DT cpu-*-* cpufreq trips: 95 C, 8 C hysteresis

inline ClusterTrips cpuJunctionTrips(ClusterTrips trips, uint32_t hotC, bool fullOpp, int32_t fullReleaseDeci)
{
  trips.hotDeci = int32_t(hotC) * 10;
  // Above the default trip use the configured CPU release or relative hysteresis. The 87 C full-OPP
  // default belongs to the 95 C policy. An explicit full-OPP release still takes precedence here.
  if (fullOpp && fullReleaseDeci) trips.releaseDeci = fullReleaseDeci;
  else if (fullOpp && trips.hotDeci <= kDefaultJunctionDeci) trips.releaseDeci = kDefaultFullReleaseDeci;
  // Without full OPP the stock 8 C hysteresis too (the default 5 C would release the ceiling 3 C earlier than stock).
  else if (!trips.releaseDeci && trips.hotDeci && trips.hotDeci <= kDefaultJunctionDeci)
    trips.releaseDeci = trips.hotDeci - kStockCpuHystDeci;
  return trips;
}

// One sensor's trip and release point under the trips T: the ceiling (never above the zone's stock passive trip) or the stock
// trip; the release point always under the trip.
inline int32_t sensorHot(const Sensor &sn, const ClusterTrips &t)
{
  return t.hotDeci && t.hotDeci < sn.passiveDeci ? t.hotDeci : sn.passiveDeci;
}
inline int32_t sensorRelease(const Sensor &sn, const ClusterTrips &t)
{
  const int32_t hot = sensorHot(sn, t);
  int32_t release = t.releaseDeci ? t.releaseDeci : t.hotDeci ? t.hotDeci - kCeilingHystDeci : sn.passiveDeci - sn.passiveHystDeci;
  if (release >= hot) release = hot - (sn.passiveHystDeci > 0 ? sn.passiveHystDeci : kCeilingHystDeci);
  if (t.coolRecovery && release < hot - kCoolRecoveryMarginDeci) release = hot - kCoolRecoveryMarginDeci;
  return release;
}

static_assert(kMap[0].cpuLast - kMap[0].cpuFirst + 1 <= int(ZoneReadings::kMax) &&
                  kMap[1].cpuLast - kMap[1].cpuFirst + 1 <= int(ZoneReadings::kMax),
              "every cpu-* zone of a cluster has its own step_wise state");

// The cluster's input for one poll: the aggregate (valid, cut, the maximum excesses and reading) and, with zones, every cpu-*
// zone's own reading, trip and release point for the per-zone step_wise ladder (Governor.h bindZones / thermalLadder).
inline ThermalInput clusterThermal(const Monitor &m, unsigned cluster, const ClusterTrips &t, bool critical,
                                   ZoneReadings *zones = nullptr)
{
  ThermalInput in{false, -100000, -100000, critical};
  if (cluster > 1) return in;
  const Controller &k = kMap[cluster];
  in.valid = true;
  if (zones) {
    // Every cpu-* zone has its slot whether or not it read this poll (a stale one makes the input invalid: the slowest level).
    const unsigned last = k.cpuLast < k.count ? k.cpuLast : k.count - 1u;
    *zones = ZoneReadings{};
    zones->count = uint8_t(last >= k.cpuFirst ? last - k.cpuFirst + 1u : 0u);
  }
  for (unsigned s = k.cpuFirst; s <= k.cpuLast && s < k.count; ++s) {
    if (!m.fresh(cluster, s)) {
      in.valid = false;
      continue;
    }
    const Sensor &sn = k.sensors[s];
    const int32_t d = m.deci(cluster, s);
    const int32_t hot = sensorHot(sn, t);
    const int32_t release = sensorRelease(sn, t);
    const int32_t cut = t.cutDeci ? t.cutDeci : sn.criticalDeci - t.marginDeci;
    const unsigned z = s - k.cpuFirst;
    if (zones && z < ZoneReadings::kMax) {
      zones->deci[z] = int16_t(d < -32768 ? -32768 : d > 32767 ? 32767 : d);
      zones->hotDeci[z] = int16_t(hot);
      zones->releaseDeci[z] = int16_t(release);
    }
    if (d > in.hottestDeci) in.hottestDeci = d;
    if (d - hot > in.hotExcessDeci) in.hotExcessDeci = d - hot;
    if (d - release > in.releaseExcessDeci) in.releaseExcessDeci = d - release;
    if (d >= cut) in.cut = true;
  }
  return in;
}

// The lowest stock passive trip of a cluster's cpu-* zones (0: none): the proportional junction loop's clamp never sits above it
// (105 C on both clusters).
inline int32_t clusterPassiveDeci(unsigned cluster)
{
  int32_t lowest = 0;
  if (cluster > 1) return lowest;
  const Controller &k = kMap[cluster];
  for (unsigned s = k.cpuFirst; s <= k.cpuLast && s < k.count; ++s)
    if (k.sensors[s].passiveDeci && (!lowest || k.sensors[s].passiveDeci < lowest)) lowest = k.sensors[s].passiveDeci;
  return lowest;
}
// The proportional loop's thresholds for a cluster under the trips T (ProportionalJunction.h stagesFor).
inline junction::Stages clusterJunctionStages(unsigned cluster, const ClusterTrips &t)
{
  return junction::stagesFor(t.hotDeci, clusterPassiveDeci(cluster));
}

// The trips the poll tiers see. Under the proportional loop the CPU ceiling for nearTrip is never above the loop's Fair entry + 5 C,
// so the 5 ms poll starts at least 5 C before the loop acts (at piano-cpufreq-hot 95 C and under: unchanged, 85 C).
inline ClusterTrips junctionPollTrips(ClusterTrips t, bool proportional)
{
  if (!proportional) return t;
  const int32_t ceiling = clusterJunctionStages(1, t).fairEnter + 50;
  if (!t.hotDeci || t.hotDeci > ceiling) t.hotDeci = ceiling;
  return t;
}

// The hottest usable sensor of the CPU zones of BOTH clusters (the same sensor sets clusterThermal walks: cpu-0-*/cpu-1-*),
// for the boot boost's thermal back-off (Governor.h BoostBackoff): one CPU-wide reading, absolute deci-C, so both clusters'
// boost steps and ends together (the heat is shared die heat; the GPU, modem, NSP zones are not CPU zones and stay out).
// false when neither cluster has a usable reading; deci is untouched then.
inline bool cpuHottest(const Monitor &m, int32_t &deci)
{
  bool any = false;
  for (unsigned c = 0; c < 2 && c < kControllers; ++c) {
    const Controller &k = kMap[c];
    if (!k.cpuLast) continue;
    for (unsigned s = k.cpuFirst; s <= k.cpuLast && s < k.count; ++s) {
      if (!m.usable(c, s)) continue;
      const int32_t d = m.deci(c, s);
      if (!any || d > deci) deci = d;
      any = true;
    }
  }
  return any;
}

// Any usable sensor of the SoC within kNearDeci of its policy passive threshold (Tsens.h passiveOf), or of the cluster ceiling.
inline bool nearTrip(const Monitor &m, const ClusterTrips &t)
{
  for (unsigned c = 0; c < kControllers; ++c)
    for (unsigned s = 0; s < kMap[c].count; ++s) {
      if (!m.usable(c, s)) continue;
      const Sensor &sensor = kMap[c].sensors[s];
      int32_t trip = passiveOf(sensor);
      const int32_t earlyPassive = sensor.criticalDeci - t.marginDeci - 50;
      if (earlyPassive < trip) trip = earlyPassive;
      if (c <= 1 && s >= kMap[c].cpuFirst && s <= kMap[c].cpuLast && t.hotDeci && t.hotDeci < trip) trip = t.hotDeci;
      if (m.deci(c, s) >= trip - kNearDeci) return true;
    }
  return false;
}

// The poll period's tier. A 1 s poll that only speeds up within 10 C of a trip can step over the whole window (34.5 -> 91 C in
// 0.26 s; a 250 ms poll overshot Linux's trip by ~10 C, so Linux polls these zones every 10 ms while passive):
//   fast   a sensor within kNearDeci of its trip (85 C with the 95 C ceiling, the c17.2 default), a cluster thermally limited, or a
//          cluster set above the fast-poll clock (piano-thermal-fast-mhz: the clocks at which a prime-core load heats that fast)
//          while the hottest sensor is at piano-thermal-fast-temp (70 C) or more -> piano-thermal-fast-ms (5 ms, the c17.2 default);
//   clock  a cluster above the fast-poll clock with every sensor cooler than that -> piano-thermal-clock-ms (100 ms; the governor's
//          own tick, so no extra wakeup while it governs). At Ubuntu's ~220 C/s one such period adds at most ~22 C: from under
//          70 C that is under 92 C at the next poll, which is then fast, against the 95 C ceiling and the 105 C stock trip. Before
//          2026-11-12 this case was fast too: 100 wakeups a second whenever the governor sat above 2.5 GHz, at any temperature (P9);
//   warm   the hottest sensor at piano-thermal-warm-poll (70 C) or more -> 250 ms (or the base when shorter);
//   base   1 s (the governor's 100 ms tick when it runs).
// With piano-thermal-irq=1 the tsens upper-threshold interrupt stands in for the warm tier and the fast-clock rules at rest
// (TsensIrq.h, docs/drivers/thermal.md section 13).
enum class Poll : uint8_t { base, warm, clock, fast };
constexpr unsigned kPollTiers = 4;

inline const char *pollName(Poll p)
{
  return p == Poll::fast ? "fast" : p == Poll::clock ? "clock" : p == Poll::warm ? "warm" : "base";
}

inline Poll pollTier(const Monitor &m, const ClusterTrips &t, bool limited, bool clusterFast, int32_t warmDeci,
                     int32_t fastTempDeci = 700)
{
  if (limited || nearTrip(m, t)) return Poll::fast;
  int32_t d;
  unsigned c, s;
  const bool reading = m.hottestAll(d, c, s);
  if (clusterFast) return !reading || d >= fastTempDeci ? Poll::fast : Poll::clock;
  if (reading && d >= warmDeci) return Poll::warm;
  return Poll::base;
}

inline uint32_t pollPeriodMs(Poll p, uint32_t baseMs, uint32_t warmMs, uint32_t fastMs, uint32_t clockMs = 100)
{
  if (p == Poll::fast) return fastMs < baseMs ? fastMs : baseMs;
  if (p == Poll::clock) return clockMs < baseMs ? clockMs : baseMs;
  if (p == Poll::warm) return warmMs < baseMs ? warmMs : baseMs;
  return baseMs;
}

// Short load ticks do not accelerate ordinary TSENS sweeps. Thermal tiers still act on their own deadlines.
inline uint32_t governorSensorPeriodMs(Poll tier, uint32_t loadMs, uint32_t warmMs, uint32_t fastMs, uint32_t clockMs)
{
  constexpr uint32_t kNormalSensorMs = 100;
  const uint32_t baseMs = loadMs < kNormalSensorMs ? kNormalSensorMs : loadMs;
  return pollPeriodMs(tier, baseMs, warmMs, fastMs, clockMs);
}

// Only a cool, quiet base tier with complete interrupt and sample coverage
// can extend the sweep interval. All other tiers retain the caller's period.
inline uint32_t sensorSweepPeriodMs(uint32_t regularMs, bool enabled, Poll polled, Poll irqTier, bool fresh,
                                    bool irqCovered, bool idle)
{
  constexpr uint32_t kIrqWatchdogMs = 250;
  return enabled && polled == Poll::base && irqTier == Poll::base && fresh && irqCovered && idle &&
      regularMs < kIrqWatchdogMs ? kIrqWatchdogMs : regularMs;
}

}  // namespace pianothermal

#endif
