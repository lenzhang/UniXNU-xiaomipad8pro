// SPDX-License-Identifier: GPL-2.0-or-later
// PianoThermal: every sensor's trips, derived from the limits its consumers already have, and the threshold window they give.
// Portable; host-tested by tests/uplow_host.cpp and tests/thermal_events_host.cpp. docs/drivers/thermal.md section 13.
//
// The model is Linux's thermal core (drivers/thermal/thermal_core.c thermal_zone_handle_trips, read as the specification only): a
// trip is reached at its temperature and left under its release point (temperature - hysteresis); the window handed to the sensor is
// [the highest reached trip's release - 0.1 C, the lowest trip not reached]. A polled trip is Linux's passive trip: while it is
// reached its zone is read on a timer, because the consumer steps on every reading. No temperature is defined here.
#ifndef PIANO_THERMAL_TRIPS_H
#define PIANO_THERMAL_TRIPS_H
#include <stdint.h>
#include "Cluster.h"
#include "Policy.h"
#include "Tsens.h"

namespace pianothermal::trips {

// Linux tsens-v2.c trip_min_temp / trip_max_temp: the ends of the signed 12-bit field, a side of the window without a trip.
constexpr int32_t kMinDeci = -2040, kMaxDeci = 2040;
// PianoA830's own loop (A830Dcvs.h thermalTargetDeci / thermalBandDeci, Sm8750Tsens.h critical / hysteresis): the stock DT's
// 95 C / 5 C gpuss passive trip, which Android polls every 4 ms, and its 105 C emergency.
constexpr int32_t kGpuTargetDeci = 950, kGpuEmergencyDeci = 1050, kGpuHystDeci = 50;

// What a trip is for. The bit of a trip in a reached set, so that a set survives a change of the limits.
enum class Role : uint8_t {
  warm,        // Policy's warm state
  gate,        // the silicon gate: ends a burst, opens again at its release
  boostStep,   // the boot boost's back-off
  boostEnd,
  limit,       // the consumer's own passive limit: CPU junction, GPU target, Policy passive
  second,      // the proportional loop's entry (CPU), the emergency (GPU)
  cut,         // the slowest CPU levels
  critical,
};

struct Trip {
  int16_t deci, release;
  Role role;
  bool polled;
  uint8_t bit() const { return uint8_t(1u << unsigned(role)); }
};

struct List {
  static constexpr unsigned kMax = 8;   // one per role
  uint8_t count;
  Trip trip[kMax];

  void add(Role role, int32_t deci, int32_t release, bool polled)
  {
    if (count < kMax) trip[count++] = {int16_t(deci), int16_t(release), role, polled};
  }
};

struct Table {
  List list[kControllers][kMaxSensors];
};

struct Window {
  int32_t low, high;
  bool operator==(const Window &w) const { return low == w.low && high == w.high; }
};

// What the lists depend on. Every field is a limit in force; a change rebuilds the lists.
struct Limits {
  int32_t warmDeci = 0, warmHystDeci = 0, criticalMarginDeci = 0, criticalHystDeci = 0;   // PolicyConfig
  ClusterTrips junction;                                       // the CPU trips in force (hot, release, cut, cool recovery)
  bool proportional = false;                                   // machdep.piano_cpufreq_prop_junction
  int32_t gateOpenDeci = 0, gateEndDeci = 0;                   // the silicon gate of bursts and of the GPU-active floor
  int32_t boostStepDeci = 0, boostEndDeci = 0;                 // the boot boost's back-off; 0 once the boost is over

  bool operator==(const Limits &o) const
  {
    return warmDeci == o.warmDeci && warmHystDeci == o.warmHystDeci && criticalMarginDeci == o.criticalMarginDeci &&
        criticalHystDeci == o.criticalHystDeci && junction.hotDeci == o.junction.hotDeci &&
        junction.releaseDeci == o.junction.releaseDeci && junction.cutDeci == o.junction.cutDeci &&
        junction.marginDeci == o.junction.marginDeci && junction.coolRecovery == o.junction.coolRecovery &&
        proportional == o.proportional && gateOpenDeci == o.gateOpenDeci && gateEndDeci == o.gateEndDeci &&
        boostStepDeci == o.boostStepDeci && boostEndDeci == o.boostEndDeci;
  }
};

inline bool isCpuZone(unsigned c, unsigned s) { return kMap[c].cpuFirst && s >= kMap[c].cpuFirst && s <= kMap[c].cpuLast; }
inline bool isGpuDie(unsigned c, unsigned s) { return c == 2 && s >= 1 && s <= 8; }

inline List listFor(unsigned c, unsigned s, const Limits &in)
{
  List out{};
  const Sensor &sn = kMap[c].sensors[s];
  const int32_t critical = isGpuDie(c, s) ? sn.criticalDeci : sn.criticalDeci - in.criticalMarginDeci;   // Policy::criticalDeci
  out.add(Role::warm, in.warmDeci, in.warmDeci - in.warmHystDeci, false);
  if (isCpuZone(c, s)) {
    if (in.gateEndDeci)
      out.add(Role::gate, in.gateEndDeci, in.gateOpenDeci < in.gateEndDeci ? in.gateOpenDeci : in.gateEndDeci - kCeilingHystDeci, false);
    if (in.boostStepDeci) out.add(Role::boostStep, in.boostStepDeci, in.boostStepDeci - kCeilingHystDeci, true);
    if (in.boostEndDeci) out.add(Role::boostEnd, in.boostEndDeci, in.boostEndDeci - kCeilingHystDeci, true);
    out.add(Role::limit, sensorHot(sn, in.junction), sensorRelease(sn, in.junction), true);
    if (in.proportional) {
      const int32_t fair = clusterJunctionStages(c, in.junction).fairEnter;
      out.add(Role::second, fair, fair - kCeilingHystDeci, true);
    }
    const int32_t cut = in.junction.cutDeci ? in.junction.cutDeci : sn.criticalDeci - in.junction.marginDeci;
    out.add(Role::cut, cut, cut - kCeilingHystDeci, true);
  } else if (isGpuDie(c, s)) {
    out.add(Role::limit, kGpuTargetDeci, kGpuTargetDeci - kGpuHystDeci, true);
    out.add(Role::second, kGpuEmergencyDeci, kGpuEmergencyDeci - kGpuHystDeci, true);
  } else {
    const int32_t passive = passiveOf(sn) < critical - 50 ? passiveOf(sn) : critical - 50;   // Policy::update
    out.add(Role::limit, passive, passive - passiveHystOf(sn), true);
  }
  out.add(Role::critical, critical, critical - in.criticalHystDeci, true);
  return out;
}

[[gnu::noinline]] inline void build(Table &t, const Limits &in)
{
  for (unsigned c = 0; c < kControllers; ++c)
    for (unsigned s = 0; s < kMap[c].count; ++s) t.list[c][s] = listFor(c, s, in);
}

// The trips reached at a reading, from those reached before.
inline uint8_t reach(const List &l, uint8_t was, int32_t deci)
{
  uint8_t now = 0;
  for (unsigned i = 0; i < l.count; ++i) {
    const Trip &trip = l.trip[i];
    if (deci >= (was & trip.bit() ? trip.release : trip.deci)) now |= trip.bit();
  }
  return now;
}

inline Window window(const List &l, uint8_t reached)
{
  Window w{kMinDeci, kMaxDeci};
  for (unsigned i = 0; i < l.count; ++i) {
    if (reached & l.trip[i].bit()) {
      if (l.trip[i].release - 1 > w.low) w.low = l.trip[i].release - 1;
    } else if (l.trip[i].deci < w.high) {
      w.high = l.trip[i].deci;
    }
  }
  return w;
}

// What the readings say, whatever the interrupts do: the consumers and the sweep timing work from this, never from an event.
class State {
 public:
  // After each sweep and after a change of the lists. A sensor without a usable reading keeps its trips.
  [[gnu::noinline]] void update(const Table &t, const Monitor &m)
  {
    any_ = polled_ = near_ = false;
    for (unsigned c = 0; c < kControllers; ++c)
      for (unsigned s = 0; s < kMap[c].count; ++s) {
        const List &l = t.list[c][s];
        uint8_t &r = reached_[c][s];
        if (m.usable(c, s)) {
          const int32_t d = m.deci(c, s);
          const uint8_t next = reach(l, r, d);
          if (next != r) ++changes_;
          r = next;
          for (unsigned i = 0; i < l.count; ++i) near_ |= l.trip[i].polled && d >= l.trip[i].deci - kNearDeci;
        }
        any_ |= r != 0;
        for (unsigned i = 0; i < l.count; ++i) polled_ |= l.trip[i].polled && (r & l.trip[i].bit());
      }
  }
  bool any() const { return any_; }         // some trip is reached
  bool polled() const { return polled_; }   // a polled trip is reached
  bool near() const { return near_; }       // a sensor within kNearDeci (10 C) of a polled trip
  uint32_t changes() const { return changes_; }   // counts the sensors whose reached set moved
  uint8_t reached(unsigned c, unsigned s) const { return reached_[c][s]; }

 private:
  uint8_t reached_[kControllers][kMaxSensors] = {};
  uint32_t changes_ = 0;
  bool any_ = false, polled_ = false, near_ = false;
};

}  // namespace pianothermal::trips

#endif
