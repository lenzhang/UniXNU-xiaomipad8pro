// SPDX-License-Identifier: GPL-2.0-or-later
// PianoThermal: the CPU frequency policy of one SCMI performance domain (cluster 0 = cpu0-5, cluster 1 = cpu6-7). Portable (levels as
// kHz, slowest first, as scmi::Domain keeps them); host-tested by tests/thermal_host.cpp.
//
// piano-cpufreq=2 (fixed): the domain sits at the fastest level <= its cap (piano-cpufreq-cap0/cap1, default Ubuntu's Power Saver
//   profile: 1785.6 / 1958.4 MHz) and <= its sustained level; only the thermal limit moves it. The A/B "battery level" against
//   PianoPower's 30 s battery current.
// piano-cpufreq=3 (governor), one load decision per tick (piano-cpufreq-tick-ms, 100 ms):
//   busy    the busiest core of the cluster, per mille (XNU's per-processor active time, PianoThermal.cpp);
//   want    the slowest level >= current kHz x busy / target (target 80 %: schedutil's 1.25 margin); at >= 90 % busy at least the
//           hispeed level (piano-cpufreq-hispeed0/1) so a burst does not climb 1.25x per tick from the floor; an idle cluster
//           (busy ~0) gets the slowest level;
//   up      at once; down only after downTicks ticks in a row that wanted less, to the fastest of what those ticks wanted;
//   ceiling min(sustained (Linux: boost off), piano-cpufreq-cap0/1 when given, the power cap: Ubuntu's Power Saver caps on battery
//           or when the power source is unknown (piano-cpufreq-bat0/1), its Balanced caps on external power (-ac0/1: 3532.8 /
//           4089.6 MHz), the thermal limit); floor piano-cpufreq-min0/1. A ceiling that drops applies at once.
// thermal limit (both modes; thermal() is called on every sensor poll): with setProportionalJunction(true) (PianoThermal.cpp:
//   machdep.piano_cpufreq_prop_junction, default 0) the 4-stage proportional closed loop of ProportionalJunction.h; else a
//   step_wise ladder (thermalLadder) per poll, decided per cpu-* zone on that zone's own trend (Linux: one instance per zone) with
//   the deepest zone target applied (the cooling device's max over its instances); the rules below are per zone: tripped is set at
//   hotExcessDeci >= 0 (piano-cpufreq-hot, 95 C in every power state: the stock die trip, Envelope.h kMaxJunctionC;
//   never above a zone's stock passive trip, 105/118 C; 0 = stock trips)
//   and cleared only when under the active release point and falling (limit -> top). At/over the
//   trip: first crossing, unknown trend, rising, or >= trip + 5 C backstop -> one level down; falling -> one level up (never
//   above top-1); stable -> hold. Tripped under the trip: falling -> one level up to top (in band) or clear (under release);
//   rising/stable -> hold. Not tripped -> top. At most one level per call; invalid reading or cut -> slowest at once, tripped.
// busy is the active ticks without PianoThermal's own work (busyPermilleActive), averaged over CoreLoad's trailing 50 ms at the 5 ms
// poll (30 ms for a sustained heavy burst); a window with the per-core clock measurement in it is dropped.
#ifndef PIANO_THERMAL_GOVERNOR_H
#define PIANO_THERMAL_GOVERNOR_H
#include <stdint.h>
#include "ProportionalJunction.h"

namespace pianothermal {

enum class CpuMode : uint8_t { off = 0, report = 1, fixed = 2, govern = 3 };
enum class PowerSource : uint8_t { unknown, battery, external };

inline const char *powerName(PowerSource p)
{
  return p == PowerSource::external ? "on power" : p == PowerSource::battery ? "on battery" : "power unknown (battery caps)";
}

// PianoPolicy's power profile (docs/policy.md 5.2, the platform function "piano-thermal-profile"): 0 the caps by the power source
// (as without PianoPolicy), 1 Power Saver whatever the source (the battery caps, -bat0/-bat1), 2 Balanced whatever the source (the
// external-power caps, -ac0/-ac1), 3 High Power (macOS Energy Mode's High Power, docs/policy.md 12: the external-power caps whatever
// the source, and with the perf policy >= 1 the clusters' top levels as the perf cap, no skin table, over sustained allowed:
// perf::highPowerCap; the thermal limit on top as always). The governor (mode 3) is handed profilePower() instead of the measured
// source; the fixed level (mode 2) has no power caps and so ignores it. kProfileMax is published as piano-thermal-profiles.
enum class Profile : uint8_t { bySource = 0, saver = 1, balanced = 2, performance = 3 };
constexpr uint32_t kProfileMax = 3;
inline bool profileValid(uintptr_t mode) { return mode <= kProfileMax; }
inline PowerSource profilePower(PowerSource measured, Profile p)
{
  return p == Profile::saver ? PowerSource::battery
         : p == Profile::balanced || p == Profile::performance ? PowerSource::external
                                                                : measured;
}
inline const char *profileName(Profile p)
{
  return p == Profile::saver ? "Power Saver" : p == Profile::balanced ? "Balanced" : p == Profile::performance ? "High Power"
                                                                                                                : "by the power source";
}

constexpr uint32_t kAndroidBaseKhz[] = {2400000, 2438400};
constexpr uint32_t kAndroidNextKhz[] = {2745600, 2649600};

inline bool androidCpuArmed(CpuMode mode, uint32_t cap0Mhz, uint32_t cap1Mhz)
{
  return mode == CpuMode::govern && cap0Mhz == 2400 && cap1Mhz == 2438;
}

inline bool androidCpuRequestValid(int value) { return value == 0 || value == 1; }
inline int androidCpuLpmValue(unsigned bits, uint64_t value) { return bits == 32 && value <= 1 ? int(value) : -1; }

struct AndroidCpuInput {
  bool armed, requested, domains, valid, boost, sleeping;
  PowerSource source;
  Profile profile;
  int lpm;   // -1: unavailable or invalid PianoPolicy property
};

struct AndroidCpuSelection {
  bool enabled;
  PowerSource power;
  bool highPower;
};

inline AndroidCpuSelection androidCpuSelection(const AndroidCpuInput &in, bool perfMode = true)
{
  PowerSource power = in.armed || perfMode ? profilePower(in.source, in.profile) : in.source;
  if (in.armed && (in.source != PowerSource::external || in.lpm != 0)) power = PowerSource::battery;
  const bool enabled = in.armed && in.requested && in.domains && in.valid && !in.boost && !in.sleeping &&
      in.source == PowerSource::external && power == PowerSource::external && in.lpm == 0;
  return {enabled, power, in.profile == Profile::performance && (!in.armed || power == PowerSource::external)};
}

// A system sleep (docs/power.md 4, PianoPowerContract.h): off parks the thread (no SCMI request, no TSENS read in flight) and, with
// piano-thermal-sleep-mask=1, masks the threshold interrupts (piano_thermal_suspend_prepare); on puts back what that off masked
// (piano_thermal_suspend_finish), then the thread runs again (its first zone update follows at once). A second off, or an on
// without an off (the power tree's first on), does nothing; a prepare that answered -1 (another caller prepared first) is not
// finished here.
struct SleepSteps {
  bool park = false, mask = false, finish = false, unpark = false;
};
class SleepPlan {
 public:
  explicit SleepPlan(bool mask = false) : mask_(mask) {}
  SleepSteps off()
  {
    SleepSteps s;
    if (asleep_) return s;
    asleep_ = true;
    masked_ = mask_;
    s.park = true;
    s.mask = mask_;
    return s;
  }
  void maskResult(int prepared)
  {
    if (prepared < 0) masked_ = false;
  }
  SleepSteps on()
  {
    SleepSteps s;
    if (!asleep_) return s;
    asleep_ = false;
    s.finish = masked_;
    s.unpark = true;
    masked_ = false;
    ++wakes_;
    return s;
  }
  bool asleep() const { return asleep_; }
  uint32_t wakes() const { return wakes_; }

 private:
  bool mask_, asleep_ = false, masked_ = false;
  uint32_t wakes_ = 0;
};

inline bool responsiveCpuLoad(Profile profile, bool perfMax) { return profile == Profile::performance || perfMax; }

// HID/app events can interrupt the worker's wait. High Power and PerfMax also check for unsignalled
// bursts every 20 ms at rest with the default active tick, including while the display is dark.
class ActivityCadence {
 public:
  static constexpr uint32_t kIdleMs = 100, kHighPowerIdleMs = 20;
  static constexpr uint64_t kLoadHoldNs = 200000000ull;

  void observe(uint64_t now, int32_t domain0, int32_t domain1)
  {
    // The first observation after a missing window gets the active cadence too.
    if (domain0 < 0 || domain1 < 0 || domain0 >= 350 || domain1 >= 350) lastBusyNs_ = now;
  }
  void reset() { lastBusyNs_ = 0; }
  // High Power's 20 ms rest check finds a burst nothing signalled, also with the scheduler's event-driven requests on: those do
  // not raise the clock for a new busy thread before its utilisation builds. Measured on pad2 (K1 RAM proof 2026-12-21, a 1.2 s
  // busy child after 3 s idle, 5 trials): with the check dropped under event-driven requests the first rung came 43-47 ms after
  // the step in 4 of 5 trials (control 7-17 ms) and the top rung 120-132 ms (control 31-38 ms), for 53.6 -> 14.1 load samples/s
  // and 254 -> 212 kernel idle wakeups/s at a settled idle desktop. The check stays: responsiveness first.
  static bool restProbe(bool responsive, bool eventDriven) { (void)eventDriven; return responsive; }
  uint32_t period(uint64_t now, uint32_t activeMs, uint64_t inputNs, uint32_t inputMs,
                  uint64_t launchNs, uint32_t launchMs, bool responsive = false) const
  {
    const uint32_t idleMs = responsive ? kHighPowerIdleMs : kIdleMs;
    if (activeMs >= idleMs || recent(now, lastBusyNs_, kLoadHoldNs) ||
        recent(now, inputNs, uint64_t(inputMs) * 1000000ull) || recent(now, launchNs, uint64_t(launchMs) * 1000000ull))
      return activeMs;
    return idleMs;
  }

 private:
  static bool recent(uint64_t now, uint64_t event, uint64_t duration)
  {
    return event && duration && (event > now || now - event < duration);
  }
  uint64_t lastBusyNs_ = 0;
};

inline uint32_t pollDelayMs(uint64_t now, uint64_t last, uint32_t periodMs)
{
  if (now < last) return 1;
  const uint64_t elapsed = (now - last) / 1000000ull;
  return elapsed >= periodMs ? 1 : periodMs - uint32_t(elapsed);
}

// At rest the load sample rides the sensor sweep, one worker wake instead of two (2026-12-20). The load period and the sweep
// period are both 100 ms at a cool idle but keep independent phases, so the worker woke twice per 100 ms. A rest load due up to
// half its period before the next sweep waits for that sweep (restLoadWaitMs); a sweep at least half a rest period after the last
// load takes the load with it while sweeps are sparse (restLoadWithSweep). The load interval at rest stays within 50..150 ms.
// The sweep's own timing is never changed, and an active load period (under ActivityCadence::kIdleMs) is never moved.
inline uint32_t restLoadWaitMs(uint32_t loadWaitMs, uint32_t sensorWaitMs, uint32_t loadPeriodMs)
{
  if (loadPeriodMs < ActivityCadence::kIdleMs || sensorWaitMs <= loadWaitMs || sensorWaitMs - loadWaitMs > loadPeriodMs / 2)
    return loadWaitMs;
  return sensorWaitMs;
}
inline bool restLoadWithSweep(bool sensorsDue, uint64_t loadWindowNs, uint32_t loadPeriodMs, uint32_t sweepPeriodMs)
{
  return sensorsDue && loadPeriodMs >= ActivityCadence::kIdleMs && sweepPeriodMs >= loadPeriodMs / 2 &&
         loadWindowNs >= uint64_t(loadPeriodMs) * 500000ull;
}

struct GovernorConfig {
  uint32_t capKhz = 0;          // 0: none (fixed mode needs one; PianoThermal.cpp gives the default)
  uint32_t batteryKhz = 0, externalKhz = 0;   // 0: none
  uint32_t floorKhz = 0;
  uint32_t hispeedKhz = 0;      // 0: no hispeed jump
  uint32_t targetPermille = 800, hispeedPermille = 900;
  uint32_t downTicks = 3;
  uint32_t stepMs = 10, riseMs = 1000;   // stepMs comes from the fast TSENS poll interval
};

constexpr uint32_t kMinPassiveStepMs = 50;
inline uint32_t passiveStepMs(uint32_t pollMs) { return pollMs < kMinPassiveStepMs ? kMinPassiveStepMs : pollMs; }

struct TickInput {
  uint32_t busyPermille;   // governor only
  PowerSource power;
  uint32_t demandKhz = 0;  // the WALT-like demand (Perf.h WaltCore; kHz-equivalent work): when set, the need is demand / target
  uint64_t windowNs = 0, downHoldNs = 0;  // adaptive perf: elapsed time, rather than a fixed number of equal-size windows
};

// Each cpu-* zone of a cluster for one poll, in map order: its reading and its own trip and release point. Cluster.h
// clusterThermal fills it beside the cluster's ThermalInput; the Governor bound to it (Governor::bindZones) decides its step_wise
// ladder per zone from it (Linux: one step_wise instance per zone, the cooling device takes the deepest target). Kept outside
// ThermalInput so that the input stays small in the callers' 384-byte frames.
struct ZoneReadings {
  static constexpr unsigned kMax = 12;
  uint8_t count = 0;
  int16_t deci[kMax] = {}, hotDeci[kMax] = {}, releaseDeci[kMax] = {};
};

// The cluster's temperature against its trips (Cluster.h computes it from a poll).
struct ThermalInput {
  bool valid;                // every cooling-zone sensor for the cluster has a fresh reading
  int32_t hotExcessDeci;     // max over the sensors of reading - passive trip: >= 0 is at or over the trip
  int32_t releaseExcessDeci; // max over the sensors of reading - (passive trip - hysteresis): < 0 is under the release point
  bool cut;                  // a sensor at the critical threshold, or PianoThermal's critical state
  int32_t hottestDeci = -100000;  // max absolute reading, independent of the sensors' individual trips
};

// Back off after consecutive firmware refusals. A limit violation always gets an immediate request.
class ScmiRetry {
 public:
  static constexpr unsigned kRefusalLimit = 20;
  static constexpr uint64_t kBackoffNs = 1000000000ull;

  bool exceedsCeiling(unsigned current, unsigned ceiling) const { return current > ceiling || possibleLevel_ > ceiling; }

  bool shouldRequest(unsigned current, unsigned target, unsigned ceiling, uint64_t nowNs, bool reassert = false) const
  {
    return target <= ceiling && (current != target || uncertain_ || reassert) && (exceedsCeiling(current, ceiling) ||
        consecutive_ < kRefusalLimit || (nowNs >= lastRefusalNs_ && nowNs - lastRefusalNs_ >= kBackoffNs));
  }

  // True on entry to backoff, for the log. A failed retry starts a fresh interval.
  bool refused(uint64_t nowNs)
  {
    lastRefusalNs_ = nowNs;
    if (consecutive_ == kRefusalLimit) return false;
    return ++consecutive_ == kRefusalLimit;
  }

  // The firmware may have acted even if the reply was lost. Back off ordinary requests immediately.
  void transportFailed(uint64_t nowNs, unsigned attempted)
  {
    uncertain_ = true;
    if (attempted > possibleLevel_) possibleLevel_ = attempted;
    lastRefusalNs_ = nowNs;
    consecutive_ = kRefusalLimit;
  }

  void observed() { uncertain_ = false; possibleLevel_ = 0; }
  bool uncertain() const { return uncertain_; }
  void accepted() { consecutive_ = 0; observed(); }
  void rebase(uint64_t nowNs) { lastRefusalNs_ = nowNs; }

 private:
  uint64_t lastRefusalNs_ = 0;
  unsigned consecutive_ = 0, possibleLevel_ = 0;
  bool uncertain_ = false;
};

// The state word combines the lease deadline with independent admission bits. A write racing
// with suspend or sensor invalidation cannot install a lease past that transition.
class PerfMaxLease {
 public:
  enum Condition : uint64_t { awake = 1, guarded = 2 };
  static constexpr unsigned kMaxSeconds = 1800;

  void permit(Condition condition, bool allowed)
  {
    uint64_t old = load();
    for (;;) {
      const uint64_t next = allowed ? old | condition : old & (kReady & ~uint64_t(condition));
      if (next == old || replace(old, next)) return;
    }
  }

  void updateGuard(bool settable, bool critical, bool batteryCritical, const ThermalInput &first, const ThermalInput &second)
  {
    permit(guarded, settable && !critical && !batteryCritical && first.valid && second.valid && !first.cut && !second.cut);
  }

  bool set(unsigned seconds, uint64_t nowMs)
  {
    uint64_t old = load();
    for (;;) {
      if (seconds && (old & kReady) != kReady) return false;
      const unsigned duration = seconds == 1 || seconds > kMaxSeconds ? kMaxSeconds : seconds;
      const uint64_t deadline = duration ? nowMs + uint64_t(duration) * 1000 : 0;
      if (replace(old, (deadline << 2) | (old & kReady))) return true;
    }
  }

  // The poll thread handles expiration. A scheduler callback must never
  // spin on a lease update or override a newly installed maximum request.
  bool pending() const { return (load() >> 2) != 0; }

  bool active(uint64_t nowMs)
  {
    uint64_t old = load();
    while (const uint64_t deadline = old >> 2) {
      if (nowMs < deadline) return true;
      if (replace(old, old & kReady)) break;
    }
    return false;
  }

 private:
  static constexpr uint64_t kReady = awake | guarded;
  uint64_t state_ = 0;
  uint64_t load() const { return __atomic_load_n(&state_, __ATOMIC_ACQUIRE); }
  bool replace(uint64_t &old, uint64_t next)
  {
    return __atomic_compare_exchange_n(&state_, &old, next, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
  }
};

// Independent experiments during a guarded maximum lease. Keep the same
// skin, battery, junction and bus policy regardless of the load decision.
struct PerfMaxOptions {
  static constexpr unsigned kLightBase = 1, kFastCheck = 2, kConfirmPrime = 4, kRetryTop = 8;
  unsigned bits = 0;

  // Half a CPU across the six base cores also catches a migrating worker.
  // Between load samples retain the prior decision. A missing load window
  // is not evidence that the cluster is idle.
  bool pin(unsigned domain, bool lease, bool loadTick, int32_t busiest, unsigned total, bool previous) const
  {
    if (!lease || domain || !(bits & kLightBase)) return lease;
    if (!loadTick) return previous;
    return busiest < 0 || busiest >= 500 || total >= 500;
  }

  uint32_t checkMs(bool lease, uint32_t ordinaryMs) const
  {
    return lease && (bits & kFastCheck) && ordinaryMs > 250 ? 250 : ordinaryMs;
  }

  bool confirmPrime(bool lease, PowerSource measured, bool dark) const
  {
    return lease && (bits & kConfirmPrime) && measured == PowerSource::external && !dark;
  }
};

// Charge the preceding policy interval once, including irregular sensor-only
// polls. LEVEL_GET samples may change the legacy residency bins, but never
// the accepted request. None of these times measures hardware clock cycles.
class PerfMaxStats {
 public:
  void tick(uint64_t nowMs, bool active, bool topRequest, bool limited, bool light)
  {
    if (active_ && nowMs > lastMs_) {
      const uint64_t dt = nowMs - lastMs_;
      elapsedMs_ += dt;
      if (top_) topMs_ += dt;
      if (limited_) limitedMs_ += dt;
      if (light_) lightMs_ += dt;
    }
    lastMs_ = nowMs;
    active_ = active;
    top_ = topRequest;
    limited_ = limited;
    light_ = light;
  }

  void rebase() { active_ = false; }  // never bill the sleep gap
  uint64_t elapsedMs() const { return elapsedMs_; }
  uint64_t topMs() const { return topMs_; }
  uint64_t limitedMs() const { return limitedMs_; }
  uint64_t lightMs() const { return lightMs_; }

 private:
  uint64_t lastMs_ = 0, elapsedMs_ = 0, topMs_ = 0, limitedMs_ = 0, lightMs_ = 0;
  bool active_ = false, top_ = false, limited_ = false, light_ = false;
};

inline bool validHispeedMhz(int value, uint32_t minKhz, uint32_t maxKhz)
{
  return value == 0 || (value >= int(minKhz / 1000) && value <= int(maxKhz / 1000));
}

inline uint32_t hispeedKhz(uint32_t overrideMhz, uint32_t bootMhz, bool highPowerDefault, uint32_t topKhz)
{
  return overrideMhz ? overrideMhz * 1000 : highPowerDefault ? topKhz : bootMhz * 1000;
}

// LEVEL_GET can lag an accepted command. Keep that command as the ramp base on
// an under-read, but always treat a higher observed level as a possible violation.
class ScmiReadback {
 public:
  enum class Direction { match, under, over };
  struct Counts {
    uint32_t checks = 0, mismatches = 0, under = 0, over = 0;
    uint32_t postChecks = 0, postMatches = 0;
  };
  static constexpr uint64_t kSettleNs = 100000000ull;
  static constexpr uint64_t kFirstRetryNs = 2000000000ull, kMaxRetryNs = 16000000000ull;

  void accepted(unsigned level, uint64_t now, bool reassert = false)
  {
    awaitingCheck_ = reassert;
    if (level != requested_) retryDelayNs_ = 0;
    requested_ = level;
    issuedNs_ = now;
    underSamples_ = 0;
  }

  void rebase(unsigned level, uint64_t now)
  {
    retryDelayNs_ = 0;
    accepted(level, now);
  }

  unsigned controlLevel(unsigned observed) const { return requested_ > observed ? requested_ : observed; }
  // Compare only the next GET after an accepted reassertion. A missing
  // response, a new command or a sleep transition breaks the pair.
  Direction observed(unsigned level, Counts &counts, uint64_t now, bool settledTransport)
  {
    if (awaitingCheck_ && settledTransport && settled(now)) {
      __atomic_fetch_add(&counts.postChecks, 1u, __ATOMIC_RELAXED);
      if (level == requested_) __atomic_fetch_add(&counts.postMatches, 1u, __ATOMIC_RELAXED);
    }
    awaitingCheck_ = false;
    ++counts.checks;
    if (level == requested_) return Direction::match;
    ++counts.mismatches;
    if (level < requested_) {
      ++counts.under;
      return Direction::under;
    }
    ++counts.over;
    return Direction::over;
  }
  unsigned requested() const { return requested_; }
  void missed() { underSamples_ = 0; awaitingCheck_ = false; }

  // Bring forward only the confirmation of a single settled under-read.
  // A persistent clamp keeps the normal GET cadence after the first retry.
  uint32_t checkMs(uint32_t normal, bool confirm, unsigned domain, unsigned top) const
  {
    if (confirm && domain == 1 &&
        requested_ == top && underSamples_ == 1 && !retryDelayNs_ && normal > 125) return 125;
    return normal;
  }

  // A nonzero retryTop authorizes further attempts only at that exact OPP.
  // Back off from the attempt, even if LEVEL_SET is refused. A failed GET
  // or loss of eligibility breaks the sample pair without shortening backoff.
  bool shouldReassert(unsigned observed, unsigned ceiling, uint64_t now, bool settledTransport, unsigned retryTop = 0)
  {
    if (!settledTransport || !settled(now) || controlLevel(observed) > ceiling) {
      underSamples_ = 0;
      return false;
    }
    if (observed >= requested_) {
      underSamples_ = 0;
      if (observed == requested_) retryDelayNs_ = 0;
      return false;
    }
    if (retryDelayNs_ && (retryTop != requested_ || ceiling != retryTop || now < lastAttemptNs_)) {
      underSamples_ = 0;
      return false;
    }
    if (underSamples_ < 2) ++underSamples_;
    if (underSamples_ < 2 || (retryDelayNs_ && now - lastAttemptNs_ < retryDelayNs_)) return false;
    underSamples_ = 0;
    lastAttemptNs_ = now;
    if (!retryDelayNs_) retryDelayNs_ = kFirstRetryNs;
    else if (retryDelayNs_ < kMaxRetryNs) retryDelayNs_ *= 2;
    return true;
  }

 private:
  bool settled(uint64_t now) const { return now >= issuedNs_ && now - issuedNs_ >= kSettleNs; }
  uint64_t issuedNs_ = 0, lastAttemptNs_ = 0, retryDelayNs_ = 0;
  unsigned requested_ = 0, underSamples_ = 0;
  bool awaitingCheck_ = false;
};

class Governor {
 public:
  // Out of line: the junction loop's state made the inlined member initialization grow the frames of callers that construct
  // governors (make_unique in the host fixtures) past the 384-byte limit. Every member has its initializer below.
  [[gnu::noinline]] Governor() {}
  // levels: kHz, slowest first; count >= 1; sustained: the index the firmware calls sustained; boot: the index found at start.
  void init(CpuMode mode, const GovernorConfig &config, const uint32_t *khz, unsigned count, unsigned sustained, unsigned boot)
  {
    mode_ = mode;
    config_ = config;
    androidCapKhz_ = 0;
    hardSet_ = above_ = false;
    hardKhz_ = perfKhz_ = boostFloorKhz_ = 0;
    rawWant_ = 0;
    count_ = uint8_t(count > kMax ? kMax : count ? count : 1);
    for (unsigned i = 0; i < count_; ++i) khz_[i] = khz[i];
    sustained_ = uint8_t(sustained < count_ ? sustained : count_ - 1u);
    level_ = uint8_t(boot < count_ ? boot : 0);
    limit_ = uint8_t(count_ - 1);
    clearDown();
    resetThermal();
  }

  // The thermal limit, from one poll of the sensors at nowMs. Returns true when the limit changed. peer: the other Oryon domain's
  // proportional loop (package coupling; null: none).
  bool thermal(const ThermalInput &in, uint64_t nowMs, const junction::Loop *peer = nullptr)
  {
    if (proportional_) return thermalProportional(in, nowMs, peer);
    return thermalLadder(in);
  }

  // The cluster's per-zone readings for the step_wise ladder (Cluster.h clusterThermal fills them beside each poll's input; null or
  // count 0: the ladder decides on the input's single hottest series as one zone). Each thermal() call reads them as they are then.
  void bindZones(const ZoneReadings *zones) { zones_ = zones; }

  // The two domains share one TSENS sweep. Update both local loops before either consumes a peer cap.
  // A skipped domain accrues no cooling time. Faults and the uncoupled ladder keep their single-domain path.
  [[gnu::noinline]] static void thermalPair(Governor (&g)[2], const ThermalInput (&in)[2], const bool (&due)[2], uint64_t nowMs)
  {
    bool couple[2] = {};
    for (unsigned d = 0; d < 2; ++d) {
      if (!due[d]) continue;
      if (g[d].proportional_ && in[d].valid && !in[d].cut) {
        g[d].junction_.update(in[d].hottestDeci, g[d].stages_, nowMs);
        couple[d] = true;
      } else {
        g[d].thermal(in[d], nowMs);
      }
    }
    for (unsigned d = 0; d < 2; ++d)
      if (couple[d]) g[d].applyJunction(nowMs, &g[1 - d].junction_);
  }

  // machdep.piano_cpufreq_prop_junction: the proportional loop (true) or the step-wise ladder (false). A switch starts the chosen
  // controller fresh from the current limit: the loop re-seeds on its next reading, the ladder steps from where the loop left it.
  void setProportionalJunction(bool on)
  {
    if (on != proportional_) switchJunction(on);
  }
  bool proportionalJunction() const { return proportional_; }
  // the loop's thresholds (junction::stagesFor: piano-cpufreq-hot and the cluster's lowest stock passive trip)
  void setJunctionStages(const junction::Stages &stages) { stages_ = stages; }
  // the loop's hard-clamp OPP: the fastest level at or under khz (0: the slowest)
  void setJunctionClampKhz(uint32_t khz) { clampKhz_ = khz; }
  const junction::Stages &junctionStages() const { return stages_; }
  const junction::Loop &junction() const { return junction_; }
  uint32_t junctionPermille() const { return junctionPermille_; }   // after package coupling

  // One load decision (governor), or the fixed level (fixed); report mode never moves. The level the domain should be at (the caller
  // sends LEVEL_SET only when it differs from what it set last).
  unsigned tick(const TickInput &in)
  {
    const unsigned top = ceiling(in.power);
    const unsigned bottom = floorLevel() < top ? floorLevel() : top;
    if (mode_ == CpuMode::fixed) {
      level_ = uint8_t(top);
      return level_;
    }
    if (mode_ != CpuMode::govern) return level_;
    const uint32_t target = config_.targetPermille ? config_.targetPermille : 800;
    const uint64_t need = in.demandKhz ? uint64_t(in.demandKhz) * 1000u / target : uint64_t(khz_[level_]) * in.busyPermille / target;
    unsigned want = slowestAtLeast(uint32_t(need > 0xffffffffu ? 0xffffffffu : need));
    if (in.busyPermille >= config_.hispeedPermille && config_.hispeedKhz) {
      const unsigned hs = slowestAtLeast(config_.hispeedKhz);
      if (want < hs) want = hs;
    }
    if (want < bottom) want = bottom;
    rawWant_ = uint8_t(want);   // before the ceiling: the perf burst's "wanted more" (Perf.h)
    if (want > top) want = top;
    if (want > level_) {
      level_ = uint8_t(want);
      clearDown();
    } else if (want < level_) {
      if (!lowTicks_ || want > pending_) pending_ = uint8_t(want);
      ++lowTicks_;
      lowTimeNs_ += in.windowNs;
      if (in.windowNs ? lowTimeNs_ >= in.downHoldNs : lowTicks_ >= config_.downTicks) {
        // A usable idle sample at the end of the adaptive hold can go straight
        // to the floor, even if earlier samples in the hold wanted a higher OPP.
        const bool idle = in.windowNs && !in.busyPermille && !in.demandKhz;
        level_ = idle ? uint8_t(want) : pending_;
        clearDown();
      }
    } else {
      clearDown();
    }
    if (level_ > top) level_ = uint8_t(top);
    return level_;
  }

  // Between load decisions: the level, lowered at once to a ceiling that dropped (a thermal step, the power source); fixed mode
  // also follows a ceiling that rose. Report mode never moves.
  unsigned enforce(PowerSource power, bool maximum = false)
  {
    if (mode_ == CpuMode::fixed) return tick({0, power});
    if (mode_ != CpuMode::govern) return level_;
    const unsigned top = ceiling(power);
    if (maximum) {
      level_ = uint8_t(top);
      clearDown();
      return level_;
    }
    if (level_ > top) level_ = uint8_t(top);
    if (boostFloorKhz_) {   // a boost floor applies at once, not at the next load decision (never above the ceiling)
      const unsigned b = floorLevel() < top ? floorLevel() : top;
      if (level_ < b) {
        level_ = uint8_t(b);
        clearDown();
      }
    }
    return level_;
  }

  unsigned ceiling(PowerSource power) const { return ceilingFor(power, perfKhz_); }
  // The ceiling with perfKhz as the perf cap (0: none): sustained, the hard cap (the runtime one when set, else piano-cpufreq-cap0/1),
  // the power cap, the perf cap (Perf.h: the skin step table or the burst), the thermal limit.
  unsigned ceilingFor(PowerSource power, uint32_t perfKhz) const
  {
    unsigned top = above_ && perfKhz > khz_[sustained_] ? count_ - 1u : sustained_;   // above sustained only for mode 2's burst
    auto clampTo = [&](uint32_t khz) {
      if (!khz) return;
      const unsigned l = fastestAtMost(khz);
      if (l < top) top = l;
    };
    clampTo(androidCapKhz_ ? androidCapKhz_ : hardSet_ ? hardKhz_ : config_.capKhz);
    if (androidCapKhz_ && hardSet_ && hardKhz_ < config_.capKhz) clampTo(hardKhz_);
    if (mode_ == CpuMode::govern) clampTo(power == PowerSource::external ? config_.externalKhz : config_.batteryKhz);
    if (mode_ == CpuMode::govern) clampTo(perfKhz);
    if (limit_ < top) top = limit_;
    return top;
  }
  // machdep.piano_cpufreq_perf (PianoThermal.cpp): hardSet replaces the boot cap with hardKhz (0: none); perfKhz the perf cap.
  // aboveSustained: the perf cap may lift the ceiling over the firmware's sustained level (machdep.piano_cpufreq_perf=2's burst).
  void setRuntimeCaps(bool hardSet, uint32_t hardKhz, uint32_t perfKhz, bool aboveSustained = false)
  {
    hardSet_ = hardSet;
    hardKhz_ = hardKhz;
    perfKhz_ = mode_ == CpuMode::govern ? perfKhz : 0;
    above_ = mode_ == CpuMode::govern && aboveSustained;
  }
  // the perf cap and the over-sustained permission alone, the hard cap kept (Perf.h applyOnBatteryCap)
  void setPerfCap(uint32_t perfKhz, bool aboveSustained)
  {
    perfKhz_ = mode_ == CpuMode::govern ? perfKhz : 0;
    above_ = mode_ == CpuMode::govern && aboveSustained;
  }
  bool aboveSustained() const { return above_; }
  void setDownTicks(uint32_t n) { config_.downTicks = n ? n : 1; }
  void setHispeedKhz(uint32_t khz) { config_.hispeedKhz = khz; }
  void clampPerfKhz(uint32_t khz)
  {
    if (khz && (!perfKhz_ || khz < perfKhz_)) perfKhz_ = khz;
  }
  // Retained for callers and the proportional path; the step_wise ladder does not use riseMs, bridge band or cooling dwell.
  void setRiseMs(uint32_t ms) { config_.riseMs = ms ? ms : 1; }
  void setBridgeReleaseBand(bool) {}
  void resetCooling() {}
  uint32_t ladderDown() const { return ladderDown_; }
  uint32_t ladderUp() const { return ladderUp_; }
  uint32_t ladderClears() const { return ladderClears_; }
  bool ladderTripped() const { return ladderTripped_; }
  void resetLoadHistory() { rawWant_ = 0; clearDown(); }
  unsigned rawWant() const { return rawWant_; }
  uint32_t perfKhz() const { return perfKhz_; }
  unsigned floorLevel() const
  {
    const unsigned f = config_.floorKhz ? slowestAtLeast(config_.floorKhz) : 0;
    const unsigned b = boostFloorKhz_ ? slowestAtLeast(boostFloorKhz_) : 0;
    return b > f ? b : f;
  }
  // The launch / input boost's floor (Perf.h; kHz, 0 none): the slowest level at or above it, under the ceiling.
  void setBoostFloor(uint32_t khz) { boostFloorKhz_ = mode_ == CpuMode::govern ? khz : 0; }
  uint32_t boostFloorKhz() const { return boostFloorKhz_; }
  // piano-cpufreq-boost=S (2026-11-14, boot time): the level while the boot boost lasts, in every mode (report included): the
  // sustained level, or the fastest at or under capKhz when one is given (piano-cpufreq-boost-cap), never above the thermal limit
  // nor the boost's own sticky thermal cap maxLevel (the back-off below; count() - 1 = none).
  unsigned boostLevel(uint32_t capKhz, unsigned maxLevel) const
  {
    unsigned top = sustained_;
    if (capKhz) {
      const unsigned l = fastestAtMost(capKhz);
      if (l < top) top = l;
    }
    if (maxLevel < top) top = maxLevel;
    return limit_ < top ? limit_ : top;
  }
  unsigned boostLevel(uint32_t capKhz) const { return boostLevel(capKhz, count_ - 1u); }
  unsigned boostRestoreLevel(unsigned boot) const { return boot < limit_ ? boot : limit_; }
  unsigned sustained() const { return sustained_; }
  unsigned level() const { return level_; }
  unsigned limit() const { return limit_; }
  unsigned count() const { return count_; }
  uint32_t khz(unsigned i) const { return i < count_ ? khz_[i] : 0; }
  CpuMode mode() const { return mode_; }
  const GovernorConfig &config() const { return config_; }
  // The caller has checked the paired opt-in gate. Preserve thermal and load history.
  void selectAndroidCap(uint32_t khz) { androidCapKhz_ = mode_ == CpuMode::govern ? khz : 0; }
  // Force the bookkeeping to what the domain really is at (a refused or failed LEVEL_SET, a LEVEL_GET that disagrees).
  void setLevel(unsigned i)
  {
    if (i < count_) level_ = uint8_t(i);
  }

  unsigned fastestAtMost(uint32_t khz) const
  {
    unsigned found = 0;
    for (unsigned i = 0; i < count_; ++i)
      if (khz_[i] <= khz) found = i;
    return found;
  }
  unsigned slowestAtLeast(uint32_t khz) const
  {
    for (unsigned i = 0; i < count_; ++i)
      if (khz_[i] >= khz) return i;
    return count_ - 1u;
  }

 private:
  static constexpr unsigned kMax = 32;
  CpuMode mode_ = CpuMode::off;
  GovernorConfig config_{};
  uint32_t androidCapKhz_ = 0;
  bool hardSet_ = false, above_ = false;
  uint32_t hardKhz_ = 0, perfKhz_ = 0, boostFloorKhz_ = 0;
  uint32_t khz_[kMax] = {};
  uint8_t count_ = 1, sustained_ = 0, level_ = 0, limit_ = 0, pending_ = 0, rawWant_ = 0;
  uint32_t lowTicks_ = 0;
  uint64_t lowTimeNs_ = 0;
  void clearDown() { lowTicks_ = pending_ = 0; lowTimeNs_ = 0; }
  static constexpr int32_t kNoLastDeci = INT32_MIN;
  static constexpr int32_t kLadderBackstopDeci = 50;
  static constexpr int8_t kNoTarget = -1;   // a zone without a target (Linux THERMAL_NO_TARGET): not tripped
  uint32_t ladderDown_ = 0, ladderUp_ = 0, ladderClears_ = 0;
  bool ladderTripped_ = false;
  uint8_t ladderZones_ = 0;   // the zone count the per-zone state belongs to (0: not seeded)
  const ZoneReadings *zones_ = nullptr;   // bindZones: the cluster's per-zone readings (null: the input's single series)
  int32_t zoneLast_[ZoneReadings::kMax] = {};
  int8_t zoneTarget_[ZoneReadings::kMax] = {};   // throttle state (levels under the top) or kNoTarget
  bool proportional_ = false;
  junction::Loop junction_;
  junction::Coupling coupling_;
  junction::Stages stages_ = junction::stagesFor(junction::kAnchorDeci, 0);
  uint32_t clampKhz_ = 0;
  uint32_t junctionPermille_ = junction::kFullPermille;

  // Out of line, as thermalProportional: init() is inlined into callers whose frames are at the 384-byte limit.
  [[gnu::noinline]] void resetJunction()
  {
    junction_.reset();
    coupling_.reset();
    junctionPermille_ = junction::kFullPermille;
  }

  [[gnu::noinline]] void resetThermal()
  {
    ladderTripped_ = false;
    ladderDown_ = ladderUp_ = ladderClears_ = 0;
    seedZones(0);
    resetJunction();
  }

  [[gnu::noinline]] void switchJunction(bool on)
  {
    proportional_ = on;
    resetJunction();
    if (!on) {
      ladderTripped_ = limit_ < count_ - 1u;
      seedZones(0);
    }
  }

  // The per-zone state for `zones` zones from the cluster's present limit: every zone holds the present throttle while the ladder
  // is tripped (none otherwise), no previous reading (unknown trend).
  void seedZones(unsigned zones)
  {
    const int8_t state = ladderTripped_ ? int8_t(count_ - 1u - limit_) : kNoTarget;
    for (unsigned z = 0; z < ZoneReadings::kMax; ++z) {
      zoneTarget_[z] = z < zones ? state : kNoTarget;
      zoneLast_[z] = kNoLastDeci;
    }
    ladderZones_ = uint8_t(zones);
  }

  void zoneReading(const ThermalInput &in, unsigned z, int32_t &deci, int32_t &hot, int32_t &release)
  {
    if (!zones_ || !zones_->count) {
      deci = in.hottestDeci;
      hot = in.hottestDeci - in.hotExcessDeci;
      release = in.hottestDeci - in.releaseExcessDeci;
      return;
    }
    deci = zones_->deci[z];
    hot = zones_->hotDeci[z];
    release = zones_->releaseDeci[z];
  }

  // The step_wise ladder, one decision per zone and poll (Linux gov_step_wise.c get_target_state per thermal instance, from the
  // cooling device's present state cur = top - limit), the cluster's limit = the deepest zone target (thermal_cdev_update: the
  // max over the instances). Per zone, on its own trend (its reading against its previous one):
  //   at/over its trip: first crossing, unknown trend, rising, or >= trip + 5 C (backstop) -> cur + 1; stable or falling -> cur
  //     (Linux keeps the zone's own target when stable and lifts one level when dropping; holding cur keeps a zone that stays
  //     over the trip from letting another zone's fall lift the limit, and no lift at/over the trip at all: the hotspot answers
  //     a one-level step within a 10 ms poll, so the lift on the reading its own step made fall turned every poll into a step
  //     and left the level ungoverned between the trip and the backstop, pad2 Step 84 heavy load 97.7 C median, 17.6k steps
  //     each way in 300 s; ANALYSIS-cpufreq-heat-1220.md section 9);
  //   tripped under its trip: under its release point and falling -> no target (cleared); in the band and falling -> cur - 1;
  //     else keep its target; not tripped under its trip: no target.
  // All zones decide from the same cur (one TSENS sweep), so the limit moves at most one level down per poll; a zone at/over the
  // trip and rising holds the throttle against another zone that falls, which the single hottest series could not (the hottest
  // zone changing between polls reads as rising/falling noise: the pad1 Step 83 Weather dither, 335 down / 342 up at 98-99 C).
  // Invalid reading or cut: the slowest level at once, every zone tripped at the deepest target.
  [[gnu::noinline]] bool thermalLadder(const ThermalInput &in)
  {
    const uint8_t before = limit_;
    const unsigned top = count_ - 1u;
    const unsigned given = zones_ ? zones_->count : 0u;
    const unsigned zones = given ? (given < ZoneReadings::kMax ? given : ZoneReadings::kMax) : 1u;
    if (zones != ladderZones_) seedZones(zones);
    if (!in.valid || in.cut) {
      limit_ = 0;
      ladderTripped_ = true;
      for (unsigned z = 0; z < zones; ++z) {
        int32_t deci, hot, release;
        zoneReading(in, z, deci, hot, release);
        zoneTarget_[z] = int8_t(top);
        zoneLast_[z] = in.valid ? deci : kNoLastDeci;
      }
      return limit_ != before;
    }
    const int cur = int(top) - int(limit_);
    const int up = cur + 1 < int(top) ? cur + 1 : int(top);
    int deepest = kNoTarget;
    for (unsigned z = 0; z < zones; ++z) {
      int32_t deci, hot, release;
      zoneReading(in, z, deci, hot, release);
      const bool hasPrev = zoneLast_[z] != kNoLastDeci;
      const bool rising = hasPrev && deci > zoneLast_[z];
      const bool falling = hasPrev && deci < zoneLast_[z];
      zoneLast_[z] = deci;
      int target = zoneTarget_[z];
      if (deci >= hot) {
        if (deci - hot >= kLadderBackstopDeci || target == kNoTarget || !hasPrev || rising) target = up;
        else target = cur;   // stable or falling at/over the trip: hold the cluster's throttle, never lift over the trip
      } else if (target != kNoTarget && falling) {
        target = deci < release ? kNoTarget : (cur > 0 ? cur - 1 : 0);
      }
      zoneTarget_[z] = int8_t(target);
      if (target > deepest) deepest = target;
    }
    const bool tripped = deepest != kNoTarget;
    limit_ = uint8_t(tripped ? int(top) - deepest : int(top));
    if (limit_ < before) ladderDown_ += before - limit_;
    else if (limit_ > before && tripped) ladderUp_ += limit_ - before;
    if (ladderTripped_ && !tripped) ++ladderClears_;
    ladderTripped_ = tripped;
    return limit_ != before;
  }

  // The proportional loop's limit: the slowest level without a reading or at a cut (as the ladder), else the coupled ceiling.
  // Out of line: the callers' frames stay as they were (the 384-byte limit).
  [[gnu::noinline]] bool thermalProportional(const ThermalInput &in, uint64_t nowMs, const junction::Loop *peer)
  {
    const uint8_t before = limit_;
    if (!in.valid || in.cut) {
      limit_ = 0;
      junction_.force(nowMs);
      junctionPermille_ = 0;
      return limit_ != before;
    }
    junction_.update(in.hottestDeci, stages_, nowMs);
    applyJunction(nowMs, peer);
    return limit_ != before;
  }

  void applyJunction(uint64_t nowMs, const junction::Loop *peer)
  {
    junctionPermille_ = coupling_.apply(junction_, peer, nowMs);
    limit_ = uint8_t(junction::ceilingLevel(khz_, count_, junctionPermille_, junction_.useClampOpp(), clampKhz_));
  }
};

// The boot boost (piano-cpufreq-boost=S) of one domain at a poll at uptime nowMs: boost (send boostLevel) until endMs, then end
// once (report mode back to the level the boot stages left, the other modes on from where the domain is), then none. endMs 0: off.
enum class BoostStep : uint8_t { none, boost, end };
inline BoostStep boostStep(uint64_t nowMs, uint64_t endMs, bool ended, bool interrupted = false)
{
  if (!endMs || ended) return BoostStep::none;
  return !interrupted && nowMs < endMs ? BoostStep::boost : BoostStep::end;
}

// The boot boost's own thermal back-off (2026-11-15, ufs5r3: the ufs5 rerun's 120-s boost peaked at 97.3 C against the 92 C
// line while the cluster limit's ladder traded levels against an all-core ramp and its release let the peaks re-climb). One
// decision per sensor poll on the hottest CPU reading (Cluster.h cpuHottest, both clusters' cpu-* zones), absolute degrees:
// at or above stepDeci the boost's own cap (a level per domain, boostLevel's maxLevel) steps one level down per stepMs and
// never rises again in this boot — the cluster limit releases under hot - 5, this cap does not; at or above endDeci the boost
// is over at once (as if its seconds had passed: every domain takes its boost-over path on the next poll). hottestDeci < 0
// (no reading) touches nothing; stepDeci 0 disables the stepping, not the end; endDeci <= stepDeci leaves only the end.
struct BoostBackoff {
  int32_t stepDeci = 880, endDeci = 900;   // piano-cpufreq-boost-step / -end (88 / 90 C)
  uint32_t stepMs = 10;                    // one level per step, as the cluster limit steps (piano-thermal-fast-ms)
  uint64_t lastStepMs = 0;
  bool ended = false;
  int32_t endedDeci = 0;                   // the reading that ended it (the log line names it)
};
enum class BoostBackoffEvent : uint8_t { none, step, end };
inline BoostBackoffEvent boostBackoff(BoostBackoff &b, int32_t hottestDeci, uint64_t nowMs)
{
  if (b.ended || hottestDeci < 0) return BoostBackoffEvent::none;
  if (hottestDeci >= b.endDeci) {
    b.ended = true;
    b.endedDeci = hottestDeci;
    return BoostBackoffEvent::end;
  }
  if (b.stepDeci > 0 && hottestDeci >= b.stepDeci &&
      (!b.lastStepMs || nowMs < b.lastStepMs || nowMs - b.lastStepMs >= b.stepMs)) {
    b.lastStepMs = nowMs;
    return BoostBackoffEvent::step;
  }
  return BoostBackoffEvent::none;
}

// Per mille busy of one core over a window: its active time (the scheduler's USER + SYSTEM + NICE ticks, in ns) minus the time
// PianoThermal's own thread ran on that core in the window (its sensor polls, SCMI waits and load reads: P9 of 2026-11-12, the
// governor must not count its own work as load), over the wall time, all in the same unit, clamped to [0, wall]. The idle ticks are
// not read: where they undercount (the display-on desktop, 2026-12-10) "wall - idle" read ~96-100 % on a near-idle core and the
// governor never stepped down. Nor is active / (the sum of the ticks) used: that inflates when idle undercounts.
inline uint32_t busyPermilleActive(uint64_t wall, uint64_t active, uint64_t self)
{
  if (!wall) return 0;
  if (self >= active) return 0;
  uint64_t busy = active - self;
  if (busy >= wall) return 1000;
  if (busy > UINT64_MAX / 1000) return uint32_t((busy >> 10) * 1000 / (wall >> 10));
  return uint32_t(busy * 1000 / wall);
}

// One core's load window (PianoThermal.cpp domainBusy): its active time and PianoThermal's own time on it, both cumulative, in ns.
// XNU truncates cumulative USER and SYSTEM separately at hz=100, so light load can advance both 10 ms counters in one poll.
// Decide from the trailing >=50 ms average. A trailing >=30 ms window at >=80 % takes precedence for a sustained burst:
// two ticks contribute at most 666 permille there, so they cannot fire hispeed or clear the down hold through the short path.
// read() returns busy per mille with own time left out, or -1 while filling the window or after a failure, counter or clock
// discontinuity, or rebase after wake or a clock measurement.
struct CoreLoad {
  static constexpr uint64_t kWindowNs = 50000000ull, kBurstWindowNs = 30000000ull;
  static constexpr uint32_t kBurstPermille = 800;
  uint64_t activeNs = 0, selfNs = 0, atNs = 0;
  bool ok = false;

  int32_t read(uint64_t nowNs, uint64_t activeNow, uint64_t selfNow, bool rebase)
  {
    const bool valid = ok && !rebase && nowNs > atNs && activeNow >= activeNs && selfNow >= selfNs;
    const Sample delta{nowNs - atNs, activeNow - activeNs, selfNow - selfNs};
    activeNs = activeNow;
    selfNs = selfNow;
    atNs = nowNs;
    ok = true;
    if (!valid) {
      clearSamples();
      return -1;
    }
    samples_[next_] = delta;
    next_ = (next_ + 1) % kSlots;
    if (count_ < kSlots) ++count_;
    return aggregate();
  }
  void fail() { ok = false; clearSamples(); }

 private:
  struct Sample { uint64_t wallNs, activeNs, selfNs; };
  static constexpr unsigned kSlots = 13;   // enough for >=50 ms even at the minimum 4 ms poll; longer polls need fewer slots
  Sample samples_[kSlots] = {};
  unsigned next_ = 0, count_ = 0;

  void clearSamples() { next_ = count_ = 0; }
  int32_t aggregate() const
  {
    uint64_t wall = 0, active = 0, self = 0;
    for (unsigned age = 0; age < count_ && wall < kWindowNs; ++age) {
      const Sample &v = samples_[(next_ + kSlots - 1 - age) % kSlots];
      const bool fillingBurst = wall < kBurstWindowNs;
      wall += v.wallNs;
      active += v.activeNs;
      self += v.selfNs;
      if (fillingBurst && wall >= kBurstWindowNs && wall < kWindowNs) {
        const uint32_t burst = busyPermilleActive(wall, active, self);
        if (burst >= kBurstPermille) return int32_t(burst);
      }
    }
    return wall >= kWindowNs ? int32_t(busyPermilleActive(wall, active, self)) : -1;
  }
};

// A cap in MHz as the kHz it admits: the whole MHz, so "1785" admits the 1785.6 MHz level.
inline uint32_t capKhz(uint32_t mhz) { return mhz ? mhz * 1000u + 999u : 0; }

}  // namespace pianothermal

#endif
