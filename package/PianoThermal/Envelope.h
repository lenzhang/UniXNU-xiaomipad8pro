// SPDX-License-Identifier: GPL-2.0-or-later
// PianoThermal: the hardware safety envelope (owner 2026-11-29 13:3x: macOS draws more power than Android, so performance may be
// released beyond Android's comfort limits as long as the hardware temperatures stay safe). Portable; host-tested by
// tests/envelope_host.cpp. Three limits, each one only ever lowering a ceiling:
//
//   1. the SoC junction: step down at the configured passive trip: 95 C, and 105 C only on strong external power in High Power with
//      a cool skin and battery (JunctionEnvelope below). High Power with cool skin and battery also recovers sooner at 95 C.
//   2. the skin's touch safety (machdep.piano_cpufreq_skin_policy, root 0/1; boot default piano-cpufreq-skin-policy, 1): 1 = the curve
//      below as the limiting skin curve in every Energy Mode, instead of the stock comfort scenes (Perf.h SceneCaps: normal steps
//      from 37 C, nolimits at 51 C); 0 = those scenes exactly as before;
//   3. the battery (machdep.piano_cpufreq_battery_guard, root 0/1; boot default piano-cpufreq-battery-guard, 1): BatteryGuard below,
//      after PianoPower's charge-current warm band (ChargePolicy.c piano_charge_fcc_warm: 1000 mA from 42 C, 500 mA from 45 C).
//
// The skin curve uses the enclosure-side quiet thermistor plus 2 C (Perf.h envelopeSkin):
//   below 42 C: no skin cap (the whole table: 3532.8 / 4320 MHz, the silicon rule on top);
//   42 / 43 / 44 / 44.5 C (each left 1 C under its trigger): cpu0-5 2745.6 / 2400 / 1996.8 / 1555.2, cpu6-7 3072 / 2438.4 / 2246.4 /
//   1689.6 MHz, the approach;
//   45 C, the ceiling (left under 44 C): 748.8 / 1017.6 MHz, the stock daily scene's own last caps; bursts and boosts end here
//   (latched at 45 C, cleared under 43 C, instead of the stock boost limit 48 / 45 C);
//   47 C, the emergency rung (left under 45 C): 384 / 1017.6 MHz, the slowest levels.
// Why 45 C (docs/drivers/thermal.md section 16): IEC 62368-1 Table 38 gives 48 C (TS1) for a surface held in
// normal use for more than 1 min and less than 8 h. The estimate includes the 2 C allowance above quiet; the ceiling keeps a
// further 3 C below TS1. The emergency rung sits 1 C under TS1. A skin fault takes the ceiling rung.
#ifndef PIANO_THERMAL_ENVELOPE_H
#define PIANO_THERMAL_ENVELOPE_H
#include <sys/errno.h>
#include "Cluster.h"
#include "Perf.h"

namespace pianothermal::perf {

enum class SkinPolicy : uint8_t { comfort = 0, envelope = 1 };
inline const char *skinPolicyName(uint32_t p) { return p == 1 ? "safety envelope" : "stock comfort scenes"; }

constexpr int32_t kTouchLimitMilli = 48000;            // IEC 62368-1 TS1, held in normal use 1 min .. 8 h, every material
constexpr int32_t kCoolRecoverySkinMilli = 40500;
constexpr int32_t kEnvelopeCeilingMilli = 45000;       // the hard ceiling on our reading (TS1 - 3 C)
constexpr int32_t kEnvelopeBoostLimitMilli = 45000, kEnvelopeBoostClearMilli = 43000;
constexpr Step kEnvelope0[] = {{42000, 41000, 2745600}, {43000, 42000, 2400000}, {44000, 43000, 1996800},
                               {44500, 43500, 1555200}, {45000, 44000, 748800},  {47000, 45000, 384000}};
constexpr Step kEnvelope1[] = {{42000, 41000, 3072000}, {43000, 42000, 2438400}, {44000, 43000, 2246400},
                               {44500, 43500, 1689600}, {45000, 44000, 1017600}, {47000, 45000, 1017600}};
constexpr unsigned kEnvelopeSteps = sizeof kEnvelope0 / sizeof kEnvelope0[0];
constexpr unsigned kEnvelopeCeiling = 4;                // kEnvelope0/1[4]: the 45 C rung
static_assert(sizeof kEnvelope1 / sizeof kEnvelope1[0] == kEnvelopeSteps, "both clusters share the rungs");
static_assert(kEnvelope0[kEnvelopeCeiling].trigMilli == kEnvelopeCeilingMilli, "the ceiling rung");
static_assert(kEnvelope0[kEnvelopeSteps - 1].trigMilli < kTouchLimitMilli, "the emergency rung under the touch limit");
inline const Step *envelopeTable(unsigned cluster) { return cluster ? kEnvelope1 : kEnvelope0; }

// One cluster's rung: -1 below the first trigger (no cap), else the rung in force; up as far as the triggers allow, down only under the
// clear point of the rung in force (Perf.h SkinCap's rule). A fault (no valid skin) takes the ceiling rung, or the emergency rung when
// that holds, and keeps the hysteresis.
class EnvelopeCap {
 public:
  uint32_t update(unsigned cluster, bool valid, int32_t milliC)
  {
    const Step *t = envelopeTable(cluster);
    fault_ = !valid;
    if (!valid) return khz_ = step_ > int(kEnvelopeCeiling) ? t[step_].khz : t[kEnvelopeCeiling].khz;
    while (step_ + 1 < int(kEnvelopeSteps) && milliC >= t[step_ + 1].trigMilli) ++step_;
    while (step_ >= 0 && milliC < t[step_].clrMilli) --step_;
    return khz_ = step_ < 0 ? 0 : t[step_].khz;
  }
  uint32_t khz() const { return khz_; }
  int step() const { return step_; }
  bool fault() const { return fault_; }
  // the ceiling or the emergency rung (or a fault) holds: nothing (a pin, a burst, a floor) may lift the cluster above khz()
  bool atCeiling() const { return fault_ || step_ >= int(kEnvelopeCeiling); }

 private:
  int step_ = -1;
  uint32_t khz_ = 0;
  bool fault_ = false;
};

// ------------------------------------------------------------------------------------------------- the battery guard
// The battery's temperature: the warmest fresh reading of PianoThermal's own ADC battery thermistor (the virtual skin's battery input)
// and PianoPower's PianoCharge BatteryTempDeciC (the warmest of the two packs' gauges, that thermistor and the charger firmware's
// 0x202a: the reading the charging policy derates by), each in -40..125 C. Li-ion practice (JEITA: the standard charging range ends
// at 45 C; the stock MCA buck table lowers the float to 4060 mV and the current from 48 C and stops charging at 55 C) and the
// owner's order "charge current first, then performance":
//   - 42 C: PianoPower's warm band, charge current at most 1000 mA (500 mA from 45 C); nothing here;
//   - warm 45 C (left under 43 C): no performance release (ac-strong -> ac-weak, battery-high -> battery-auto: no frequency floor,
//     the GPU floor with it); the launch pin keeps the skin curve's own rules;
//   - hot 48 C (left under 45 C): the Low Power cap (machdep.piano_cpufreq_lpm_cap, else the Power Saver caps) in every mode, no
//     bursts or boosts;
//   - critical 55 C (left under 50 C): the slowest levels 384 / 1017.6 MHz, no bursts or boosts (the charger stops at 55 C).
// No reading at all is never cool: the guard holds at least warm (no release) and keeps a higher level.
enum class BatteryHeat : uint8_t { normal = 0, warm = 1, hot = 2, critical = 3 };
inline bool coolJunctionRecovery(bool highPower, const Skin &skin, BatteryHeat battery)
{
  return highPower && skin.valid && skin.milliC < kCoolRecoverySkinMilli && battery == BatteryHeat::normal;
}

// Additional SETs share the cool recovery envelope. The selected profile
// alone cannot establish external power, battery health or valid sensors.
inline bool allowTopRetry(PerfMaxOptions options, bool lease, PowerSource measured, PowerState state, bool dark,
                          bool coolRecovery, bool batteryGuard, const ThermalInput &thermal)
{
  return (options.bits & PerfMaxOptions::kRetryTop) && lease && measured == PowerSource::external &&
      state == PowerState::acStrong && !dark && coolRecovery && batteryGuard &&
      thermal.valid && !thermal.cut && thermal.hotExcessDeci < 0;
}

// The CPU die trip. kOrdinaryJunctionC is stock's: the stock DT binds each cluster's cpufreq cooling device to its cpu-*-* zones at
// 95 C with 8 C hysteresis (step_wise, 4 ms passive polling; android-ref root/rootcap/05-live.dtb). kMaxJunctionC, the highest value a
// row, boot argument or sysctl can ask for, is the passive trip of the mainline board table (Tsens.h). Owner 2026-12-25: up to 105 C
// while the skin is under 40.5 C and the battery under 45 C. JunctionEnvelope grants anything above 95 C in that state only, whatever
// asked for it.
constexpr int kMinJunctionC = 85, kMaxJunctionC = 105, kOrdinaryJunctionC = 95;
constexpr int32_t kCoolTripReentryMilli = 39500;       // after the skin ended the 105 C state: again only under this
constexpr uint64_t kCoolTripSourceNs = 1000000000ull;  // the power source is measured this often while the 105 C state holds

inline int cpuHotWriteError(bool root, int hotC)
{
  if (!root) return EPERM;
  return hotC < kMinJunctionC || hotC > kMaxJunctionC ? EINVAL : 0;
}

inline ClusterTrips junctionEnvelope(ClusterTrips trips, bool highPowerEnvelope, const Skin &skin, BatteryHeat battery)
{
  trips.coolRecovery = coolJunctionRecovery(highPowerEnvelope, skin, battery);
  return trips;
}

// The ceiling in force for a configured one: never above 95 C outside the cool state, nor above 105 C in it. 0 (no value) is the
// ceiling itself, never a zone's own 105 / 118 C passive trip.
inline uint32_t junctionCeilingC(uint32_t hotC, bool coolState)
{
  const uint32_t most = uint32_t(coolState ? kMaxJunctionC : kOrdinaryJunctionC);
  return hotC && hotC < most ? hotC : most;
}

inline const char *batteryHeatName(BatteryHeat h)
{
  return h == BatteryHeat::critical ? "critical" : h == BatteryHeat::hot ? "hot" : h == BatteryHeat::warm ? "warm" : "normal";
}
constexpr int32_t kBatteryTrigMilli[4] = {0, 45000, 48000, 55000}, kBatteryClearMilli[4] = {0, 43000, 45000, 50000};
constexpr uint32_t kBatteryCriticalMhz[2] = {384, 1017};

// The warmest fresh pack reading in milli-C. Return its source: 1 ADC, 2 PianoPower, 3 tied, 0 missing.
inline unsigned batteryTemp(bool adcValid, int32_t adcMilli, bool chargeValid, int32_t chargeMilli, int32_t &out)
{
  const bool a = adcValid && adcMilli >= -40000 && adcMilli <= 125000, c = chargeValid && chargeMilli >= -40000 && chargeMilli <= 125000;
  if (!a && !c) return false;
  out = a && c ? (adcMilli > chargeMilli ? adcMilli : chargeMilli) : a ? adcMilli : chargeMilli;
  return unsigned(a && adcMilli == out) | (unsigned(c && chargeMilli == out) << 1);
}

class BatteryGuard {
 public:
  BatteryHeat update(bool valid, int32_t milliC)
  {
    unknown_ = !valid;
    unsigned l = unsigned(level_);
    if (!valid) {
      if (l < unsigned(BatteryHeat::warm)) l = unsigned(BatteryHeat::warm);
    } else {
      while (l < 3 && milliC >= kBatteryTrigMilli[l + 1]) ++l;
      while (l > 0 && milliC < kBatteryClearMilli[l]) --l;
    }
    return level_ = BatteryHeat(l);
  }
  BatteryHeat level() const { return level_; }
  bool unknown() const { return unknown_; }

 private:
  BatteryHeat level_ = BatteryHeat::normal;
  bool unknown_ = false;
};

// warm and above: no performance release
inline PowerState batteryDemoted(PowerState s, BatteryHeat h)
{
  if (h == BatteryHeat::normal) return s;
  if (s == PowerState::acStrong) return PowerState::acWeak;
  if (s == PowerState::batteryHigh) return PowerState::batteryAuto;
  return s;
}
inline bool batteryHoldsBoosts(BatteryHeat h) { return h >= BatteryHeat::hot; }

// What the 105 C state depends on. The battery comes as the guard itself: its level follows the reading whatever
// machdep.piano_cpufreq_battery_guard says (that switch only decides who else acts on it), and no reading is never normal.
struct JunctionInputs {
  PowerSource measured;       // the power source as read, not the profile's
  PowerState state;
  bool powerFresh;            // what `measured` and `state` stand on was read on this pass or under kCoolTripSourceNs ago
  bool highPower;             // High Power under the safety envelope with the full table
  const Skin &skin;           // the virtual blend; invalid once stale
  const BatteryGuard &battery;
};

// The CPU junction trips in force, one decision per pass. The 105 C state needs measured external power in ac-strong (the first
// column of the hot row), and the cool-recovery test: High Power, a valid skin under 40.5 C, a battery reading under 45 C (43 C once
// it was reached). Whatever is missing means 95 C on this pass. Entering also needs a fresh power reading: outside the state the
// source is read every 10 s, and an unplug in between must not be missed. Without one the pass stays at 95 C and needsPower() asks for
// the read. The skin gate has no hysteresis of its own, so a skin that ended the
// state keeps it closed until it is under 39.5 C; that latch selects the trip only, not cool recovery.
class JunctionEnvelope {
 public:
  ClusterTrips update(const ClusterTrips &configured, uint32_t hotC, bool fullOpp, int32_t fullReleaseDeci, const JunctionInputs &in)
  {
    if (in.skin.valid && in.skin.milliC < kCoolTripReentryMilli) skinHolds_ = false;
    else if (coolState_ && in.skin.valid && in.skin.milliC >= kCoolRecoverySkinMilli) skinHolds_ = true;
    const bool holds = in.measured == PowerSource::external && in.state == PowerState::acStrong && !skinHolds_ &&
        coolJunctionRecovery(in.highPower, in.skin, in.battery.level());
    coolState_ = holds && (coolState_ || in.powerFresh);
    needsPower_ = holds && !coolState_;
    return junctionEnvelope(cpuJunctionTrips(configured, junctionCeilingC(hotC, coolState_), fullOpp, fullReleaseDeci), in.highPower,
                            in.skin, in.battery.level());
  }
  bool coolState() const { return coolState_; }
  bool needsPower() const { return needsPower_; }   // only a fresh power reading is missing

 private:
  bool coolState_ = false, skinHolds_ = false, needsPower_ = false;
};

// At warm and above both performance floors go away. The pack GPU ladder has a separate ceiling.
inline GpuPowerState gpuPowerStateGuarded(PowerState s, BatteryHeat h, bool highPower = false)
{
  return gpuPowerState(batteryDemoted(s, h), highPower && h == BatteryHeat::normal);
}
// The guard's cap for one cluster in MHz (0 none; the caller's capKhz admits the whole MHz): hot = the Low Power cap (lpmP / lpmE;
// with the switch 0 the Power Saver caps saverP / saverE), critical = the slowest levels.
inline uint32_t batteryCapMhz(unsigned cluster, BatteryHeat h, uint32_t lpmP, uint32_t lpmE, uint32_t saverP, uint32_t saverE)
{
  if (h == BatteryHeat::critical) return kBatteryCriticalMhz[cluster ? 1 : 0];
  if (h == BatteryHeat::hot) return lpmP ? (cluster ? lpmP : lpmE) : (cluster ? saverP : saverE);
  return 0;
}

// The skin limits of one decision under the selected policy: the step cap (0 none), the boost latch's points.
struct SkinLimits {
  uint32_t stepKhz;
  int32_t boostLimitMilli, boostClearMilli;
};
inline SkinLimits skinLimits(bool envelope, const EnvelopeCap &env, const SceneCaps &scene, Scene s)
{
  if (envelope) return SkinLimits{env.khz(), kEnvelopeBoostLimitMilli, kEnvelopeBoostClearMilli};
  const SceneTable t = sceneTable(s);
  return SkinLimits{scene.khz(s), t.boostLimitMilli, t.boostClearMilli};
}

}  // namespace pianothermal::perf

#endif
