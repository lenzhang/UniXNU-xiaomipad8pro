// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Adapted from onepluspad-2pro-macos e96b233, drivers/soc/thermal/ThermalEnvelope.h (DomainEnvelope::update, lerpDownPermille,
// rawStagePermille, packageCoupledPermille).
// The CPU junction ceiling of one SCMI performance domain as a 4-stage proportional closed loop (machdep.piano_cpufreq_prop_junction
// = 1, the default; 0 keeps Governor::thermal()'s step-wise ladder for A/B on one boot). Portable; host-tested by
// tests/junction_host.cpp.
//
// Why: the step-wise ladder moves an OPP index one level per 50 ms down and one per riseMs up between a trip and a single release
// point. Oryon's junction heats at ~200 C/s under an 8-core load (Cluster.h), and the TSENS hotspot keeps climbing for hundreds of
// ms after each drop, so the ladder walks the whole table (4320 -> 1689.6 MHz is 12 levels, ~600 ms) before the zone turns, then
// holds that deep level for as long as the zone stays in the release band. This loop instead maps the junction temperature to a
// per-mille ceiling of the domain's top OPP on a continuous curve, so a sustained load settles where heat in matches heat out.
//
// Stages at piano-cpufreq-hot 95 C (hotDeci 950 = kAnchorDeci: the step ladder's own trip), on the hottest cpu-* zone of the
// domain (deci-C; release in brackets):
//   Nominal   < 95.0 C                       1000 permille (4320 / 3532.8 MHz): a single-thread burst is never cut below 95 C;
//   Fair      95.0 .. 98.0 C   (92.0 C)       1000 -> 880 permille, linear (Prime 4320 -> 3801.6 MHz);
//   Serious   98.0 .. 101.0 C  (95.0 C)        880 -> 710 permille, linear (Prime 3801.6 -> 3072 MHz);
//   Critical  101.0 .. 104.5 C (98.0 C)        710 -> 450 permille, linear (Prime 3072 -> 1958.4 MHz), package-coupled: while
//                                              either domain is Critical both take the lower of the two ceilings;
//   Clamp     >= 104.5 C       (101.5 C)       the domain's hard-clamp OPP (Governor::setJunctionClampKhz: 1017.6 / 748.8 MHz).
// Nominal ends where the ladder trips, not 5 C under it (the 2026-12-14 Step 3.6.30 pad2 check: with Fair at 90 C a single
// Prime thread sitting at 90..95 C was held to 3513..3801 MHz, 1672 -> 1582 Geekbench, where the ladder gave it 4320 MHz).
// Another piano-cpufreq-hot shifts every threshold by clamp(hotDeci - 950, -15 C, +1.5 C; the up shift stops where the 104.5 C
// clamp entry meets the 106.0 C it never passes); the clamp entry is never above 106.0 C nor above the lowest stock passive
// trip of the domain's zones (105 C on both clusters), and Critical always starts under that trip, so no stage ever begins at or
// above the next. hotDeci 0 (the stock trips) anchors on that passive trip.
//
// Dynamics, all on elapsed milliseconds, never on poll counts (the sensor poll runs every 5 ms near a trip, every 100 ms on the
// governor's clock tier, 250 ms / 1 s cool):
//   - for Fair and Serious the control temperature follows the reading with tau = 1 s in both directions, a true EMA (bilinear
//     step 2 dt / (2 tau + dt), which compounds to the same 1 s tau at a 5 ms and a 100 ms poll; the reference's 100 ms tick
//     and coolDecayDiv 10). It does not snap to a spike: the hottest cpu-* zone of one Prime thread swings 74 <-> 99 C within
//     0.5 s (the 2026-12-14 Step 3.6.31 pad2 trace), and with heating at once the control sat peak-held at 92-99 C, in Fair,
//     where the release could not reach it (Geekbench CPU 1598/5948 against the ladder's 1664/6548 in the same boot, the ladder
//     comparing the same raw reading with a trip it never reached). Tracked with tau = 1 s the control sits near the swing's
//     mean (849..881 deci-C, 84.9..88.1 C, on that swing as a square wave);
//   - Critical and the Clamp are on the raw reading at once: from Critical's entry up the control is the reading itself in the
//     same update (the EMA and the reading, whichever is hotter), decaying from that peak with the same tau, so a reading at or
//     over 101.0 / 104.5 C cuts in that update, no slew and no tau behind a fast ramp. An 8-core load heats the junction at
//     ~200 C/s: on the EMA alone the plant model of tests/junction_host.cpp read 129.4 C before the first cut, and with the
//     reading taken from Critical's entry alone still 105.5 C and the clamp OPP (the EMA sat 23 C behind while the reading
//     crossed Fair and Serious in 75 ms). So a ramp takes the reading from Fair's entry as well, where the step ladder's own
//     trip is: a reading that has risen for 300 ms with no flat spell of 100 ms is an all-core ramp, not a burst (the swing
//     steps up within a poll and holds or falls back), and the model turns under the clamp entry again (104.0 C, no clamp);
//   - every lower ceiling applies in the same update as the control temperature's rise (no slew, no hold on the way down);
//   - after any downward clamp the ceiling holds 400 ms; then it rises at most 400 permille/s, and inside a stage only once
//     the control temperature is 3.0 C under the peak anchor (or under the stage's release point);
//   - a stage steps down one at a time, under its release point and only once the ceiling reached that stage's top;
//   - the package coupling's cap drops at once and rises at the same 400 permille/s when the other domain leaves Critical.
// Deviations from the reference: the stage table above (its 80/88/95/102 C entries throttle a single-thread burst); the control
// is an EMA under Critical's entry and the reading itself from there; a stage escalation never raises the ceiling; time-based
// instead of 100 ms ticks; the coupling takes the lower ceiling whichever domain is Critical and is slew-limited on release;
// the clamp may also be entered under criticalEnter when a zone's stock passive trip forces it.
#ifndef PIANO_THERMAL_PROPORTIONAL_JUNCTION_H
#define PIANO_THERMAL_PROPORTIONAL_JUNCTION_H
#include <stdint.h>

namespace pianothermal::junction {

enum class Stage : uint8_t { nominal = 0, fair = 1, serious = 2, critical = 3 };
inline const char *stageName(Stage s)
{
  return s == Stage::critical ? "critical" : s == Stage::serious ? "serious" : s == Stage::fair ? "fair" : "nominal";
}

constexpr int32_t kAnchorDeci = 950;                      // the stock 95 C trip (piano-cpufreq-hot's default until 12-15): Nominal ends there
constexpr int32_t kShiftMinDeci = -150, kShiftMaxDeci = 15;
constexpr int32_t kClampMaxDeci = 1060;                   // the clamp entry never above 106.0 C
constexpr int32_t kFairEnterDeci = 950, kFairReleaseDeci = 920, kSeriousEnterDeci = 980, kSeriousReleaseDeci = 950;
constexpr int32_t kCriticalEnterDeci = 1010, kCriticalReleaseDeci = 980, kClampEnterDeci = 1045, kClampHystDeci = 30;
constexpr uint32_t kFullPermille = 1000, kFairPermille = 880, kSeriousPermille = 710, kCriticalPermille = 450;
constexpr int32_t kRelaxDeadbandDeci = 30;
constexpr uint32_t kCoolTauMs = 1000, kReleaseHoldMs = 400, kUpSlewPermillePerS = 400;   // kCoolTauMs: heating and cooling
constexpr uint32_t kRampMs = 300, kRampPolls = 3, kRampFlatMs = 100;   // a ramp: the reading rose for this long over at
                                                          // least these many polls with no flat spell as long as kRampFlatMs
                                                          // (rising()); a burst of one thread never rises that long
constexpr uint32_t kMaxStepMs = 1000;                     // one update never advances the filter or the slew by more
constexpr uint64_t kPeerStaleMs = 2000;                   // a peer domain's loop older than this does not couple
constexpr uint32_t kOppTolerancePermille = 5;             // an OPP within 0.5 % of the top above the point still counts
constexpr int32_t kScale = 1000;                          // the control temperature in milli-deci-C

// The shift moves every threshold by the same amount, so the order below holds for every piano-cpufreq-hot; the clamp entry
// stays under 106.0 C and Critical under the cpu-* zones' 105 C stock passive trip, which caps the clamp entry (stagesFor).
static_assert(kFairEnterDeci == kAnchorDeci, "Nominal ends at the step ladder's trip");
static_assert(kFairReleaseDeci < kFairEnterDeci && kFairEnterDeci < kSeriousEnterDeci && kSeriousReleaseDeci < kSeriousEnterDeci &&
              kSeriousEnterDeci < kCriticalEnterDeci && kCriticalReleaseDeci < kCriticalEnterDeci && kCriticalEnterDeci < kClampEnterDeci,
              "each stage begins under the next");
static_assert(kClampEnterDeci + kShiftMaxDeci <= kClampMaxDeci, "the clamp entry never above 106.0 C");
static_assert(kCriticalEnterDeci + kShiftMaxDeci < 1050, "Critical starts under the cpu-* zones' 105 C stock passive trip");

struct Stages {
  int32_t fairEnter, fairRelease, seriousEnter, seriousRelease, criticalEnter, criticalRelease, clampEnter, clampRelease;
};

constexpr int32_t stageShiftDeci(int32_t hotDeci)
{
  const int32_t d = hotDeci - kAnchorDeci;
  return d < kShiftMinDeci ? kShiftMinDeci : d > kShiftMaxDeci ? kShiftMaxDeci : d;
}

// hotDeci: piano-cpufreq-hot x 10 (0: the stock trips); passiveDeci: the lowest stock passive trip of the domain's zones (0: none)
constexpr Stages stagesFor(int32_t hotDeci, int32_t passiveDeci)
{
  const int32_t s = stageShiftDeci(hotDeci > 0 ? hotDeci : passiveDeci > 0 ? passiveDeci : kClampMaxDeci);
  int32_t clamp = kClampEnterDeci + s;   // <= kClampMaxDeci (static_assert below)
  if (passiveDeci > 0 && clamp > passiveDeci) clamp = passiveDeci;
  return {kFairEnterDeci + s, kFairReleaseDeci + s, kSeriousEnterDeci + s, kSeriousReleaseDeci + s,
          kCriticalEnterDeci + s, kCriticalReleaseDeci + s, clamp, clamp - kClampHystDeci};
}

constexpr uint32_t lerpDownPermille(int32_t t, int32_t tStart, int32_t tEnd, uint32_t hi, uint32_t lo)
{
  if (t <= tStart) return hi;
  if (t >= tEnd || tEnd <= tStart) return lo;
  return hi - uint32_t(uint64_t(hi - lo) * uint64_t(t - tStart) / uint64_t(tEnd - tStart));
}

constexpr uint32_t rawPermille(Stage stage, bool clamp, int32_t t, const Stages &st)
{
  if (clamp) return 0;
  switch (stage) {
  case Stage::nominal: return kFullPermille;
  case Stage::fair: return lerpDownPermille(t, st.fairEnter, st.seriousEnter, kFullPermille, kFairPermille);
  case Stage::serious: return lerpDownPermille(t, st.seriousEnter, st.criticalEnter, kFairPermille, kSeriousPermille);
  case Stage::critical: return lerpDownPermille(t, st.criticalEnter, st.clampEnter, kSeriousPermille, kCriticalPermille);
  }
  return kFullPermille;
}
// a stage's top (where its curve starts) and bottom
constexpr uint32_t stageTopPermille(Stage s)
{
  return s == Stage::critical ? kSeriousPermille : s == Stage::serious ? kFairPermille : kFullPermille;
}
constexpr uint32_t stageLoPermille(Stage s)
{
  return s == Stage::critical ? kCriticalPermille : s == Stage::serious ? kSeriousPermille : s == Stage::fair ? kFairPermille
                                                                                                             : kFullPermille;
}
constexpr bool belowRelease(Stage s, int32_t c, const Stages &st)
{
  return s == Stage::nominal || (s == Stage::fair && c < st.fairRelease) || (s == Stage::serious && c < st.seriousRelease) ||
      (s == Stage::critical && c < st.criticalRelease);
}

constexpr uint32_t elapsedMs(uint64_t now, uint64_t last)
{
  return now <= last ? 0u : now - last >= kMaxStepMs ? kMaxStepMs : uint32_t(now - last);
}

class Loop {
 public:
  void reset()   // field by field: no temporary Loop in the caller's frame
  {
    control_ = anchorDeci_ = lastDeci_ = 0;
    ceiling_ = kFullPermille;
    carry_ = riseMs_ = risePolls_ = 0;
    holdUntilMs_ = lastMs_ = lastIncMs_ = 0;
    stage_ = Stage::nominal;
    clamp_ = init_ = forced_ = false;
  }

  // One reading (the hottest cpu-* zone of the domain, deci-C) at nowMs.
  [[gnu::noinline]] void update(int32_t tempDeci, const Stages &st, uint64_t nowMs)
  {
    const uint32_t dt = init_ ? elapsedMs(nowMs, lastMs_) : 0u;
    lastMs_ = nowMs;
    if (!init_) {
      seed(tempDeci, st, nowMs);
      return;
    }
    const bool ramp = rising(tempDeci, dt, nowMs);
    filter(tempDeci, dt);
    takeReadingAtOnce(tempDeci, st, ramp);
    const int32_t c = controlDeci();
    Stage next = stage_;
    if (c >= st.criticalEnter) next = Stage::critical;
    else if (c >= st.seriousEnter && next < Stage::serious) next = Stage::serious;
    else if (c >= st.fairEnter && next < Stage::fair) next = Stage::fair;
    const bool nextClamp = clamp_ || c >= st.clampEnter;
    if (nextClamp) next = Stage::critical;
    const bool escalated = next > stage_ || (nextClamp && !clamp_);
    const uint32_t raw = rawPermille(next, nextClamp, c, st);
    // Downward: at once, no slew; an escalation only re-arms the hold (it never raises the ceiling).
    if (escalated || raw < ceiling_) {
      stage_ = next;
      clamp_ = nextClamp;
      if (raw < ceiling_) ceiling_ = raw;
      anchorDeci_ = c;
      holdUntilMs_ = nowMs + kReleaseHoldMs;
      carry_ = 0;
      return;
    }
    if (raw == ceiling_ && !clamp_ && !belowRelease(stage_, c, st)) {
      if (c > anchorDeci_) anchorDeci_ = c;
      carry_ = 0;
      return;
    }
    if (nowMs < holdUntilMs_) {
      carry_ = 0;
      return;
    }
    // the slew accrues from the end of the hold, not over the part of this interval the hold covered
    const uint32_t slewMs = holdUntilMs_ && nowMs - holdUntilMs_ < dt ? uint32_t(nowMs - holdUntilMs_) : dt;
    const uint32_t units = kUpSlewPermillePerS * slewMs + carry_;
    uint32_t budget = units / 1000u;
    carry_ = units % 1000u;
    if (clamp_ && c < st.clampRelease) {
      clamp_ = false;
      // The ordinary clamp can jump to the Critical floor. A fault must slew from zero instead.
      if (!forced_ && ceiling_ < kCriticalPermille) {
        const uint32_t jump = kCriticalPermille - ceiling_;
        ceiling_ = kCriticalPermille;
        budget = budget > jump ? budget - jump : 0u;
      }
    }
    if (clamp_) {
      carry_ = 0;
      return;
    }
    const uint32_t stageRaw = rawPermille(stage_, false, c, st);
    const bool relax = anchorDeci_ - c >= kRelaxDeadbandDeci || belowRelease(stage_, c, st) || ceiling_ < stageLoPermille(stage_);
    if (relax && stageRaw > ceiling_ && budget) {
      const uint32_t step = stageRaw - ceiling_ < budget ? stageRaw - ceiling_ : budget;
      ceiling_ += step;
      budget -= step;
      if (ceiling_ >= stageRaw && !belowRelease(stage_, c, st)) anchorDeci_ = c;
    } else if (!relax && c > anchorDeci_) {
      anchorDeci_ = c;
    }
    // one stage down, under its release point, once the ceiling reached the stage's top
    Stage down = stage_;
    if (stage_ != Stage::nominal && belowRelease(stage_, c, st) && ceiling_ >= stageTopPermille(stage_))
      down = Stage(uint8_t(stage_) - 1u);
    if (down != stage_) {
      stage_ = down;
      const uint32_t downRaw = rawPermille(stage_, false, c, st);
      if (downRaw > ceiling_ && budget) ceiling_ += downRaw - ceiling_ < budget ? downRaw - ceiling_ : budget;
      if (ceiling_ >= downRaw) anchorDeci_ = c;
    }
    if (ceiling_ >= kCriticalPermille) forced_ = false;
  }

  // No usable reading or a cut: the caller takes the slowest level; the loop restarts from a zero ceiling and rises only at the
  // slew rate after the hold, from the next reading on.
  void force(uint64_t nowMs)
  {
    forced_ = true;
    ceiling_ = 0;
    holdUntilMs_ = nowMs + kReleaseHoldMs;
    lastMs_ = nowMs;
    carry_ = 0;
    riseMs_ = risePolls_ = 0;   // the chain of readings is broken: the next one is a first poll
    lastIncMs_ = nowMs - kRampFlatMs - 1u;
  }

  bool initialized() const { return init_; }
  Stage stage() const { return stage_; }
  bool clamped() const { return clamp_; }
  // The Perf clamp OPP exceeds its slowest level. Keep the forced zero ceiling while the clamp holds.
  bool useClampOpp() const { return clamp_ && !forced_; }
  uint32_t permille() const { return ceiling_; }
  uint64_t lastMs() const { return lastMs_; }
  int32_t controlDeci() const   // rounded up: never cooler than the filter
  {
    return control_ >= 0 ? (control_ + kScale - 1) / kScale : -((-control_) / kScale);
  }

 private:
  void seed(int32_t t, const Stages &st, uint64_t nowMs)
  {
    init_ = true;
    control_ = t * kScale;
    lastDeci_ = t;
    riseMs_ = risePolls_ = 0;
    lastIncMs_ = nowMs - kRampFlatMs - 1u;   // a first reading that repeats it is not a rise
    stage_ = t >= st.criticalEnter ? Stage::critical : t >= st.seriousEnter ? Stage::serious : t >= st.fairEnter ? Stage::fair
                                                                                                                : Stage::nominal;
    clamp_ = t >= st.clampEnter;
    if (clamp_) stage_ = Stage::critical;
    const uint32_t raw = rawPermille(stage_, clamp_, t, st);
    if (raw < ceiling_) ceiling_ = raw;   // a force() before the first reading keeps its zero ceiling
    anchorDeci_ = t;
    holdUntilMs_ = stage_ > Stage::nominal ? nowMs + kReleaseHoldMs : holdUntilMs_;
    carry_ = 0;
  }
  // A true EMA: the reading is tracked with tau = kCoolTauMs in both directions (bilinear step 2 dt / (2 tau + dt), truncated
  // toward zero, at least 1 milli-deci per update while a gap remains). Heating does not land at once: the hottest-zone reading
  // is spiky, and a control that took each spike sat at the peaks, above the Fair release, for as long as the bursts ran.
  void filter(int32_t t, uint32_t dt)
  {
    const int64_t gap = int64_t(t) * kScale - control_;
    int64_t step = gap * 2 * int64_t(dt) / (2 * int64_t(kCoolTauMs) + int64_t(dt));
    if (dt && step > -1 && step < 1) step = gap > 0 ? 1 : gap < 0 ? -1 : 0;
    control_ += int32_t(step);
  }
  // From Critical's entry up, and on a ramp from Fair's entry, the control is the reading itself, in the same update: the EMA
  // and the reading, whichever is hotter. It then decays from that peak with the same tau, so Critical, the clamp and their
  // curves are never a tau behind a fast ramp: an 8-core load heats the junction at ~200 C/s, and on the EMA alone the plant
  // model of tests/junction_host.cpp read 129.4 C before the first cut (105.5 C and the clamp with the reading taken from
  // Critical's entry alone: the EMA sat 23 C behind the ramp while the reading crossed Fair and Serious in 75 ms; 104.0 C and
  // no clamp once a ramp takes the reading from Fair's entry as well). Under those the EMA alone stands: the 74 <-> 99 C swing
  // never reaches Critical's entry and is never a ramp.
  void takeReadingAtOnce(int32_t t, const Stages &st, bool ramp)
  {
    if ((t >= st.criticalEnter || (ramp && t >= st.fairEnter)) && t * kScale > control_) control_ = t * kScale;
  }
  // A ramp: at no poll in the last kRampMs has the reading stood still for kRampFlatMs, over at least kRampPolls polls. The
  // spiky zone of one thread steps up within a poll and holds or falls back (the 2026-12-14 Step 3.6.31 pad2 trace: 74 <-> 99 C
  // within 0.5 s; a burst on a zone at 78-87 C read 14 C more one poll later), so its rises never last that long, while an
  // all-core load's reading rises for hundreds of ms. The flat spell is tolerated because a deci-C reading rises by 0 or 1 a
  // poll on a 20 C/s ramp; the poll count keeps one or two polls of a 250 ms / 1 s tier from reading as a ramp.
  bool rising(int32_t t, uint32_t dt, uint64_t nowMs)
  {
    if (t > lastDeci_) lastIncMs_ = nowMs;
    const bool up = t >= lastDeci_ && nowMs - lastIncMs_ <= kRampFlatMs;
    lastDeci_ = t;
    if (!up) {
      riseMs_ = 0;
      risePolls_ = 0;
      return false;
    }
    riseMs_ += dt;
    return ++risePolls_ >= kRampPolls && riseMs_ >= kRampMs;
  }

  int32_t control_ = 0, anchorDeci_ = 0, lastDeci_ = 0;
  uint32_t ceiling_ = kFullPermille, carry_ = 0, riseMs_ = 0, risePolls_ = 0;
  uint64_t holdUntilMs_ = 0, lastMs_ = 0, lastIncMs_ = 0;
  Stage stage_ = Stage::nominal;
  bool clamp_ = false, init_ = false, forced_ = false;
};

// Package coupling: while either Oryon domain is Critical, both take the lower ceiling (a clamped peer shares Critical's floor,
// not its own clamp OPP). A peer that never read, or stopped reading, does not couple. peerShare is the peer's cap on this domain
// (kFullPermille: none); coupledPermille the instantaneous result.
inline uint32_t peerShare(const Loop &own, const Loop *peer, uint64_t nowMs)
{
  if (!peer || !peer->initialized() || nowMs > peer->lastMs() + kPeerStaleMs) return kFullPermille;
  if (own.stage() != Stage::critical && peer->stage() != Stage::critical) return kFullPermille;
  return peer->clamped() ? kCriticalPermille : peer->permille();
}
inline uint32_t coupledPermille(const Loop &own, const Loop *peer, uint64_t nowMs)
{
  const uint32_t share = peerShare(own, peer, nowMs);
  return share < own.permille() ? share : own.permille();
}

// The coupling as the governor applies it: the peer's cap drops at once and rises at kUpSlewPermillePerS like the loop's own
// ceiling, so a peer leaving Critical does not lift this domain in one step.
class Coupling {
 public:
  void reset()
  {
    cap_ = kFullPermille;
    lastMs_ = 0;
    init_ = false;
  }
  uint32_t apply(const Loop &own, const Loop *peer, uint64_t nowMs)
  {
    const uint32_t share = peerShare(own, peer, nowMs);
    const uint32_t dt = init_ ? elapsedMs(nowMs, lastMs_) : 0u;
    init_ = true;
    lastMs_ = nowMs;
    if (share <= cap_) {
      cap_ = share;
    } else {
      const uint32_t up = kUpSlewPermillePerS * dt / 1000u;
      cap_ = share - cap_ <= up ? share : cap_ + up;
    }
    return own.permille() < cap_ ? own.permille() : cap_;
  }
  uint32_t cap() const { return cap_; }

 private:
  uint32_t cap_ = kFullPermille;
  uint64_t lastMs_ = 0;
  bool init_ = false;
};

// The level for a ceiling on a table of kHz, slowest first: the top at 1000 permille, the clamp level when clamped, else the
// fastest level at or under permille (+ kOppTolerancePermille) of the top's kHz (the slowest when none is).
inline unsigned ceilingLevel(const uint32_t *khz, unsigned count, uint32_t permille, bool clamped, uint32_t clampKhz)
{
  if (!count) return 0;
  const unsigned top = count - 1u;
  uint64_t cap;
  if (clamped) cap = clampKhz;
  else if (permille >= kFullPermille) return top;
  else cap = uint64_t(khz[top]) * (permille + kOppTolerancePermille) / kFullPermille;
  unsigned found = 0;
  for (unsigned i = 0; i < count; ++i)
    if (khz[i] <= cap) found = i;
  return found;
}

}  // namespace pianothermal::junction

#endif
