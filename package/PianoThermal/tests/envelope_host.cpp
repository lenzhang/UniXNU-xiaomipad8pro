// SPDX-License-Identifier: GPL-2.0-or-later
// Host tests of Envelope.h (the hardware safety envelope, owner 2026-11-29 13:3x): the skin curve's rungs and hysteresis, the
// comparison with the stock daily scene at 37-44 C, the battery guard, and a model of cpuTick's full-table branch (Governor, the
// 95 C limit, the launch pin, the performance floor) that checks every poll: never above the junction limit, never above the skin
// ceiling's caps once it holds, never above the battery guard's caps, no floor while the battery is warm.
// Build: c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. -I../../include envelope_host.cpp -o /tmp/envelope_host && /tmp/envelope_host
#include "Envelope.h"
#include "BoardTemps.h"
#include "Governor.h"
#include "Cluster.h"
#include "../../include/PianoDarkIdle.h"
#include <memory>
#include <cstdio>
#include <initializer_list>

using namespace pianothermal;
using namespace pianothermal::perf;
static int failures, checks;
#define CHECK(c) do { ++checks; if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

constexpr uint32_t kNcc1[] = {1017600, 1209600, 1401600, 1689600, 1958400, 2246400, 2438400, 2649600, 2841600, 3072000, 3283200,
                              3513600, 3801600, 4089600, 4204800, 4320000};
constexpr uint32_t kNcc0[] = {384000, 556800, 748800, 960000, 1152000, 1363200, 1555200, 1785600, 1996800, 2227200, 2400000, 2745600,
                              2918400, 3072000, 3321600, 3532800};
constexpr uint32_t kTop[2] = {3532800, 4320000};
static uint32_t orTop(unsigned cluster, uint32_t khz) { return khz ? khz : kTop[cluster]; }

// the rungs: rising triggers, falling caps, each clear point under its trigger and at or above the rung below's trigger - 1 C
[[gnu::noinline]] static void testShape()
{
  for (unsigned c = 0; c < 2; ++c) {
    const Step *t = envelopeTable(c);
    for (unsigned i = 0; i < kEnvelopeSteps; ++i) {
      CHECK(t[i].clrMilli < t[i].trigMilli);
      CHECK(t[i].trigMilli < kTouchLimitMilli);
      if (i) {
        CHECK(t[i].trigMilli > t[i - 1].trigMilli);
        CHECK(t[i].khz <= t[i - 1].khz);
        CHECK(t[i].clrMilli >= t[i - 1].clrMilli);
      }
    }
    // the ceiling: the stock daily scene's own last caps; the emergency rung the slowest levels
    CHECK(t[kEnvelopeCeiling].khz == (c ? 1017600u : 748800u));
    CHECK(t[kEnvelopeSteps - 1].khz == (c ? 1017600u : 384000u));
    CHECK(t[kEnvelopeCeiling].trigMilli == 45000 && t[kEnvelopeCeiling].clrMilli == 44000);
    CHECK(t[0].trigMilli == 42000);   // nothing below 42 C
  }
  for (unsigned i = 0; i < kEnvelopeCeiling; ++i) CHECK(kEnvelope1[i].khz >= kEnvelope0[i].khz);
  CHECK(kEnvelopeCeilingMilli + 3000 == kTouchLimitMilli);   // TS1 48 C - 3 C
  CHECK(kEnvelopeBoostLimitMilli == kEnvelopeCeilingMilli && kEnvelopeBoostClearMilli < kEnvelopeBoostLimitMilli);
}

// rising from cool: no cap under 42 C, then the rungs; at every 0.1 C from 37 to 44 C both clusters above the stock daily scene
[[gnu::noinline]] static void testRisingAgainstComfort()
{
  for (unsigned c = 0; c < 2; ++c) {
    EnvelopeCap e;
    SceneCaps s;
    for (int32_t m = 30000; m <= 50000; m += 100) {
      const uint32_t env = e.update(c, true, m);
      s.update(c, Skin{true, m, kSkinMask});
      const uint32_t comfort = s.khz(Scene::normal);
      if (m < 42000) CHECK(env == 0);
      if (m >= 37000 && m <= 44000) CHECK(orTop(c, env) > orTop(c, comfort));   // higher than today at 37-44 C
      if (m >= 45000) CHECK(env <= envelopeTable(c)[kEnvelopeCeiling].khz && e.atCeiling());
      if (m >= 47000) CHECK(env == envelopeTable(c)[kEnvelopeSteps - 1].khz);
      // never above the nolimits scene's own cap where it has one (51 C)
      if (s.khz(Scene::nolimits)) CHECK(orTop(c, env) <= s.khz(Scene::nolimits));
    }
  }
  // 42 C 2745.6 / 3072, 44 C 1996.8 / 2246.4 against the stock 1555.2 / 1017.6
  EnvelopeCap e0, e1;
  CHECK(e0.update(0, true, 42000) == 2745600 && e1.update(1, true, 42000) == 3072000);
  CHECK(e0.update(0, true, 44000) == 1996800 && e1.update(1, true, 44000) == 2246400);
  SceneCaps s;
  s.update(0, Skin{true, 44000, kSkinMask});
  CHECK(s.khz(Scene::normal) == 1555200);
  SceneCaps s1;
  s1.update(1, Skin{true, 44000, kSkinMask});
  CHECK(s1.khz(Scene::normal) == 1017600);
}

// hysteresis: each rung leaves only under its own clear point; the ceiling holds until under 44 C
[[gnu::noinline]] static void testHysteresis()
{
  EnvelopeCap e;
  CHECK(e.update(1, true, 43200) == 2438400 && e.step() == 1);
  CHECK(e.update(1, true, 42100) == 2438400);              // over 42.0: held
  CHECK(e.update(1, true, 41900) == 3072000);              // under 42.0: one rung down (41.9 >= 41.0)
  CHECK(e.update(1, true, 40999) == 0 && e.step() == -1);  // under 41.0: no cap
  CHECK(e.update(1, true, 45000) == 1017600 && e.atCeiling());
  CHECK(e.update(1, true, 44100) == 1017600 && e.atCeiling());   // the ceiling held down to 44.0
  CHECK(e.update(1, true, 43990) == 1689600 && !e.atCeiling());  // under 44.0: the 44.5 rung (left under 43.5)
  CHECK(e.update(1, true, 43400) == 2246400);
  CHECK(e.update(0, true, 47000) == 384000 && e.atCeiling());
  CHECK(e.update(0, true, 45500) == 384000);               // the emergency rung held down to 45.0
  CHECK(e.update(0, true, 44900) == 748800 && e.atCeiling());   // then the ceiling, held to 44.0
  // a fault: the ceiling rung (or the emergency one when it holds), hysteresis kept
  EnvelopeCap f;
  CHECK(f.update(1, true, 40000) == 0);
  CHECK(f.update(1, false, 0) == 1017600 && f.atCeiling() && f.fault());
  CHECK(f.update(1, true, 40000) == 0 && !f.atCeiling());
  CHECK(f.update(0, true, 47500) == 384000 && f.update(0, false, 0) == 384000);
  // the boost latch on the envelope's points
  BoostLatch l;
  CHECK(!l.update(true, 44900, kEnvelopeBoostLimitMilli, kEnvelopeBoostClearMilli));
  CHECK(l.update(true, 45000, kEnvelopeBoostLimitMilli, kEnvelopeBoostClearMilli));
  CHECK(l.update(true, 43000, kEnvelopeBoostLimitMilli, kEnvelopeBoostClearMilli));
  CHECK(!l.update(true, 42999, kEnvelopeBoostLimitMilli, kEnvelopeBoostClearMilli));
  // skinLimits: the selected policy's step and latch points
  EnvelopeCap e2;
  SceneCaps sc;
  e2.update(1, true, 43000);
  sc.update(1, Skin{true, 43000, kSkinMask});
  const SkinLimits a = skinLimits(true, e2, sc, Scene::normal), b = skinLimits(false, e2, sc, Scene::normal);
  CHECK(a.stepKhz == 2438400 && a.boostLimitMilli == 45000 && a.boostClearMilli == 43000);
  CHECK(b.stepKhz == 1401600 && b.boostLimitMilli == 48000 && b.boostClearMilli == 45000);
  const SkinLimits n = skinLimits(false, e2, sc, Scene::nolimits);
  CHECK(n.stepKhz == 0 && n.boostLimitMilli == 51000 && n.boostClearMilli == 49000);
}

[[gnu::noinline]] static void testSkinApproach()
{
  constexpr struct {
    int32_t milliC;
    uint32_t khz[2];
    bool atCeiling;
  } rising[] = {
    {41999, {0, 0}, false},
    {42000, {2745600, 3072000}, false},
    {42499, {2745600, 3072000}, false},
    {42500, {2745600, 3072000}, false},
    {42999, {2745600, 3072000}, false},
    {43000, {2400000, 2438400}, false},
    {44000, {1996800, 2246400}, false},
    {44500, {1555200, 1689600}, false},
    {44999, {1555200, 1689600}, false},
    {45000, {748800, 1017600}, true},
    {47000, {384000, 1017600}, true},
  };
  for (unsigned c = 0; c < 2; ++c) {
    EnvelopeCap skin;
    for (const auto &point : rising) {
      CHECK(skin.update(c, true, point.milliC) == point.khz[c]);
      CHECK(skin.atCeiling() == point.atCeiling);
    }
  }
}

[[gnu::noinline]] static void testExteriorSkin()
{
  int32_t in[kSkinInputs] = {43700, 34700, 38300, 40400, 62100};
  const Skin comfort = virtualSkin(in, kSkinMask);
  const Skin cool = envelopeSkin(comfort, in, kSkinMask);
  CHECK(comfort.valid && comfort.milliC == 45653);
  CHECK(cool.valid && cool.milliC == 36700);
  in[kSkinBattery] = 40400;
  CHECK(virtualSkin(in, kSkinMask).milliC == 44003);
  CHECK(envelopeSkin(virtualSkin(in, kSkinMask), in, kSkinMask).milliC == cool.milliC);
  const Skin loggedBlend{true, 44008, kSkinMask};
  CHECK(envelopeSkin(loggedBlend, in, kSkinMask).milliC == 36700);
  CHECK(envelopeSkin(loggedBlend, in, kSkinMask & ~(1u << kSkinQuiet)).milliC == 44008);

  // A charging pack can reach its threshold while the enclosure is cool and both CPU clusters have no skin cap.
  BatteryGuard guard;
  CHECK(batteryDemoted(PowerState::acStrong, guard.update(true, 43700)) == PowerState::acStrong);
  in[kSkinBattery] = 45000;
  const Skin coolWithWarmPack = envelopeSkin(virtualSkin(in, kSkinMask), in, kSkinMask);
  CHECK(coolWithWarmPack.milliC == 36700);
  CHECK(batteryDemoted(PowerState::acStrong, guard.update(true, in[kSkinBattery])) == PowerState::acWeak);

  // A warm enclosure must also engage the rungs when the internal blend is cool.
  in[kSkinBattery] = in[kSkinCharger] = in[kSkinWifi] = in[kSkinMsm] = 30000;
  constexpr int32_t quiet[] = {40000, 41000, 41500, 42000, 42500, 43000, 43200, 45000};
  constexpr int steps[] = {0, 1, 1, 2, 3, 4, 4, 5};
  for (unsigned d = 0; d < 2; ++d) {
    EnvelopeCap cap;
    BoostLatch latch;
    CHECK(!cap.update(d, coolWithWarmPack.valid, coolWithWarmPack.milliC) && cap.step() == -1);
    for (unsigned i = 0; i < sizeof quiet / sizeof quiet[0]; ++i) {
      in[kSkinQuiet] = quiet[i];
      const Skin blend = virtualSkin(in, kSkinMask);
      const Skin surface = envelopeSkin(blend, in, kSkinMask);
      CHECK(blend.milliC < 42000 && surface.valid && surface.milliC == quiet[i] + kExteriorSkinBiasMilli);
      CHECK(cap.update(d, surface.valid, surface.milliC) == envelopeTable(d)[steps[i]].khz && cap.step() == steps[i]);
      CHECK(latch.update(surface.valid, surface.milliC, kEnvelopeBoostLimitMilli, kEnvelopeBoostClearMilli) == (steps[i] >= 4));
    }
    CHECK(!cap.update(d, cool.valid, cool.milliC) && cap.step() == -1 && orTop(d, cap.khz()) == kTop[d]);
  }
}

[[gnu::noinline]] static void testExteriorSensorFaults()
{
  constexpr uint64_t now = 20000000;
  auto board = std::make_unique<adc::Snapshot>();
  auto reading = std::make_unique<piano_skin_temps>();
  board->state = PIANO_BOARD_TEMPS_RUNNING;
  board->periodMs = 5000;
  reading->version = PIANO_SKIN_TEMPS_VERSION;
  for (unsigned i = 0; i < adc::kChannelCount; ++i) {
    board->milliC[i] = 34700;
    board->atUs[i] = now;
  }
  const unsigned q = adc::channelIndex("quiet");
  const uint32_t all = (1u << adc::kChannelCount) - 1;
  for (unsigned fault = 0; fault < 4; ++fault) {
    board->validMask = fault == 0 ? all & ~(1u << q) : all;
    board->atUs[q] = fault == 1 ? now - 15001000 : now;
    board->milliC[q] = fault == 2 ? adc::kMaxMilliC + 1 : 34700;
    board->state = fault == 3 ? PIANO_BOARD_TEMPS_STOPPED : PIANO_BOARD_TEMPS_RUNNING;
    CHECK(adc::fillSkinTemps(*board, now, reading.get(), adc::kFreshPeriods));
    const Skin blend{reading->virtual_valid != 0, reading->virtual_milli_c, reading->virtual_used};
    const Skin surface = envelopeSkin(blend, reading->milli_c, reading->valid);
    CHECK(!surface.valid && !(reading->valid & (1u << kSkinQuiet)));
    for (unsigned d = 0; d < 2; ++d) {
      EnvelopeCap cap;
      CHECK(cap.update(d, surface.valid, surface.milliC) == envelopeTable(d)[kEnvelopeCeiling].khz && cap.fault() && cap.atCeiling());
    }
    CHECK(adc::fillSkinTemps(*board, now, reading.get(), 2, 1) && !reading->virtual_valid);
  }
}

[[gnu::noinline]] static void testJunctionTrips()
{
  const ClusterTrips stock;
  const Sensor &zone105 = kMap[0].sensors[1];
  const Sensor &zone118 = kMap[0].sensors[2];
  CHECK(sensorHot(zone105, stock) == 1050 && sensorRelease(zone105, stock) == 1000);
  CHECK(sensorHot(zone118, stock) == 1180 && sensorRelease(zone118, stock) == 1100);
  for (int32_t hot : {400, 900, 950, 1000, 1050}) {
    const ClusterTrips configured{hot};
    CHECK(sensorHot(zone105, configured) == hot && sensorHot(zone118, configured) == hot);
    CHECK(sensorRelease(zone105, configured) == hot - 50 && sensorRelease(zone118, configured) == hot - 50);
  }

  // The hottest zone can be farther from its own trip than a cooler zone.
  auto mStorage = std::make_unique<Monitor>();
  auto &m = *mStorage;
  m.poll({nullptr, [](void *, unsigned, uint32_t offset) {
            const unsigned s = (offset - kTmStatus) / 4;
            return kStatusValid | (s == 1 ? 1030u : s == 2 ? 1090u : 450u);
          }, [](void *, unsigned c) { return c == 0; }});
  const ThermalInput input = clusterThermal(m, 0, stock, false);
  CHECK(input.valid && !input.cut && input.hotExcessDeci == -20 && input.releaseExcessDeci == 30);
  CHECK(input.hottestDeci == 1090);
  const ThermalInput overridden = clusterThermal(m, 0, ClusterTrips{1000}, false);
  CHECK(overridden.valid && overridden.hotExcessDeci == 90 && overridden.hottestDeci == 1090);
}

[[gnu::noinline]] static void testCoolJunctionRecovery()
{
  const Skin cool{true, 40499, kSkinMask};
  CHECK(coolJunctionRecovery(true, cool, BatteryHeat::normal));
  CHECK(!coolJunctionRecovery(false, cool, BatteryHeat::normal));
  CHECK(!coolJunctionRecovery(true, {true, 40500, kSkinMask}, BatteryHeat::normal));
  CHECK(!coolJunctionRecovery(true, {false, 0, 0}, BatteryHeat::normal));
  for (auto heat : {BatteryHeat::warm, BatteryHeat::hot, BatteryHeat::critical}) {
    CHECK(!coolJunctionRecovery(true, cool, heat));
  }
  for (unsigned c = 0; c < 2; ++c) {
    const Sensor &sensor = kMap[c].sensors[kMap[c].cpuFirst];
    for (bool highPower : {false, true}) {
      const ClusterTrips trips = junctionEnvelope({950, 870}, highPower, cool, BatteryHeat::normal);
      CHECK(sensorHot(sensor, trips) == 950 && sensorRelease(sensor, trips) == (highPower ? 920 : 870));
      const uint32_t *levels = c ? kNcc1 : kNcc0;
      auto gStorage = std::make_unique<Governor>();
      auto &g = *gStorage;
      GovernorConfig config;
      config.stepMs = 5;
      config.riseMs = 100;
      g.init(CpuMode::govern, config, levels, 16, 15, 15);
      const auto sample = [&](int32_t junction, uint64_t ms, bool valid = true) {
        return g.thermal({valid, junction - sensorHot(sensor, trips), junction - sensorRelease(sensor, trips), false, junction}, ms);
      };
      CHECK(!sample(849, 5) && !sample(949, 10) && g.limit() == 15);
      CHECK(sample(950, 15) && g.limit() == 14);
      CHECK(sample(951, 20) && g.limit() == 13);        // rising at/over trip: immediate step, no 50 ms minimum
      CHECK(!sample(951, 65) && g.limit() == 13);       // stable at/over trip: hold
      CHECK(sample(952, 70) && g.limit() == 12);        // rising again: one level down
      CHECK(sample(920, 75) && !sample(920, 125) && g.limit() == 13 && g.ladderTripped());  // falling in band +1, stable holds
      CHECK(sample(919, 130));
      // Cool High Power (92 C release): falling under 920 clears tripped & restores top at once; ordinary 87 C steps +1 in band.
      CHECK(g.limit() == (highPower ? 15u : 14u) && g.ladderTripped() == !highPower);
      CHECK(sample(905, 230) == !highPower);
      CHECK(g.limit() == 15u && g.ladderTripped() == !highPower);
      CHECK(sample(850, 235, false) && g.limit() == 0);
    }
  }
}

[[gnu::noinline]] static void testElevatedJunctionEnvelope()
{
  const Skin cool{true, 40499, kSkinMask};
  const auto normal = BatteryHeat::normal;
  const ClusterTrips boot{950};
  CHECK(cpuJunctionTrips(boot, 95, true, 0).releaseDeci == 870);
  // The write handler takes up to 105 C; whether more than 95 C is in force is JunctionEnvelope's decision (testCoolTrip*).
  CHECK(cpuHotWriteError(true, 106) == EINVAL && cpuHotWriteError(true, 105) == 0);
  const auto requested = cpuJunctionTrips(boot, 95, true, 0);
  const ClusterTrips raised = junctionEnvelope(requested, true, cool, normal);
  CHECK(raised.coolRecovery);
  for (unsigned c = 0; c < 2; ++c) {
    const Controller &ctl = kMap[c];
    for (unsigned s = ctl.cpuFirst; s <= ctl.cpuLast; ++s) {
      const Sensor &zone = ctl.sensors[s];
      CHECK(zone.passiveDeci >= 1050 && sensorHot(zone, raised) == 950 && sensorRelease(zone, raised) == 920);
    }
  }
  auto lowerPassive = kMap[1].sensors[kMap[1].cpuFirst];
  lowerPassive.passiveDeci = 930;
  CHECK(sensorHot(lowerPassive, raised) == 930 && sensorRelease(lowerPassive, raised) == 900);
  CHECK(sensorRelease(lowerPassive, junctionEnvelope({1000, 910}, true, cool, normal)) == 910);

  const auto &zone = kMap[1].sensors[kMap[1].cpuFirst];
  const ClusterTrips cool85 = junctionEnvelope({850, 870}, true, cool, normal);
  CHECK(sensorHot(zone, cool85) == 850 && sensorRelease(zone, cool85) == 820);
  const ClusterTrips cool102 = junctionEnvelope({1020, 870}, true, cool, normal);
  CHECK(sensorHot(zone, cool102) == 1020 && sensorRelease(zone, cool102) == 870);   // the 3 C margin ends at the 95 C trip
  const auto checkOrdinaryRecovery = [&](ClusterTrips trips) {
    CHECK(!trips.coolRecovery && trips.hotDeci == 950 && sensorHot(zone, trips) == 950 && sensorRelease(zone, trips) == 870);
  };
  checkOrdinaryRecovery(junctionEnvelope(requested, true, {true, 40500, kSkinMask}, normal));
  checkOrdinaryRecovery(junctionEnvelope(requested, true, {false, 0, 0}, normal));
  checkOrdinaryRecovery(junctionEnvelope(requested, false, cool, normal));
  checkOrdinaryRecovery(junctionEnvelope(requested, true, cool, BatteryHeat::warm));
  const auto explicitRelease = cpuJunctionTrips(boot, 95, true, 900);
  CHECK(sensorRelease(zone, explicitRelease) == 900);
  // Without full OPP: the stock 8 C hysteresis (87 C), unless a release was given.
  CHECK(sensorRelease(zone, cpuJunctionTrips({}, 95, false, 0)) == 870);
  CHECK(sensorRelease(zone, cpuJunctionTrips({950, 990}, 105, false, 870)) == 990);

  for (int hot : {-1, 0, 84, 106, 107, 118}) {
    CHECK(cpuHotWriteError(true, hot) == EINVAL);
    CHECK(cpuHotWriteError(false, hot) == EPERM);
  }
  for (int hot : {85, 90, 95, 96, 100, 105}) {
    CHECK(cpuHotWriteError(true, hot) == 0);
    CHECK(cpuHotWriteError(false, hot) == EPERM);
  }
}

// A model of the limit cycle an explicit 93 C trip with the 92 C automatic release would trade: sustained load at the top OPP
// heats the cpu zone past the trip, the thermally limited cluster falls under the release point; the real Governor (step 50 ms,
// rise 100 ms) polls the real sensorHot()/sensorRelease() numbers with a small deterministic noise on every sample.
struct CycleResult {
  unsigned polls = 0, flips = 0, stepDowns = 0, recoveries = 0, clears = 0;
  bool tripped = false;
};
static CycleResult runCoolRecoveryCycle(const ClusterTrips &trips)
{
  const Sensor &sensor = kMap[1].sensors[kMap[1].cpuFirst];
  auto gStorage = std::make_unique<Governor>();
  auto &g = *gStorage;
  GovernorConfig config;
  config.stepMs = 5;
  config.riseMs = 100;
  g.init(CpuMode::govern, config, kNcc1, 16, 15, 15);
  const int32_t hot = sensorHot(sensor, trips);
  const int32_t release = sensorRelease(sensor, trips);
  const unsigned top = g.count() - 1u;
  CycleResult r;
  uint32_t lcg = 1;
  for (uint64_t ms = 0; ms < 240 * 5ull; ms += 5) {
    lcg = lcg * 1103515245u + 12345u;
    const int32_t noise = int32_t((lcg >> 16) % 10u);   // 0..9 deci-C, the same sequence every run
    // At the top OPP the load crosses the step-down point; limited, the zone hovers at 91.0..91.9 C.
    const int32_t junction = (g.limit() == top ? hot + 10 : 910) + noise;
    const unsigned before = g.limit();
    g.thermal({true, junction - hot, junction - release, false, junction}, ms);
    const unsigned after = g.limit();
    ++r.polls;
    r.stepDowns += after < before;
    r.recoveries += after > before;
    r.flips += (before == top) != (after == top);
  }
  r.clears = g.ladderClears();
  r.tripped = g.ladderTripped();
  return r;
}

[[gnu::noinline]] static void testCoolRecoveryLimitCycle()
{
  const Sensor &sensor = kMap[1].sensors[kMap[1].cpuFirst];
  // Under step_wise the release point governs tripped clearing (row 8) while falling under the trip steps up to top (row 6):
  // a 1 C margin (93/92 C) clears tripped repeatedly at 91.0..91.9 C; the 3 C cool-recovery margin (93/90 C) keeps tripped latched.
  const ClusterTrips oldTrips{930, 920};
  CHECK(sensorHot(sensor, oldTrips) == 930 && sensorRelease(sensor, oldTrips) == 920);
  const CycleResult old = runCoolRecoveryCycle(oldTrips);
  CHECK(old.polls == 240 && old.stepDowns == 120 && old.recoveries == 120 && old.clears == 120 && !old.tripped);
  const Skin cool{true, 40499, kSkinMask};
  const ClusterTrips newTrips = junctionEnvelope({930, 870}, true, cool, BatteryHeat::normal);
  const int32_t newRelease = sensorRelease(sensor, newTrips);
  CHECK(newRelease == 900 && newRelease == 930 - kCoolRecoveryMarginDeci);
  const CycleResult settled = runCoolRecoveryCycle(newTrips);
  CHECK(settled.polls == 240 && settled.clears == 0 && settled.tripped);
  const ClusterTrips trips94 = junctionEnvelope({940, 870}, true, cool, BatteryHeat::normal);
  CHECK(sensorRelease(sensor, trips94) == 910);
}

[[gnu::noinline]] static void testDiscoveryTickRecovery(unsigned cluster)
{
  constexpr auto power = PowerSource::external;
  constexpr auto normal = BatteryHeat::normal;
  constexpr uint64_t tick = 20;
  const Skin cool{true, 40499, kSkinMask};
  ClusterTrips trips = junctionEnvelope(cpuJunctionTrips({}, 105, true, 0), true, cool, normal);   // 105 / 97 C
  auto governor = std::make_unique<Governor>();
  GovernorConfig config;
  config.stepMs = 5;
  config.riseMs = 100;
  governor->init(CpuMode::govern, config, cluster ? kNcc1 : kNcc0, 16, 13, 15);
  governor->setRuntimeCaps(false, 0, kTop[cluster], true);
  governor->setBridgeReleaseBand(trips.coolRecovery);
  const auto &zone = kMap[cluster].sensors[kMap[cluster].cpuFirst];
  const auto sample = [&](int32_t junction, uint64_t poll) {
    governor->thermal({true, junction - sensorHot(zone, trips), junction - sensorRelease(zone, trips), false, junction}, 5 + poll * tick);
    return governor->tick({1000, power, kTop[cluster]});
  };
  CHECK(sample(1050, 0) == 14 && sample(1051, 1) == 13 && sample(1051, 2) == 13);   // first, rising, stable hold
  CHECK(sample(1050, 3) == 13 && governor->ladderTripped());                         // falling at trip -> hold (no lift)
  CHECK(sample(880, 4) == 15 && !governor->ladderTripped());                         // falling under 97 C release -> clear
  CHECK(sample(1050, 5) == 14 && sample(1052, 6) == 13);
  CHECK(sample(1040, 7) == 14 && sample(1045, 8) == 14 && governor->ladderTripped());  // falling in band +1, rising in band holds
  CHECK(sample(970, 9) == 15 && governor->ladderTripped());                          // falling in band reaches top, still tripped
  CHECK(sample(969, 10) == 15 && !governor->ladderTripped() && governor->khz(governor->level()) == kTop[cluster]);
  trips = junctionEnvelope({950, 870}, true, {true, 40500, kSkinMask}, normal);
  governor->setBridgeReleaseBand(trips.coolRecovery);
  CHECK(sample(950, 17) == 14 && governor->ladderTripped());
  CHECK(sample(940, 18) == 15 && governor->ladderTripped());                         // falling in band reaches top; 87 C release keeps tripped
  CHECK(sample(940, 24) == 15 && governor->ladderTripped());
}

[[gnu::noinline]] static void testBatteryGuard()
{
  int32_t t = 0;
  CHECK(!batteryTemp(false, 0, false, 0, t));
  CHECK(batteryTemp(true, 41000, false, 0, t) && t == 41000);
  CHECK(batteryTemp(true, 41000, true, 43500, t) == 2 && t == 43500);       // the warmer counts
  CHECK(batteryTemp(true, 46000, true, 43500, t) == 1 && t == 46000);
  CHECK(batteryTemp(true, 50000, true, 50000, t) == 3 && t == 50000);
  CHECK(batteryTemp(false, 46000, true, 130000, t) == false);          // out of range: none
  CHECK(batteryTemp(true, 130000, true, 39000, t) && t == 39000);
  BatteryGuard g;
  CHECK(g.update(true, 44900) == BatteryHeat::normal);
  CHECK(g.update(true, 45000) == BatteryHeat::warm);
  CHECK(g.update(true, 43000) == BatteryHeat::warm);                   // held down to 43.0
  CHECK(g.update(true, 42999) == BatteryHeat::normal);
  CHECK(g.update(true, 48000) == BatteryHeat::hot);                    // straight to hot
  CHECK(g.update(true, 45500) == BatteryHeat::hot);
  CHECK(g.update(true, 44900) == BatteryHeat::warm);                   // under 45: warm, until under 43
  CHECK(g.update(true, 56000) == BatteryHeat::critical);
  CHECK(g.update(true, 50000) == BatteryHeat::critical);
  CHECK(g.update(true, 49900) == BatteryHeat::hot);
  CHECK(g.update(false, 0) == BatteryHeat::hot && g.unknown());        // no reading keeps a higher level
  CHECK(g.update(true, 40000) == BatteryHeat::normal && !g.unknown());
  CHECK(g.update(false, 0) == BatteryHeat::warm);                      // no reading is never cool: no release
  CHECK(g.update(true, 40000) == BatteryHeat::normal);
  // the actions
  CHECK(batteryDemoted(PowerState::acStrong, BatteryHeat::normal) == PowerState::acStrong);
  CHECK(batteryDemoted(PowerState::acStrong, BatteryHeat::warm) == PowerState::acWeak);
  CHECK(batteryDemoted(PowerState::batteryHigh, BatteryHeat::warm) == PowerState::batteryAuto);
  CHECK(batteryDemoted(PowerState::lowPower, BatteryHeat::hot) == PowerState::lowPower);
  CHECK(batteryDemoted(PowerState::batteryLow, BatteryHeat::critical) == PowerState::batteryLow);
  // warm and above: the call sites pass the High Power leg off, so no floor
  CHECK(perfFloorKhz(1, 1958, 1555, batteryDemoted(PowerState::acStrong, BatteryHeat::warm), false, true) == 0);
  CHECK(perfFloorKhz(1, 1958, 1555, batteryDemoted(PowerState::batteryHigh, BatteryHeat::warm), false, true) == 0);
  CHECK(perfFloorKhz(1, 1958, 1555, batteryDemoted(PowerState::acStrong, BatteryHeat::normal), true, true) == 1958000);
  // the guard off: ac-weak + High Power floors (the GPU's rule); a demoted ac-weak (warm) does not
  CHECK(perfFloorKhz(1, 1958, 1555, PowerState::acWeak, true, true) == 1958000);
  CHECK(perfFloorKhz(1, 1958, 1555, batteryDemoted(PowerState::acStrong, BatteryHeat::warm), false, true) == 0);
  CHECK(!batteryHoldsBoosts(BatteryHeat::warm) && batteryHoldsBoosts(BatteryHeat::hot) && batteryHoldsBoosts(BatteryHeat::critical));
  CHECK(batteryCapMhz(1, BatteryHeat::warm, 1958, 1555, 1958, 1785) == 0);
  CHECK(batteryCapMhz(1, BatteryHeat::hot, 1958, 1555, 1958, 1785) == 1958 && batteryCapMhz(0, BatteryHeat::hot, 1958, 1555, 1958, 1785) == 1555);
  CHECK(batteryCapMhz(1, BatteryHeat::hot, 0, 0, 1958, 1785) == 1958 && batteryCapMhz(0, BatteryHeat::hot, 0, 0, 1958, 1785) == 1785);
  CHECK(batteryCapMhz(0, BatteryHeat::critical, 1958, 1555, 1958, 1785) == 384 && batteryCapMhz(1, BatteryHeat::critical, 0, 0, 0, 0) == 1017);
}

// ------------------------------------------------------------------------------------------------- the full-table branch model
namespace envsim {
constexpr uint64_t kPollMs = 5;
struct Scenario {
  int32_t (*skin)(uint64_t ms);
  bool (*skinValid)(uint64_t ms);
  int32_t (*batt)(uint64_t ms);
  ThermalInput (*heat)(uint64_t ms);
  uint64_t launchEveryMs = 3000;   // an app launch this often (the launch pin, 1.5 s)
  uint64_t endMs = 60000;
  bool envelope = true, guard = true, highPower = false;
};
struct Result {
  unsigned polls = 0, aboveLimit = 0, aboveCeiling = 0, aboveBattery = 0, floorWhileWarm = 0, boostWhileHot = 0;
  uint64_t topMsCool = 0, coolMs = 0;          // ms at the cluster's top level while skin < 42 C and no heat
  uint32_t minKhzCool = 0xffffffffu, khzAt425 = 0;
};
inline Result run(unsigned c, const Scenario &p)
{
  Result r;
  const uint32_t *t = c ? kNcc1 : kNcc0;
  GovernorConfig gc;
  gc.externalKhz = capKhz(c ? 4320 : 3532);
  gc.batteryKhz = capKhz(c ? 1958 : 1785);
  gc.hispeedKhz = c ? 1800000 : 1500000;
  gc.stepMs = 5;
  auto gStorage = std::make_unique<Governor>();
  auto &g = *gStorage;
  g.init(CpuMode::govern, gc, t, 16, c ? 13 : 15, 0);
  g.setRiseMs(100);
  EnvelopeCap env;
  SceneCaps scene;
  BoostLatch latch;
  BatteryGuard guard;
  const Scene sc = sceneFor(p.highPower);
  for (uint64_t ms = 0; ms < p.endMs; ms += kPollMs) {
    const ThermalInput th = p.heat ? p.heat(ms) : ThermalInput{true, -150, -70, false};
    g.thermal(th, ms);
    const bool sv = p.skinValid ? p.skinValid(ms) : true;
    const int32_t skin = p.skin(ms);
    env.update(c, sv, skin);
    scene.update(c, Skin{sv, skin, kSkinMask});
    const SkinLimits sl = skinLimits(p.envelope, env, scene, sc);
    latch.update(sv, skin, sl.boostLimitMilli, sl.boostClearMilli);
    const int32_t b = p.batt ? p.batt(ms) : 35000;
    int32_t bt = 0;
    const BatteryHeat heat = p.guard ? guard.update(batteryTemp(true, b, false, 0, bt), bt) : BatteryHeat::normal;
    const PowerState ps = batteryDemoted(powerState(true, false, true, false, p.highPower), heat);
    const bool boosts = sv && !latch.latched() && !batteryHoldsBoosts(heat);
    const uint64_t launchMs = p.launchEveryMs ? ms / p.launchEveryMs * p.launchEveryMs : 0;
    const BoostKind bk = boosts && p.launchEveryMs ? boostAt(ms * 1000000ull, launchMs ? launchMs * 1000000ull : 1, 1500, 0, 200)
                                                   : BoostKind::none;
    const bool gateOk = g.limit() >= g.count() - 1u;
    const FullBoost fb = fullBoost({bk, gateOk, true, false, false, p.envelope || scene.allowsBoost(sc), c ? 4089u : 2745u,
                                    c ? 1958u : 1152u});
    const uint32_t stepKhz = sl.stepKhz;
    uint32_t perfKhz = stepKhz ? stepKhz : capKhz(c ? 4320 : 3532);
    if (capKhz(fb.capMhz) > perfKhz) perfKhz = capKhz(fb.capMhz);
    const uint32_t floorKhz = perfFloorKhz(c, 1958, 1555, ps, p.highPower && heat == BatteryHeat::normal, true);
    g.setBoostFloor(fb.floorKhz > floorKhz ? fb.floorKhz : floorKhz);
    g.setDownTicks(downTicksFor(100, 20));
    g.setRuntimeCaps(false, 0, perfKhz, true);
    // Apply the sensor fault, envelope ceiling and battery caps after the floor and launch pin, as in cpuTick.
    if (!sv) g.setRuntimeCaps(false, 0, fullCapKhz(g.perfKhz(), skinFaultCap(c)));
    if (p.envelope && env.atCeiling()) g.setRuntimeCaps(false, 0, fullCapKhz(g.perfKhz(), env.khz()));
    const uint32_t bcap = capKhz(batteryCapMhz(c, heat, 1958, 1555, 1958, 1785));
    if (bcap) g.setRuntimeCaps(false, 0, fullCapKhz(g.perfKhz(), bcap));
    const unsigned level = ms % 20 == 0 ? g.tick({1000, PowerSource::external}) : g.enforce(PowerSource::external);
    const uint32_t khz = g.khz(level);
    ++r.polls;
    r.aboveLimit += level > g.limit();
    if ((p.envelope && env.atCeiling() && khz > env.khz()) || (!sv && khz > skinFaultCap(c))) ++r.aboveCeiling;
    if (bcap && khz > bcap) ++r.aboveBattery;
    if (heat >= BatteryHeat::warm && floorKhz) ++r.floorWhileWarm;
    if (heat >= BatteryHeat::hot && fb.floorKhz) ++r.boostWhileHot;
    if (sv && skin == 42500 && !r.khzAt425) r.khzAt425 = khz;
    if (ms >= 1000 && sv && skin < 42000 && th.hotExcessDeci < 0 && heat == BatteryHeat::normal) {   // after the first ramp-up
      r.coolMs += kPollMs;
      if (khz == t[15]) r.topMsCool += kPollMs;
      if (khz < r.minKhzCool) r.minKhzCool = khz;
    }
  }
  return r;
}
// skin: 36 C, up 0.5 C/s to 49 C, held, down to 36 C (a sustained load against a ceiling it must respect)
inline int32_t rampSkin(uint64_t ms)
{
  const int64_t s = int64_t(ms);
  if (s < 26000) return 36000 + int32_t(s / 2);           // 36 -> 49 C
  if (s < 34000) return 49000;
  if (s < 60000) return 49000 - int32_t((s - 34000) / 2); // 49 -> 36 C
  return 36000;
}
inline int32_t coolSkin(uint64_t) { return 38000; }
inline int32_t battRamp(uint64_t ms)
{
  const int64_t s = int64_t(ms);
  if (s < 20000) return 40000 + int32_t(s * 16 / 20);     // 40 -> 56 C
  if (s < 30000) return 56000;
  return 56000 - int32_t((s - 30000) * 16 / 30);          // 56 -> 40 C
}
inline bool faultMid(uint64_t ms) { return ms < 20000 || ms >= 30000; }
inline ThermalInput hotEvery(uint64_t ms)   // the junction at its 95 C trip for 30 ms of every 700 ms
{
  return ms % 700 < 30 ? ThermalInput{true, 5, 85, false} : ms % 700 < 300 ? ThermalInput{true, -30, 50, false}
                                                                           : ThermalInput{true, -150, -70, false};
}
}  // namespace envsim

[[gnu::noinline]] static void testModel()
{
  using namespace envsim;
  for (unsigned c = 0; c < 2; ++c) {
    // the skin ramp: never above the ceiling's caps once it holds, never above the junction limit
    Scenario scenario{rampSkin, nullptr, nullptr, nullptr};
    Result result = run(c, scenario);
    CHECK(result.polls == 12000 && result.aboveLimit == 0 && result.aboveCeiling == 0 && result.aboveBattery == 0);
    // cool skin, cool battery, no junction heat: the top level (the floor and the pin never pull it down)
    scenario = Scenario{coolSkin, nullptr, nullptr, nullptr};
    result = run(c, scenario);
    CHECK(result.coolMs > 0 && result.topMsCool == result.coolMs && result.minKhzCool == kTop[c]);
    if (result.topMsCool != result.coolMs) std::printf("cool c%u: %llu of %llu ms at the top, min %u kHz\n", c, (unsigned long long)result.topMsCool,
                                               (unsigned long long)result.coolMs, result.minKhzCool);
    // the battery ramp 40 -> 56 -> 40 C: no floor from 45 C, no boost from 48 C, the caps hold
    scenario = Scenario{coolSkin, nullptr, battRamp, nullptr};
    result = run(c, scenario);
    CHECK(result.aboveBattery == 0 && result.floorWhileWarm == 0 && result.boostWhileHot == 0 && result.aboveLimit == 0);
    // junction heat on top of the ramp: the 95 C limit still wins every poll
    scenario = Scenario{rampSkin, nullptr, battRamp, hotEvery};
    result = run(c, scenario);
    CHECK(result.aboveLimit == 0 && result.aboveCeiling == 0 && result.aboveBattery == 0 && result.floorWhileWarm == 0);
    // a skin fault in the middle of the ramp: the ceiling's caps (and the stock fault caps) hold through it
    scenario = Scenario{rampSkin, faultMid, nullptr, nullptr};
    result = run(c, scenario);
    CHECK(result.aboveCeiling == 0 && result.aboveLimit == 0);
    // High Power: the envelope also caps the nolimits scene's free band 45-51 C
    scenario = Scenario{rampSkin, nullptr, nullptr, nullptr};
    scenario.highPower = true;
    scenario.launchEveryMs = 0;
    result = run(c, scenario);
    CHECK(result.aboveCeiling == 0 && result.aboveLimit == 0);
    CHECK(result.khzAt425 == (c ? 3072000u : 2745600u));
    // With the stock High Power scene selected, 42.5 C is still in its uncapped band.
    scenario.envelope = false;
    result = run(c, scenario);
    CHECK(result.aboveLimit == 0 && result.khzAt425 == kTop[c]);
  }
}

// combined8 (THERMAL-ENVELOPE.md 4.4 item 3): the GPU's power state under the battery guard (PianoThermal.cpp gpuPowerStateReport):
// normal = Perf.h gpuPowerState exactly (the guard off reads normal: today), warm = the demoted state (no GPU floor where the CPU loses
// its floor), hot and critical keep the floor off; the demotion is idempotent (the battery-strict branch is demoted
// again); the CPU's floor and the GPU's floor go off together.
[[gnu::noinline]] static void testGpuPowerState()
{
  const PowerState all[] = {PowerState::acStrong, PowerState::acWeak, PowerState::batteryHigh, PowerState::batteryAuto,
                            PowerState::lowPower, PowerState::batteryLow};
  for (const PowerState s : all) {
    CHECK(gpuPowerStateGuarded(s, BatteryHeat::normal) == gpuPowerState(s));
    CHECK(gpuPowerStateGuarded(s, BatteryHeat::hot) == gpuPowerState(batteryDemoted(s, BatteryHeat::hot)));
    CHECK(gpuPowerStateGuarded(s, BatteryHeat::critical) == gpuPowerState(batteryDemoted(s, BatteryHeat::critical)));
    const GpuPowerState warm = gpuPowerStateGuarded(s, BatteryHeat::warm);
    CHECK(warm != GpuPowerState::floor);                                             // warm: never a floor
    CHECK(warm == gpuPowerState(batteryDemoted(s, BatteryHeat::warm)));
    CHECK(batteryDemoted(batteryDemoted(s, BatteryHeat::warm), BatteryHeat::warm) == batteryDemoted(s, BatteryHeat::warm));
    // the lower power states keep their own: Low Power / battery-low stay at the ceiling, the governor stays the governor
    if (gpuPowerState(s) != GpuPowerState::floor) CHECK(warm == gpuPowerState(s));
    for (const BatteryHeat h : {BatteryHeat::normal, BatteryHeat::warm, BatteryHeat::hot, BatteryHeat::critical}) {
      // the CPU floor (perfFloorKhz on the demoted state) and the GPU floor are on together or off together, in both Energy Modes:
      // the CPU call sites pass the High Power leg off when the guard holds the battery warm or hotter
      const PowerState d = batteryDemoted(s, h);
      const bool hp = h == BatteryHeat::normal;
      const bool cpuFloor = perfFloorKhz(1, 1958, 1555, d, hp, true) != 0;
      const bool gpuFloor = gpuPowerStateGuarded(s, h, hp) == GpuPowerState::floor;
      CHECK(cpuFloor == gpuFloor);
      // never a floor and never more than the governor from warm up
      if (h != BatteryHeat::normal) CHECK(!gpuFloor && !cpuFloor);
    }
  }
  CHECK(gpuPowerStateGuarded(PowerState::acStrong, BatteryHeat::normal) == GpuPowerState::floor);
  CHECK(gpuPowerStateGuarded(PowerState::acStrong, BatteryHeat::warm) == GpuPowerState::governor);
  CHECK(gpuPowerStateGuarded(PowerState::batteryHigh, BatteryHeat::warm) == GpuPowerState::governor);
  CHECK(gpuPowerStateGuarded(PowerState::lowPower, BatteryHeat::warm) == GpuPowerState::lowCap);
  CHECK(gpuPowerStateGuarded(PowerState::acWeak, BatteryHeat::normal, true) == GpuPowerState::floor);
  CHECK(darkGpuPowerState(gpuPowerStateGuarded(PowerState::acWeak, BatteryHeat::normal, true), true) == GpuPowerState::governor);
  for (const BatteryHeat h : {BatteryHeat::warm, BatteryHeat::hot, BatteryHeat::critical}) {
    CHECK(gpuPowerStateGuarded(PowerState::acWeak, h, true) == GpuPowerState::governor);
    CHECK(gpuPowerStateGuarded(PowerState::acStrong, h, true) == GpuPowerState::governor);
  }
  // the guard's levels through the hysteresis, with the GPU state on an ac-strong charger
  BatteryGuard g;
  struct Row { int32_t milli; GpuPowerState want; };
  const Row rows[] = {{40000, GpuPowerState::floor},  {44999, GpuPowerState::floor},    {45000, GpuPowerState::governor},
                      {43000, GpuPowerState::governor}, {42999, GpuPowerState::floor},  {48000, GpuPowerState::governor},
                      {45000, GpuPowerState::governor},  {44999, GpuPowerState::governor}, {55000, GpuPowerState::governor},
                      {50000, GpuPowerState::governor},  {49999, GpuPowerState::governor},   {44999, GpuPowerState::governor},
                      {42999, GpuPowerState::floor}};
  for (const Row &r : rows) CHECK(gpuPowerStateGuarded(PowerState::acStrong, g.update(true, r.milli)) == r.want);
  CHECK(gpuPowerStateGuarded(PowerState::acStrong, g.update(false, 0)) == GpuPowerState::governor);   // no reading: no floor
}

// piano-dark-idle bit 2 (include/PianoDarkIdle.h): while dark the external-power floors go (CPU and GPU) in every power state, the
// ceilings stay (Low Power, the guard); lit, the floors as before; the tick and the firmware check while dark.
[[gnu::noinline]] static void testDarkIdle()
{
  using namespace perf;
  for (PowerState s : {PowerState::acStrong, PowerState::batteryHigh, PowerState::acWeak, PowerState::batteryAuto, PowerState::lowPower,
                       PowerState::batteryLow}) {
    for (unsigned c = 0; c < 2; ++c) {
      CHECK(perfFloorKhz(c, 1958, 1555, s, true, true, true) == 0);
      CHECK(perfFloorKhz(c, 1958, 1555, s, true, true, false) == perfFloorKhz(c, 1958, 1555, s, true, true));
    }
    const GpuPowerState g = gpuPowerStateGuarded(s, BatteryHeat::normal);
    CHECK(darkGpuPowerState(g, true) == (g == GpuPowerState::floor ? GpuPowerState::governor : g));
    CHECK(darkGpuPowerState(g, false) == g);
    CHECK(darkGpuPowerState(gpuPowerStateGuarded(s, BatteryHeat::hot), true) == gpuPowerState(batteryDemoted(s, BatteryHeat::hot)));   // a ceiling stays
  }
  CHECK(perfFloorKhz(1, 1958, 1555, PowerState::acStrong, true, true, false) == 1958000);   // lit: back
  CHECK(perfFloorKhz(1, 1958, 1555, PowerState::acWeak, true, true, false) == 1958000);     // ac-weak + High Power, lit: back
  CHECK(pianodark::cpuTickMs(20, true, true) == pianodark::kCpuTickMs && pianodark::cpuTickMs(20, false, true) == 20);
  CHECK(pianodark::cpuTickMs(100, true, true) == 250 && pianodark::cpuTickMs(1000, true, true) == 1000);
  CHECK(pianodark::cpuFwCheckMs(1000, true) == pianodark::kCpuFwCheckMs && pianodark::cpuFwCheckMs(1000, false) == 1000);
}

// smooth-1220 round 7: a heat ramp against the stock die trip. The stock DT throttles each cluster's cpufreq at 95 C (step_wise,
// 4 ms passive polling); outside the 105 C state our ceiling may never exceed it (kOrdinaryJunctionC) and, in every envelope
// (AC/High Power with a cool or warm skin, battery), no CPU zone may sit at or above 95 C without the ladder tripped and the clock
// below the top.
[[gnu::noinline]] static void testStockDieTripRamp()
{
  CHECK(kOrdinaryJunctionC == 95 && kMaxJunctionC == 105);
  const Skin skins[] = {{true, 40499, kSkinMask}, {true, 45000, kSkinMask}, {false, 0, 0}};
  unsigned hotSamples = 0;
  for (unsigned c = 0; c < 2; ++c) {
    for (unsigned s = kMap[c].cpuFirst; s <= kMap[c].cpuLast; ++s) {
      const Sensor &sensor = kMap[c].sensors[s];
      for (bool highPower : {false, true})
        for (const Skin &skin : skins)
          for (bool fullOpp : {true, false}) {
            const ClusterTrips trips =
                junctionEnvelope(cpuJunctionTrips({}, kOrdinaryJunctionC, fullOpp, 0), highPower, skin, BatteryHeat::normal);
            CHECK(sensorHot(sensor, trips) <= 950 && sensorRelease(sensor, trips) <= 920);
            auto gStorage = std::make_unique<Governor>();
            auto &g = *gStorage;
            GovernorConfig config;
            config.stepMs = 5;
            config.riseMs = 100;
            g.init(CpuMode::govern, config, c ? kNcc1 : kNcc0, 16, 15, 15);
            uint64_t ms = 0;
            const auto sample = [&](int32_t junction) {
              ms += 5;
              g.thermal({true, junction - sensorHot(sensor, trips), junction - sensorRelease(sensor, trips), false, junction}, ms);
              if (junction >= 950) {
                ++hotSamples;
                CHECK(g.ladderTripped() && g.limit() < 15u);
              }
            };
            for (int32_t j = 850; j <= 1000; j += 5) sample(j);       // +1 C per 5 ms: a prime-core burst
            for (unsigned i = 0; i < 40; ++i) sample(1000);
            for (int32_t j = 1000; j >= 850; j -= 5) sample(j);
            CHECK(g.limit() == 15u && !g.ladderTripped());              // released once cool
          }
    }
  }
  CHECK(hotSamples > 0);
}

// The same ramp through Tsens.h's Monitor and clusterThermal with the Governor bound to the cluster's zones (the per-zone
// step_wise ladder, as the kext runs it): every cpu-* zone of both clusters in turn is the heating one, under every power
// envelope, skin and full-OPP case. The other zones of the cluster start 4 C hotter and fall 0.5 C per poll while the heating
// zone climbs past the trip: the single hottest series read that as falling and lifted the limit; per zone, the climbing zone
// holds it. No poll with any zone at/over 95 C at the top level, no lift while a zone at/over its trip is not falling, released
// only with every zone under its trip and every tripped zone under its release point.
struct ZoneRamp {
  uint32_t words[kControllers][kMaxSensors] = {};
  Monitor monitor;
  ZoneReadings zones;
  Governor g;
  unsigned atTop = 0, lifted = 0, badRelease = 0, hot = 0;

  int32_t deci[ZoneReadings::kMax] = {};

  [[gnu::noinline]] void sample(unsigned c, const ClusterTrips &trips, uint64_t ms)
  {
    const Controller &k = kMap[c];
    for (unsigned s = k.cpuFirst; s <= k.cpuLast; ++s) words[c][s] = kStatusValid | uint32_t(deci[s - k.cpuFirst] & 0xfff);
    int32_t before[ZoneReadings::kMax];
    for (unsigned z = 0; z < ZoneReadings::kMax; ++z) before[z] = zones.deci[z];
    const bool first = ms == 5;
    monitor.poll({this, [](void *ctx, unsigned cc, uint32_t reg) { return static_cast<ZoneRamp *>(ctx)->words[cc][(reg - kTmStatus) / 4]; },
                  [](void *, unsigned) { return true; }});
    const ThermalInput in = clusterThermal(monitor, c, trips, false, &zones);
    const unsigned limitBefore = g.limit();
    const bool trippedBefore = g.ladderTripped();
    g.thermal(in, ms);
    bool over = false, holding = false;
    for (unsigned z = 0; z < zones.count; ++z)
      if (zones.deci[z] >= zones.hotDeci[z]) {
        over = true;
        if (!first && zones.deci[z] >= before[z]) holding = true;
      }
    if (over) {
      ++hot;
      if (g.limit() >= g.count() - 1u) ++atTop;
    }
    if (holding && g.limit() > limitBefore) ++lifted;
    if (trippedBefore && !g.ladderTripped())
      for (unsigned z = 0; z < zones.count; ++z)
        if (zones.deci[z] >= zones.releaseDeci[z]) ++badRelease;   // every zone of this ramp tripped (all start over 95 C)
  }
};

[[gnu::noinline]] static unsigned runZoneRamp(unsigned c, unsigned heat, const ClusterTrips &trips)
{
  const unsigned n = kMap[c].cpuLast - kMap[c].cpuFirst + 1u;
  auto r = std::make_unique<ZoneRamp>();
  GovernorConfig config;
  config.stepMs = 5;
  config.riseMs = 100;
  r->g.init(CpuMode::govern, config, c ? kNcc1 : kNcc0, 16, 15, 15);
  r->g.bindZones(&r->zones);
  uint64_t ms = 0;
  int32_t others = 940;
  const auto poll = [&](int32_t j) {
    for (unsigned z = 0; z < n; ++z) r->deci[z] = z == heat ? j : others - int32_t(z % 3u);
    r->sample(c, trips, ms += 5);
  };
  // The others reach 99.5 C, then fall 0.1 C per poll while the heating zone climbs under them from 95.0 C at 0.1 C per poll:
  // the hottest series falls the whole time (the single-series ladder lifted the limit every poll), the heating zone rises.
  for (; others < 995; others += 5) poll(others - 60);
  for (int32_t j = 950; j < 990; ++j, --others) poll(j);
  for (int32_t j = 990; j <= 1000; j += 2) poll(j);
  for (unsigned i = 0; i < 40; ++i, others -= 3) poll(1000);
  for (int32_t j = 1000; j >= 800; j -= 5) poll(j);
  others = 800;
  for (unsigned i = 0; i < 3; ++i) poll(795 - int32_t(i) * 5);
  CHECK(r->atTop == 0 && r->lifted == 0 && r->badRelease == 0);
  CHECK(r->g.limit() == 15u && !r->g.ladderTripped());
  return r->hot;
}

[[gnu::noinline]] static void testStockDieTripRampPerZone()
{
  const Skin skins[] = {{true, 40499, kSkinMask}, {true, 45000, kSkinMask}, {false, 0, 0}};
  unsigned runs = 0, hot = 0;
  for (unsigned c = 0; c < 2; ++c) {
    const unsigned n = kMap[c].cpuLast - kMap[c].cpuFirst + 1u;
    for (unsigned heat = 0; heat < n; ++heat)
      for (bool highPower : {false, true})
        for (const Skin &skin : skins)
          for (bool fullOpp : {true, false}) {
            const ClusterTrips trips =
                junctionEnvelope(cpuJunctionTrips({}, kOrdinaryJunctionC, fullOpp, 0), highPower, skin, BatteryHeat::normal);
            hot += runZoneRamp(c, heat, trips);
            ++runs;
          }
  }
  CHECK(runs == (12u + 4u) * 2u * 3u * 2u && hot > 0);

  // The seven cpu-0-* zones whose stock passive trip is 118 C (stock: core pause only): at the daily 95 C trip they trip the
  // cluster ladder at 95 C like the others (ours stricter, unchanged); with the stock trips their own 118 / 110 C.
  const ClusterTrips daily = cpuJunctionTrips({}, kOrdinaryJunctionC, true, 0), stock{};
  unsigned at118 = 0;
  for (unsigned s = kMap[0].cpuFirst; s <= kMap[0].cpuLast; ++s) {
    const Sensor &sn = kMap[0].sensors[s];
    if (sn.passiveDeci != 1180) continue;
    ++at118;
    CHECK(sensorHot(sn, daily) == 950 && sensorRelease(sn, daily) == 870);
    CHECK(sensorHot(sn, stock) == 1180 && sensorRelease(sn, stock) == 1100);
  }
  CHECK(at118 == 7);
  std::printf("envelope: per-zone stock die-trip ramp %u runs (every cpu-* zone x envelope x skin x full OPP), %u hot polls\n", runs,
              hot);
}

// ------------------------------------------------------------------------------------------------ the 105 C state
// One pass of cpuTick's inputs: the battery reading through BatteryGuard, the power state demoted by the guard's verdict (which the
// switch machdep.piano_cpufreq_battery_guard sets to normal when it is 0), then JunctionEnvelope.
struct CoolPass {
  PowerSource source = PowerSource::external;
  bool strong = true, lowPower = false, highPower = true, guardOn = true, battValid = true, fullOpp = true, fresh = true;
  int32_t battMilli = 35000;
  Skin skin{true, 35000, kSkinMask};
  uint32_t hotC = 105;
  BatteryGuard guard;
  JunctionEnvelope envelope;

  PowerState state() const
  {
    return batteryDemoted(powerState(source == PowerSource::external, source == PowerSource::battery, strong, lowPower, highPower),
                          guardOn ? guard.level() : BatteryHeat::normal);
  }
  ClusterTrips pass()
  {
    guard.update(battValid, battMilli);
    return envelope.update({}, hotC, fullOpp, 0, {source, state(), fresh, highPower, skin, guard});
  }
  bool at105()
  {
    const ClusterTrips t = pass();
    CHECK(t.hotDeci == (envelope.coolState() ? 1050 : 950));
    return t.hotDeci == 1050;
  }
};

// Each condition that leaves takes the trip to 95 C on the next pass, and back once it holds again.
[[gnu::noinline]] static void testCoolTripConditions()
{
  struct Case { const char *name; void (*leave)(CoolPass &); bool recovery; };
  const Case cases[] = {
      {"power: on battery, High Power", [](CoolPass &p) { p.source = PowerSource::battery; }, true},
      {"power: source unknown", [](CoolPass &p) { p.source = PowerSource::unknown; }, true},
      {"power: weak charger (ac-weak)", [](CoolPass &p) { p.strong = false; }, true},
      {"mode: not High Power", [](CoolPass &p) { p.highPower = false; }, false},
      {"mode: Low Power", [](CoolPass &p) { p.lowPower = true; p.highPower = false; }, false},
      {"battery: 45.0 C", [](CoolPass &p) { p.battMilli = 45000; }, false},
      {"battery: missing or stale", [](CoolPass &p) { p.battValid = false; }, false},
      {"battery: 45.0 C, guard switch 0", [](CoolPass &p) { p.battMilli = 45000; p.guardOn = false; }, false},
      {"battery: missing, guard switch 0", [](CoolPass &p) { p.battValid = false; p.guardOn = false; }, false},
  };
  for (const Case &c : cases)
    for (const bool fullOpp : {true, false}) {
      const int before = failures;
      CoolPass p;
      p.fullOpp = fullOpp;
      CHECK(p.at105());
      c.leave(p);
      const ClusterTrips t = p.pass();
      CHECK(t.hotDeci == 950 && t.releaseDeci == 870 && t.coolRecovery == c.recovery);
      const Sensor &zone = kMap[1].sensors[kMap[1].cpuFirst];
      CHECK(sensorHot(zone, t) == 950 && sensorRelease(zone, t) == (c.recovery ? 920 : 870));   // as before the 105 C state
      for (unsigned i = 0; i < 10; ++i) CHECK(!p.at105());
      p.source = PowerSource::external, p.strong = p.highPower = p.guardOn = p.battValid = true, p.lowPower = false;
      p.battMilli = 35000;
      CHECK(p.at105());
      if (failures != before) std::printf("  cool trip: %s\n", c.name);
    }
  // Each edge, and the battery's 45 / 43 C hysteresis.
  CoolPass p;
  p.battMilli = 44999;
  CHECK(p.at105());
  p.battMilli = 45000;
  CHECK(!p.at105());
  p.battMilli = 43000;
  CHECK(!p.at105());
  p.battMilli = 42999;
  CHECK(p.at105());
}

// Entering takes a fresh power reading, staying does not (the source is read every second then). The read is asked for only while it is
// all that is missing.
[[gnu::noinline]] static void testCoolTripFreshness()
{
  CoolPass p;
  p.fresh = false;
  for (unsigned i = 0; i < 10; ++i) CHECK(!p.at105() && p.envelope.needsPower());
  p.battMilli = 45000;
  CHECK(!p.at105() && !p.envelope.needsPower());
  p.battMilli = 35000, p.source = PowerSource::battery;
  CHECK(!p.at105() && !p.envelope.needsPower());
  p.source = PowerSource::external, p.fresh = true;
  CHECK(p.at105() && !p.envelope.needsPower());
  p.fresh = false;
  CHECK(p.at105() && !p.envelope.needsPower());
  p.highPower = false;                   // out, and back on the old reading
  CHECK(!p.at105() && !p.envelope.needsPower());
  p.highPower = true;
  CHECK(!p.at105() && p.envelope.needsPower());
}

// The stock 8 C hysteresis at the 105 C trip, for every zone; at 95 C the releases stay 87 / 92 C.
[[gnu::noinline]] static void testCoolTripRelease()
{
  for (const bool fullOpp : {true, false}) {
    CoolPass p;
    p.fullOpp = fullOpp;
    const ClusterTrips hot = p.pass();
    p.hotC = 95;
    const ClusterTrips ordinary = p.pass();
    CHECK(hot.coolRecovery && ordinary.coolRecovery);
    for (unsigned c = 0; c < 2; ++c)
      for (unsigned s = kMap[c].cpuFirst; s <= kMap[c].cpuLast; ++s) {
        CHECK(sensorHot(kMap[c].sensors[s], hot) == 1050 && sensorRelease(kMap[c].sensors[s], hot) == 970);
        CHECK(sensorHot(kMap[c].sensors[s], ordinary) == 950 && sensorRelease(kMap[c].sensors[s], ordinary) == 920);
      }
  }
}

// The skin has no part in the 105 C state: warm, missing or stale it neither keeps it closed nor ends it; the battery does. It decides
// cool recovery as before, and with it the release of the 95 C trip.
[[gnu::noinline]] static void testCoolTripIgnoresSkin()
{
  const Skin skins[] = {{true, 39000, kSkinMask}, {true, 41000, kSkinMask}, {true, 46000, kSkinMask}, {}, {false, 39000, kSkinMask}};
  const Sensor &zone = kMap[1].sensors[kMap[1].cpuFirst];
  for (const Skin &skin : skins) {
    const int before = failures;
    const bool cool = skin.valid && skin.milliC < 40500;
    CoolPass p;
    p.skin = skin;
    for (unsigned i = 0; i < 100; ++i) {             // entered with this skin, and held
      const ClusterTrips t = p.pass();
      CHECK(t.hotDeci == 1050 && t.releaseDeci == 970 && t.coolRecovery == cool && sensorRelease(zone, t) == 970);
    }
    for (const Skin &next : skins) {                 // every change to another one, and back
      p.skin = next;
      CHECK(p.at105());
      p.skin = skin;
      CHECK(p.at105());
    }
    p.battMilli = 44999;
    CHECK(p.at105());
    p.battMilli = 45000;                             // the next pass, and closed down to 43.0 C
    const ClusterTrips warm = p.pass();
    CHECK(warm.hotDeci == 950 && !warm.coolRecovery && sensorRelease(zone, warm) == 870);
    for (const int32_t milli : {44000, 43000, 44999, 43000}) {
      p.battMilli = milli;
      CHECK(!p.at105());
    }
    p.battMilli = 42999;
    CHECK(p.at105());
    p.strong = false;                                // the 95 C trip keeps the skin test
    const ClusterTrips ordinary = p.pass();
    CHECK(ordinary.hotDeci == 950 && ordinary.coolRecovery == cool && sensorRelease(zone, ordinary) == (cool ? 920 : 870));
    if (failures != before) std::printf("  cool trip: skin %d.%d C, valid %d\n", skin.milliC / 1000, skin.milliC / 100 % 10, skin.valid);
  }
}

// Whatever a row, sysctl or boot argument asked for, in every power state: never above 105.0 C, above 95.0 C in the one state only.
[[gnu::noinline]] static void testCoolTripInvariants()
{
  constexpr uint32_t asked[] = {0, 40, 85, 95, 96, 100, 104, 105, 106, 110, 118, 1000, 0x7fffffffu, 0xffffffffu};
  constexpr PowerState states[] = {PowerState::acStrong, PowerState::acWeak, PowerState::batteryHigh, PowerState::batteryAuto,
                                   PowerState::lowPower, PowerState::batteryLow};
  unsigned above95 = 0, runs = 0;
  for (const uint32_t hotC : asked)
    for (const PowerState state : states)
      for (const PowerSource source : {PowerSource::external, PowerSource::battery, PowerSource::unknown})
        for (const bool high : {false, true})
          for (const Skin &skin : {Skin{true, 30000, kSkinMask}, Skin{true, 40499, kSkinMask}, Skin{true, 40500, kSkinMask}, Skin{}})
            for (const int32_t battery : {20000, 44999, 45000, 48000, 55000, -1})
              for (const unsigned flags : {0u, 1u, 2u, 3u}) {
                const bool fullOpp = flags & 1u, fresh = flags & 2u;
                BatteryGuard guard;
                guard.update(battery >= 0, battery);
                JunctionEnvelope e;
                const ClusterTrips t = e.update({}, hotC, fullOpp, 0, {source, state, fresh, high, skin, guard});
                const bool allowed = fresh && state == PowerState::acStrong && source == PowerSource::external && high &&
                    battery >= 0 && battery < 45000;
                const int32_t most = allowed ? 1050 : 950;
                CHECK(t.hotDeci > 0 && t.hotDeci <= most);
                CHECK(t.coolRecovery == (high && skin.valid && skin.milliC < 40500 && battery >= 0 && battery < 45000));
                CHECK(t.hotDeci == (hotC && hotC < uint32_t(most / 10) ? int32_t(hotC) * 10 : most));
                for (unsigned c = 0; c < 2; ++c)
                  for (unsigned s = kMap[c].cpuFirst; s <= kMap[c].cpuLast; ++s) {
                    const int32_t hot = sensorHot(kMap[c].sensors[s], t);
                    CHECK(hot <= most && sensorRelease(kMap[c].sensors[s], t) < hot);
                  }
                above95 += t.hotDeci > 950;
                ++runs;
              }
  CHECK(above95 == 11u * 4u * 2u * 2u);   // ten asked values above 95 C and "no value"; every skin, two batteries, full OPP or not
  std::printf("envelope: cool trip %u input sets, %u of them above 95 C\n", runs, above95);
}

int main()
{
  testCoolTripConditions();
  testCoolTripFreshness();
  testCoolTripRelease();
  testCoolTripIgnoresSkin();
  testCoolTripInvariants();
  testShape();
  testRisingAgainstComfort();
  testHysteresis();
  testSkinApproach();
  testExteriorSkin();
  testExteriorSensorFaults();
  testJunctionTrips();
  testCoolJunctionRecovery();
  testElevatedJunctionEnvelope();
  testStockDieTripRamp();
  testStockDieTripRampPerZone();
  testCoolRecoveryLimitCycle();
  testDiscoveryTickRecovery(0);
  testDiscoveryTickRecovery(1);
  testBatteryGuard();
  testModel();
  testGpuPowerState();
  testDarkIdle();
  if (failures) {
    std::printf("envelope_host: %d of %d checks FAILED\n", failures, checks);
    return 1;
  }
  std::printf("envelope_host: all %d checks passed\n", checks);
  return 0;
}
