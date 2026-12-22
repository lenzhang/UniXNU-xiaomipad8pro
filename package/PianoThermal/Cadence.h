// SPDX-License-Identifier: GPL-2.0-or-later
// PianoThermal: when the thermal thread reads the sensors. Portable; host-tested by tests/cadence_host.cpp and tests/thermal_events.cpp.
// docs/drivers/thermal.md section 13.
//
// The TSENS threshold interrupts say when a limit is crossed (TsensIrq.h). The thread reads the sensors on a timer only while a
// polled trip is reached (Linux: passive polling). Everything else here is the stall detector for an interrupt that never comes:
//   trip    5 ms (piano-thermal-fast-ms): a polled trip is reached, a cluster is still limited, or a sensor read past its window
//           with no interrupt yet;
//   guard   100 ms, the sweep period the governor always had, while something can heat the die faster than the rest period sees or
//           the interrupt path is not proven; 50 ms while any trip is reached, so that a lost interrupt at the next trip costs no
//           more overshoot than a 100 ms sweep from below the first one did. The first guard comes 50 ms after its reason starts,
//           and only if the reason still holds then: one short load step reads no sensor;
//   rest    5 s (piano-thermal-irq-poll-ms).
// Nothing here takes a scheduler, input, ADC or knob event: those wake the thread for frequency work and never make a sweep due.
#ifndef PIANO_THERMAL_CADENCE_H
#define PIANO_THERMAL_CADENCE_H
#include <stdint.h>

namespace pianothermal {

enum class Sweep : uint8_t { none, start, irq, trip, guard, rest };
constexpr unsigned kSweeps = 6;
inline const char *sweepName(Sweep s)
{
  switch (s) {
    case Sweep::none: return "none";
    case Sweep::start: return "start";
    case Sweep::irq: return "irq";
    case Sweep::trip: return "trip";
    case Sweep::guard: return "guard";
    case Sweep::rest: return "rest";
  }
  return "?";
}

struct SweepNeed {
  bool trip = false;    // poll: see above
  bool guard = false;   // a core or the GPU at work, a sensor without a reading, or an interrupt path that is not proven
  bool warm = false;    // some trip is reached
};

class SweepClock {
 public:
  static constexpr uint32_t kGuardMs = 100, kWarmGuardMs = 50, kFirstGuardMs = 50;

  void configure(uint32_t tripMs, uint32_t restMs)
  {
    tripNs_ = uint64_t(tripMs) * kMs;
    restNs_ = uint64_t(restMs) * kMs;
  }

  // At the start of a pass: why the sensors are read now, or none. guardHolds: the guard's reason as seen at this moment.
  Sweep due(uint64_t now, bool start, bool irq, bool guardHolds)
  {
    if (start || now < last_) return Sweep::start;
    if (irq) return Sweep::irq;
    if (need_.trip && now - last_ >= tripNs_) return Sweep::trip;
    if (guardAt_ && now >= guardAt_) {
      if (guardHolds || need_.warm) return Sweep::guard;
      guardAt_ = 0;
      need_.guard = false;   // a later reason starts anew
    }
    return now - last_ >= restNs_ ? Sweep::rest : Sweep::none;
  }

  // The sensors were read at `now`.
  void swept(uint64_t now)
  {
    last_ = now;
    guardAt_ = 0;
  }

  // At the end of the pass, with what it found.
  void settle(uint64_t now, const SweepNeed &need)
  {
    const bool guard = need.guard || need.warm;
    if (!guard) {
      guardAt_ = 0;
    } else if (!guardAt_ || (need.warm && !need_.warm)) {
      // The guard runs on from the last sweep when that one was its own; it starts anew when its reason has just appeared.
      const uint64_t period = uint64_t(need.warm ? kWarmGuardMs : kGuardMs) * kMs;
      const bool running = need_.guard || need_.warm;
      const uint64_t at = running ? last_ + period : now + uint64_t(kFirstGuardMs) * kMs;
      if (!guardAt_ || at < guardAt_) guardAt_ = at;
    }
    need_ = need;
  }

  // The time of the next sweep: the thread's wait never goes past it.
  uint64_t next() const
  {
    uint64_t at = last_ + restNs_;
    if (guardAt_ && guardAt_ < at) at = guardAt_;
    if (need_.trip && last_ + tripNs_ < at) at = last_ + tripNs_;
    return at;
  }

  // The period in force, for machdep.piano_cpufreq_state.
  uint32_t periodMs() const
  {
    return uint32_t((need_.trip ? tripNs_ : need_.warm ? uint64_t(kWarmGuardMs) * kMs : need_.guard ? uint64_t(kGuardMs) * kMs : restNs_) / kMs);
  }
  const SweepNeed &need() const { return need_; }

 private:
  static constexpr uint64_t kMs = 1000000ull;
  uint64_t tripNs_ = 5 * kMs, restNs_ = 5000 * kMs;
  uint64_t last_ = 0, guardAt_ = 0;
  SweepNeed need_;
};

// The guard's load reason: a core at work, or the GPU. From the DDR vote's first tier (200 per mille, the first level a load event
// reports; Schedutil.h LoadArm) until it is under 150, so that a load that sits at the line does not start the guard over and over.
class AtWork {
 public:
  static constexpr uint32_t kOnPermille = 200, kOffPermille = 150;
  bool update(uint32_t permille) { return on_ = permille >= (on_ ? kOffPermille : kOnPermille); }
  bool on() const { return on_; }

 private:
  bool on_ = false;
};

// The thread's wait: the earliest of the sweep and the one-shot deadlines, in whole ms rounded up, at least 1.
class Wake {
 public:
  explicit Wake(uint64_t now) : now_(now) {}
  void at(uint64_t ns)
  {
    if (ns && ns < at_) at_ = ns;
  }
  void in(uint64_t ns) { at(now_ + ns); }
  uint32_t ms(uint64_t now) const
  {
    if (at_ <= now) return 1;
    const uint64_t wait = (at_ - now + 999999ull) / 1000000ull;
    return wait > 3600000ull ? 3600000u : uint32_t(wait);
  }

 private:
  uint64_t now_, at_ = ~0ull;
};

}  // namespace pianothermal

#endif
