// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// ProportionalJunction.h and Governor's proportional path: the stage table anchored on the step ladder's 95 C trip and its
// piano-cpufreq-hot shift, the curve on both Oryon OPP tables, the dynamics on elapsed time (instant clamp, 400 ms hold,
// 400 permille/s slew, 1 s cooling tau, 3 C deadband) at a 5 ms and a 100 ms poll, package coupling, a lost reading, the A/B
// switch, and a plant model of the SoC: an 8-core sustained load (~200 C/s junction self-heating, a lagging TSENS reading) under
// the step-wise ladder and the loop, and a single-thread burst under 95 C.
#include "Cluster.h"
#include "Schedutil.h"
#include <cstdio>
#include <initializer_list>

using namespace pianothermal;
using namespace pianothermal::junction;

static unsigned checks, failures;
#define CHECK(c) do { ++checks; if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

constexpr uint32_t kOpp[2][16] = {
    {384000, 556800, 748800, 960000, 1152000, 1363200, 1555200, 1785600, 1996800, 2227200, 2400000, 2745600,
     2918400, 3072000, 3321600, 3532800},
    {1017600, 1209600, 1401600, 1689600, 1958400, 2246400, 2438400, 2649600, 2841600, 3072000, 3283200,
     3513600, 3801600, 4089600, 4204800, 4320000},
};
constexpr uint32_t kClampKhz[2] = {748800, 1017600};
constexpr Stages kDefault = stagesFor(950, 1050);

static uint32_t mhzAt(unsigned c, uint32_t permille, bool clamped = false)
{
  return kOpp[c][ceilingLevel(kOpp[c], 16, permille, clamped, kClampKhz[c])] / 1000u;
}

// One fresh loop at temp t (settled: seeded there).
static uint32_t staticPermille(int32_t t, const Stages &st = kDefault)
{
  Loop l;
  l.update(t, st, 1000);
  return l.clamped() ? 0u : l.permille();
}

[[gnu::noinline]] static void testStages()
{
  // anchored on the step ladder's 95 C trip: nothing is cut under it
  CHECK(kAnchorDeci == 950);
  CHECK(kDefault.fairEnter == 950 && kDefault.fairRelease == 920);
  CHECK(kDefault.seriousEnter == 980 && kDefault.seriousRelease == 950);
  CHECK(kDefault.criticalEnter == 1010 && kDefault.criticalRelease == 980);
  CHECK(kDefault.clampEnter == 1045 && kDefault.clampRelease == 1015);
  CHECK(kDefault.clampEnter < 1050 && kDefault.clampEnter < kClampMaxDeci);
  // a hotter ceiling shifts by at most +1.5 C (104.5 + 1.5 = the 106 C the clamp entry never passes); the clamp never above
  // the zones' stock passive 105 C
  constexpr Stages hot105 = stagesFor(1050, 1050);
  CHECK(hot105.fairEnter == 965 && hot105.seriousEnter == 995 && hot105.criticalEnter == 1025);
  CHECK(hot105.clampEnter == 1050 && hot105.clampRelease == 1020);
  constexpr Stages hot105Wide = stagesFor(1050, 1180);
  CHECK(hot105Wide.clampEnter == 1060 && hot105Wide.clampRelease == 1030);
  CHECK(stagesFor(960, 1180).clampEnter == 1055 && stagesFor(960, 1180).fairEnter == 960);
  CHECK(stagesFor(965, 1180).clampEnter == 1060 && stagesFor(1000, 1180).clampEnter == 1060);   // the up shift ends at +1.5 C
  CHECK(stagesFor(960, 1050).clampEnter == 1050);
  // a cooler ceiling shifts down by at most 15 C
  CHECK(stagesFor(850, 1050).fairEnter == 850 && stagesFor(850, 1050).clampEnter == 945);
  CHECK(stagesFor(400, 1050).fairEnter == 800 && stagesFor(400, 1050).clampEnter == 895);
  // 0 = the stock trips: anchored on the lowest stock passive trip
  CHECK(stagesFor(0, 1050).clampEnter == 1050 && stagesFor(0, 1050).fairEnter == 965);
  CHECK(stagesFor(0, 0).clampEnter == 1060 && stagesFor(0, 0).fairEnter == 965);
  // the clusters' cpu-* zones: the lowest stock passive trip is 105 C on both (Tsens.h), so the clamp is never above it
  CHECK(clusterPassiveDeci(0) == 1050 && clusterPassiveDeci(1) == 1050 && clusterPassiveDeci(2) == 0);
  ClusterTrips trips;
  trips.hotDeci = 1050;
  CHECK(clusterJunctionStages(1, trips).clampEnter == 1050 && clusterJunctionStages(0, trips).fairEnter == 965);
  trips.hotDeci = 950;
  CHECK(clusterJunctionStages(0, trips).clampEnter == 1045 && clusterJunctionStages(1, trips).fairEnter == 950);
  // the poll tiers: the 5 ms poll from 85 C at hot 95 (unchanged: Fair enters at the trip itself); at hot 105 from 91.5 C, 5 C
  // before the loop's 96.5 C Fair entry
  CHECK(junctionPollTrips(trips, true).hotDeci == 950 && junctionPollTrips(trips, false).hotDeci == 950);
  trips.hotDeci = 1050;
  CHECK(junctionPollTrips(trips, true).hotDeci == 1015 && junctionPollTrips(trips, false).hotDeci == 1050);
  trips.hotDeci = 850;
  CHECK(junctionPollTrips(trips, true).hotDeci == 850);
  trips.hotDeci = 0;
  CHECK(junctionPollTrips(trips, true).hotDeci == 1015 && junctionPollTrips(trips, false).hotDeci == 0);
  for (int32_t hot = 400; hot <= 1050; hot += 5) {
    const Stages s = stagesFor(hot, 1050);
    CHECK(s.fairRelease < s.fairEnter && s.fairEnter < s.seriousEnter && s.seriousEnter < s.criticalEnter &&
          s.criticalEnter < s.clampEnter && s.clampEnter <= 1050 && s.clampRelease < s.clampEnter);
    CHECK(s.seriousRelease < s.seriousEnter && s.criticalRelease < s.criticalEnter);
  }
}

// Every piano-cpufreq-hot the boot argument takes (40..105 C) and 0, on both clusters' own tables: the clamp entry is never
// above the zones' lowest stock passive trip (nor 106 C where a domain has none), no stage ever begins at or above the next, and
// under the 95 C anchor Nominal ends exactly at the ladder's trip (down to the -15 C shift floor at 80 C).
[[gnu::noinline]] static void testShiftRange()
{
  const int32_t passive = clusterPassiveDeci(1);
  CHECK(passive == 1050 && clusterPassiveDeci(0) == passive);
  ClusterTrips trips;
  for (int32_t hot = 0; hot <= 1200; ++hot) {
    trips.hotDeci = hot;
    for (const unsigned d : {0u, 1u}) {
      const Stages s = clusterJunctionStages(d, trips);
      CHECK(s.clampEnter <= passive && s.clampEnter <= kClampMaxDeci && s.clampRelease < s.clampEnter);
      CHECK(s.fairRelease < s.fairEnter && s.fairEnter < s.seriousEnter && s.seriousRelease < s.seriousEnter &&
            s.seriousEnter < s.criticalEnter && s.criticalRelease < s.criticalEnter && s.criticalEnter < s.clampEnter);
    }
    for (const int32_t p : {0, 1050, 1180}) {
      const Stages s = stagesFor(hot, p);
      CHECK(s.clampEnter <= (p > 0 ? p : kClampMaxDeci) && s.clampEnter <= kClampMaxDeci);
      CHECK(s.fairRelease < s.fairEnter && s.fairEnter < s.seriousEnter && s.seriousEnter < s.criticalEnter &&
            s.criticalEnter < s.clampEnter);
    }
    if (hot >= 400 && hot <= 950) CHECK(stagesFor(hot, passive).fairEnter == (hot < 800 ? 800 : hot));
  }
}

[[gnu::noinline]] static void testCurve()
{
  // Nominal to the ladder's 95.0 C trip: a single-thread burst's 79..94.9 C is never cut
  CHECK(staticPermille(790) == 1000 && staticPermille(880) == 1000 && staticPermille(899) == 1000);
  CHECK(staticPermille(900) == 1000 && staticPermille(940) == 1000 && staticPermille(949) == 1000);
  CHECK(mhzAt(1, staticPermille(949)) == 4320 && mhzAt(0, staticPermille(949)) == 3532);
  // Fair 95 -> 98 C: 1000 -> 880 permille, Prime 4320 -> 3801.6 MHz; the cut begins at the trip itself (4320 MHz to 95.1 C)
  CHECK(staticPermille(950) == 1000 && staticPermille(965) == 940 && staticPermille(980) == 880);
  CHECK(mhzAt(1, 880) == 3801);
  CHECK(mhzAt(1, staticPermille(951)) == 4320 && mhzAt(1, staticPermille(952)) < 4320);
  // Serious 98 -> 101 C: 880 -> 710 permille, Prime 3801.6 -> 3072 MHz
  CHECK(staticPermille(995) == 795 && staticPermille(1010) == 710);
  CHECK(mhzAt(1, 710) == 3072 && mhzAt(1, 795) == 3283);
  // Critical 101 -> 104.5 C: 710 -> 450 permille, Prime 3072 -> 1958.4 MHz; the clamp from 104.5 C
  CHECK(staticPermille(1020) == 636 && staticPermille(1044) == 458);
  CHECK(mhzAt(1, 450) == 1958 && mhzAt(0, 450) == 1555);
  CHECK(staticPermille(1044) > 0 && staticPermille(1045) == 0 && mhzAt(1, 0, true) == 1017 && mhzAt(0, 0, true) == 748);
  // monotone: hotter never gives a higher ceiling
  uint32_t last = 1000;
  for (int32_t t = 700; t <= 1100; ++t) {
    const uint32_t p = staticPermille(t);
    CHECK(p <= last);
    last = p;
  }
  // the top OPP only at 1000 permille or within the 0.5 % tolerance; the slowest level for a zero ceiling
  CHECK(ceilingLevel(kOpp[1], 16, 1000, false, 0) == 15 && ceilingLevel(kOpp[1], 16, 995, false, 0) == 15);
  CHECK(ceilingLevel(kOpp[1], 16, 994, false, 0) == 14 && ceilingLevel(kOpp[1], 16, 0, false, 0) == 0);
  CHECK(ceilingLevel(kOpp[0], 16, 0, true, 0) == 0 && ceilingLevel(kOpp[0], 16, 0, true, kClampKhz[0]) == 2);
}

// Drive a loop at a constant reading from fromMs for durMs at pollMs; returns the time the ceiling first reached want (or -1).
static int64_t driveUntil(Loop &l, int32_t t, uint64_t fromMs, uint32_t durMs, uint32_t pollMs, uint32_t want)
{
  for (uint64_t ms = fromMs; ms <= fromMs + durMs; ms += pollMs) {
    l.update(t, kDefault, ms);
    if (l.permille() >= want) return int64_t(ms - fromMs);
  }
  return -1;
}

[[gnu::noinline]] static void testDynamics(uint32_t pollMs)
{
  static Loop l;
  l.reset();
  l.update(800, kDefault, 0);
  CHECK(l.stage() == Stage::nominal && l.permille() == 1000);
  // heating: any lower point applies in the same update, no slew (103 C: 2 C into Critical)
  l.update(1030, kDefault, pollMs);
  CHECK(l.stage() == Stage::critical && l.permille() == staticPermille(1030));
  const uint32_t clampedAt = l.permille();
  // 400 ms hold: a cooler reading (92 C, 3 C+ under the anchor) cannot lift the ceiling before it
  uint64_t ms = pollMs;
  bool rose = false;
  for (ms += pollMs; ms < pollMs + kReleaseHoldMs; ms += pollMs) {
    l.update(920, kDefault, ms);
    rose |= l.permille() > clampedAt;
  }
  CHECK(!rose);
  // after the hold: at most 400 permille/s (the poll's share per update, never a jump)
  uint32_t prev = l.permille();
  const uint64_t start = ms;
  for (; ms < start + 5000; ms += pollMs) {
    l.update(800, kDefault, ms);
    CHECK(l.permille() >= prev && l.permille() - prev <= (kUpSlewPermillePerS * pollMs + 999) / 1000);
    prev = l.permille();
  }
  CHECK(l.permille() == 1000 && l.stage() == Stage::nominal);
  // cooling: the control temperature decays with ~1 s tau whatever the poll (100 C -> 80 C: 80 + 20/e ~ 87.4 C after 1 s)
  l.reset();
  l.update(1000, kDefault, 0);
  for (ms = pollMs; ms <= 1000; ms += pollMs) l.update(800, kDefault, ms);
  CHECK(l.controlDeci() >= 869 && l.controlDeci() <= 879);
  // the 3 C deadband: in Serious, cooling 2 C from the peak keeps the ceiling, 3.5 C (on the control temperature) relaxes it
  l.reset();
  l.update(1000, kDefault, 0);
  const uint32_t at100 = l.permille();
  for (ms = pollMs; ms <= 3000; ms += pollMs) l.update(980, kDefault, ms);
  CHECK(l.permille() == at100 && l.stage() == Stage::serious);
  for (; ms <= 6000; ms += pollMs) l.update(965, kDefault, ms);
  CHECK(l.permille() > at100);
  // an escalation never raises the ceiling: after a lost reading (zero ceiling) a Serious reading keeps it at zero
  l.reset();
  l.update(800, kDefault, 0);
  l.force(pollMs);
  l.update(1000, kDefault, 2 * pollMs);
  CHECK(l.stage() == Stage::serious && l.permille() == 0);
  // one stage down only once the ceiling reached that stage's top: Serious -> Fair at >= 880, Critical -> Serious at >= 710
  // (from Critical's 101.0 C entry)
  l.reset();
  l.update(1010, kDefault, 0);
  Stage was = l.stage();
  unsigned downs = 0;
  for (ms = pollMs; ms <= 6000; ms += pollMs) {
    l.update(820, kDefault, ms);
    if (l.stage() < was) {
      ++downs;
      CHECK(l.permille() >= stageTopPermille(was));
    }
    was = l.stage();
  }
  CHECK(downs == 3 && l.stage() == Stage::nominal && l.permille() == 1000);
}

[[gnu::noinline]] static void testInvariance()
{
  // time from the clamp to the full ceiling, from Critical 103 C to a 80 C reading, at 5 / 10 / 100 ms polls: the same within
  // one 100 ms poll (hold 400 ms + the decay to the releases + the slew), never counted in polls
  int64_t at[3];
  const uint32_t polls[3] = {5, 10, 100};
  static Loop l;
  for (unsigned i = 0; i < 3; ++i) {
    l.reset();
    l.update(1030, kDefault, 0);
    at[i] = driveUntil(l, 800, polls[i], 20000, polls[i], 1000);
    CHECK(at[i] > 400);
  }
  std::printf("junction recovery 103 C -> 80 C reading: full ceiling after %lld / %lld / %lld ms at a 5 / 10 / 100 ms poll\n",
              (long long)at[0], (long long)at[1], (long long)at[2]);
  CHECK(at[0] - at[2] <= 100 && at[2] - at[0] <= 100 && at[0] - at[1] <= 10 && at[1] - at[0] <= 10);
}

[[gnu::noinline]] static void testCoupling()
{
  static Loop c0, c1;
  c0.reset();
  c1.reset();
  c0.update(1000, kDefault, 0);  // Serious
  c1.update(1010, kDefault, 0);  // Critical
  CHECK(c0.stage() == Stage::serious && c1.stage() == Stage::critical);
  CHECK(coupledPermille(c0, &c1, 0) == c1.permille() && coupledPermille(c1, &c0, 0) == c1.permille());
  // neither Critical: each its own
  c1.reset();
  c1.update(970, kDefault, 0);
  CHECK(coupledPermille(c0, &c1, 0) == c0.permille() && coupledPermille(c1, &c0, 0) == c1.permille());
  // a clamped peer shares Critical's floor, not its clamp
  c1.reset();
  c1.update(1050, kDefault, 0);
  CHECK(c1.clamped() && coupledPermille(c0, &c1, 0) == kCriticalPermille);
  // a stale or never-read peer does not couple
  CHECK(coupledPermille(c0, &c1, kPeerStaleMs + 1) == c0.permille());
  c1.reset();
  CHECK(coupledPermille(c0, &c1, 0) == c0.permille() && coupledPermille(c0, nullptr, 0) == c0.permille());
}

// a lost reading in Serious on the Perf table: the slowest level, held 400 ms, then the slew; never straight back
[[gnu::noinline]] static void testGovernorLost()
{
  static Governor perf;
  GovernorConfig gc;
  gc.stepMs = 5;
  gc.riseMs = 100;
  ThermalInput in{true, -100, -50, false};
  const ThermalInput lost{false, 0, 0, false};
  perf.init(CpuMode::govern, gc, kOpp[0], 16, 15, 15);
  perf.setJunctionStages(kDefault);
  perf.setJunctionClampKhz(kClampKhz[0]);
  perf.setProportionalJunction(true);
  in.hottestDeci = 990;   // 1 C into Serious
  perf.thermal(in, 0);
  const unsigned serious = perf.limit();
  CHECK(serious > 2 && serious < 15);
  perf.thermal(lost, 5);
  CHECK(perf.limit() == 0);
  for (uint64_t ms = 10; ms < 400; ms += 5) {
    perf.thermal(in, ms);
    CHECK(perf.limit() == 0);
  }
  // back at the slew to the stage's floor (710 permille: 2400 MHz), then above it only after 3 C of cooling (the deadband)
  for (uint64_t ms = 400; ms < 3000; ms += 5) perf.thermal(in, ms);
  CHECK(perf.khz(perf.limit()) == 2400000 && perf.limit() < serious);
  in.hottestDeci = 955;   // 3.5 C under the peak, 0.5 C above Serious's 95 C release
  for (uint64_t ms = 3000; ms < 6000; ms += 5) perf.thermal(in, ms);
  CHECK(perf.limit() >= serious && perf.junction().permille() == kFairPermille);   // Serious's top
  in.hottestDeci = 850;
  for (uint64_t ms = 6000; ms < 9000; ms += 5) perf.thermal(in, ms);
  CHECK(perf.limit() == 15 && perf.junction().stage() == Stage::nominal);
}

// Unlike Prime, the Perf clamp is two levels above the slowest OPP. A fault overrides that clamp through
// the hold and subsequent recovery, including when the first good reading is itself in the clamp.
[[gnu::noinline]] static void testClampFault(unsigned d, bool cut, bool alreadyClamped, uint32_t pollMs)
{
  static Governor g;
  GovernorConfig gc;
  g.init(CpuMode::govern, gc, kOpp[d], 16, 15, 15);
  g.setJunctionStages(kDefault);
  g.setJunctionClampKhz(kClampKhz[d]);
  g.setProportionalJunction(true);
  ThermalInput in{true, 80, 160, false};
  in.hottestDeci = alreadyClamped ? 1050 : 950;
  g.thermal(in, 0);
  if (alreadyClamped) CHECK(g.khz(g.limit()) == kClampKhz[d]);
  const ThermalInput fault{cut, 0, 0, cut};
  g.thermal(fault, 100);
  CHECK(g.limit() == 0);
  in.hottestDeci = 1050;
  g.thermal(in, 100 + pollMs);
  CHECK(g.junction().clamped() && g.limit() == 0);
  // A second fault restarts the hold. Cool below the clamp release before the hold ends.
  g.thermal(fault, 400);
  in.hottestDeci = 800;
  bool held = true, bounded = true;
  for (uint64_t ms = 400 + pollMs; ms <= 4000; ms += pollMs) {
    g.thermal(in, ms);
    const unsigned level = g.enforce(PowerSource::external, true);
    if (ms <= 400 + kReleaseHoldMs) held &= level == 0;
    else {
      const auto allowed = uint32_t((ms - 400 - kReleaseHoldMs) * kUpSlewPermillePerS / 1000);
      bounded &= level <= ceilingLevel(kOpp[d], 16, allowed, false, 0);
    }
  }
  CHECK(held);
  CHECK(bounded);
  CHECK(g.limit() == 15);
  in.hottestDeci = 1050;
  g.thermal(in, 4000 + pollMs);
  CHECK(g.khz(g.limit()) == kClampKhz[d]);  // ordinary clamp restored after recovery
}

// Production ordering: both domains' inputs are available before c0 and c1 requests are planned.
[[gnu::noinline]] static void testSameSampleCoupling(unsigned hot, int32_t t)
{
  static Governor g[2];
  GovernorConfig gc;
  ThermalInput in[2] = {{true, -100, -20, false, 850}, {true, -100, -20, false, 850}};
  const unsigned cool = 1 - hot;
  for (unsigned d = 0; d < 2; ++d) {
    g[d].init(CpuMode::govern, gc, kOpp[d], 16, 15, 15);
    g[d].setJunctionStages(kDefault);
    g[d].setJunctionClampKhz(kClampKhz[d]);
    g[d].setProportionalJunction(true);
  }
  const auto poll = [&](uint64_t ms) {
    Governor::thermalPair(g, in, {true, true}, ms);
  };
  in[hot] = {true, 59, 139, false, 1009};   // 0.1 C under Critical's entry: Serious, no coupling
  poll(0);
  CHECK(g[cool].limit() == 15);
  in[hot] = {true, t - 950, t - 870, false, t};
  poll(5);
  const uint32_t share = t >= kDefault.clampEnter ? kCriticalPermille : staticPermille(t);
  const unsigned cap = ceilingLevel(kOpp[cool], 16, share, false, 0);
  const unsigned ceiling = g[cool].ceiling(PowerSource::external);
  bool snapped = false;
  const unsigned target = schedutil::pollTarget(0, ceiling, true, 900, g[cool].limit() == 15, snapped);
  std::printf("junction c%u at %d dC: c%u ceiling %u kHz, expected %u kHz, saturated target %u kHz\n",
              hot, t, cool, g[cool].khz(ceiling), g[cool].khz(cap), g[cool].khz(target));
  CHECK(ceiling == cap && g[cool].junctionPermille() == share);
  CHECK(!snapped && target <= cap);
  CHECK(g[cool].enforce(PowerSource::external, true) == cap);
  poll(10);
  CHECK(g[cool].limit() == cap);
  in[cool].valid = false;
  in[hot].cut = true;
  Governor::thermalPair(g, in, {false, false}, 12);
  CHECK(g[cool].limit() == cap && g[hot].junction().lastMs() == 10);
  poll(15);
  CHECK(g[cool].limit() == 0 && g[hot].limit() == 0);
}

[[gnu::noinline]] static void testGovernor()
{
  static Governor g, peer;
  GovernorConfig gc;
  gc.stepMs = 5;
  gc.riseMs = 100;
  g.init(CpuMode::govern, gc, kOpp[1], 16, 13, 15);
  g.setJunctionClampKhz(kClampKhz[1]);
  g.setJunctionStages(kDefault);
  CHECK(!g.proportionalJunction());   // the ladder unless asked (PianoThermal.cpp asks by default)
  g.setProportionalJunction(true);
  ThermalInput in{true, -100, -50, false};
  in.hottestDeci = 850;
  g.thermal(in, 0);
  // Nominal: the top, so schedutil's saturated snap keeps its thermal headroom (limit + 1 >= count)
  CHECK(g.limit() == 15 && g.limit() + 1u >= g.count() && g.junctionPermille() == 1000);
  bool snapped = false;
  CHECK(schedutil::pollTarget(9, g.limit(), true, 900, g.limit() + 1u >= g.count(), snapped) == 15 && snapped);
  in.hottestDeci = 1010;   // Critical's entry: 710 permille
  g.thermal(in, 5);
  CHECK(g.khz(g.limit()) == 3072000 && g.limit() + 1u < g.count());
  // the ceiling composes under every other cap: the lower wins
  g.setRuntimeCaps(false, 0, 2438400);
  CHECK(g.khz(g.ceiling(PowerSource::external)) == 2438400);
  g.setRuntimeCaps(false, 0, 0);
  CHECK(g.khz(g.ceiling(PowerSource::external)) == 3072000);
  // the clamp OPP, then a lost reading takes the slowest level and climbs back at the slew rate only
  in.hottestDeci = 1050;
  g.thermal(in, 10);
  CHECK(g.khz(g.limit()) == 1017600);
  const ThermalInput lost{false, 0, 0, false};
  g.thermal(lost, 15);
  CHECK(g.limit() == 0 && g.junctionPermille() == 0);
  in.hottestDeci = 800;
  for (uint64_t ms = 20; ms < 400; ms += 5) g.thermal(in, ms);
  CHECK(g.limit() == 0);
  for (uint64_t ms = 400; ms < 1400; ms += 5) g.thermal(in, ms);
  CHECK(g.limit() > 0 && g.limit() < 15);
  for (uint64_t ms = 1400; ms < 4000; ms += 5) g.thermal(in, ms);
  CHECK(g.limit() == 15);
  in.hottestDeci = 800;
  // package coupling through the governors
  peer.init(CpuMode::govern, gc, kOpp[0], 16, 15, 15);
  peer.setJunctionClampKhz(kClampKhz[0]);
  peer.setJunctionStages(kDefault);
  peer.setProportionalJunction(true);
  ThermalInput hot = in;
  hot.hottestDeci = 1020;   // Critical: the lower ceiling on both
  g.thermal(hot, 5000, &peer.junction());
  in.hottestDeci = 965;     // Fair on the Perf cluster
  peer.thermal(in, 5000, &g.junction());
  CHECK(peer.junctionPermille() == g.junctionPermille() && peer.junctionPermille() < peer.junction().permille());
  // the peer leaves Critical: the coupled cap comes back at the slew rate, not in one step
  const uint32_t coupledAt = peer.junctionPermille();
  hot.hottestDeci = 800;
  uint32_t widest = 0;   // the peer's own ceiling over the coupled one once g left Critical: what one step would have jumped
  for (uint64_t ms = 5005; ms <= 9000; ms += 5) {
    g.thermal(hot, ms, &peer.junction());
    const uint32_t before = peer.junctionPermille();
    peer.thermal(in, ms, &g.junction());
    CHECK(peer.junctionPermille() <= before + 2u);
    if (g.junction().stage() != Stage::critical && peer.junction().permille() - peer.junctionPermille() > widest)
      widest = peer.junction().permille() - peer.junctionPermille();
  }
  CHECK(widest >= 50);
  CHECK(g.junction().stage() != Stage::critical && peer.junctionPermille() == peer.junction().permille() &&
        peer.junctionPermille() > coupledAt);
  // A/B: back to the ladder, from where the loop left the limit; a trip steps it one level
  const unsigned before = g.limit();
  g.setProportionalJunction(false);
  ThermalInput over{true, 5, 50, false};
  g.thermal(over, 6000);
  CHECK(g.limit() + 1u == before);
}

// The 2026-12-14 Step 3.6.30 pad2 check as a profile: a single-thread burst (one Prime core busy, the Perf cluster nearly
// idle) whose hottest cpu-1-* reading sits at 90..94.9 C, as the trace did (c1_jn_ctl_dC 903..946 while the zone stayed under
// the ladder's 95 C trip: 3513..3801 MHz, 1672 -> 1582 Geekbench). The loop's Nominal band ends at that trip, so nothing is cut:
// 1000 permille and the top OPP at every poll, on either poll tier; the trip itself still gives the top OPP.
[[gnu::noinline]] static void testSingleThreadUnderTrip(uint32_t pollMs)
{
  static Governor g[2];
  // the trace's control temperatures (deci-C), cold start to the band
  static const int32_t trace[] = {579, 787, 849, 865, 876, 903, 913, 915, 937, 942, 939, 907, 908, 912, 918, 923, 925, 926,
                                  928, 930, 934, 938, 939, 941, 946};
  GovernorConfig gc;
  gc.stepMs = 5;
  gc.riseMs = 100;
  for (unsigned d = 0; d < 2; ++d) {
    g[d].init(CpuMode::govern, gc, kOpp[d], 16, 15, 15);
    g[d].setJunctionClampKhz(kClampKhz[d]);
    g[d].setJunctionStages(kDefault);
    g[d].setProportionalJunction(true);
  }
  ThermalInput in[2];
  uint64_t ms = 0;
  const auto poll = [&](int32_t t) {
    in[1] = {true, t - 950, t - 870, false, t};
    in[0] = {true, -100, -50, false, 620};
    Governor::thermalPair(g, in, {true, true}, ms);
    ms += pollMs;
  };
  const auto uncut = [&]() {
    const junction::Loop &l = g[1].junction();
    CHECK(l.stage() == Stage::nominal && l.permille() == kFullPermille && !l.clamped() && l.controlDeci() >= 900);
    CHECK(g[1].limit() == 15 && g[1].khz(g[1].limit()) == 4320000 && g[0].limit() == 15);
  };
  for (const int32_t t : trace) {
    poll(t);
    if (t >= 900) uncut();
  }
  for (int32_t t = 900; t < kDefault.fairEnter; ++t) {   // the whole band, a deci at a time
    poll(t);
    uncut();
  }
  poll(kDefault.fairEnter);
  CHECK(g[1].junction().permille() == kFullPermille && g[1].limit() == 15 && g[1].khz(g[1].limit()) == 4320000);
  poll(kDefault.fairEnter + 2);   // the cut begins just above the trip, where the ladder's would
  CHECK(g[1].junction().stage() == Stage::fair && g[1].limit() < 15 && g[0].limit() == 15);
}

// ------------------------------------------------------------------------------------------- the plant
// A lumped model of the SoC under load: a shared package node (tau 4 s, 4 C/W to the board at 35 C) under each cluster's
// junction node (tau 250 ms, 6 C/W for the Prime pair, 4.2 for the six Perf cores), read by a TSENS hotspot lagging 300 ms.
// Power per cluster ~ f^3 (9 W at the top with every core busy, + 0.5 W). An 8-core sustained load at the top heats the Prime
// junction at ~200 C/s; a single Prime thread draws 3.7 W. Calibrated to the passive pad: the step-wise ladder at 95 / 87 C
// walks to the 1.4..1.7 GHz levels and holds there, as its residency showed.
struct Plant {
  double tp, tj[2], ts[2];
};
constexpr double kBoardC = 35.0, kPackageCPerW = 4.0, kPackageTauS = 4.0, kJunctionTauS = 0.25, kSensorTauS = 0.3;
constexpr double kJunctionCPerW[2] = {4.2, 6.0};
struct SimResult {
  uint32_t meanMhz[2], minMhz[2];
  double peak;
  uint32_t lowMs;   // ms of the sustained load with Prime at or under 1689.6 MHz
  uint32_t floorTransitions;
};
static uint32_t simClampPolls;   // polls of the last simulate() with either domain's loop in the clamp (not in SimResult: its
                                 // by-value returns sit at the 384-byte frame limit)
enum class Load : uint8_t { idle, single, all };

static double clusterWatts(unsigned c, uint32_t khz, Load load)
{
  const double v = double(khz) / double(kOpp[c][15]), cube = v * v * v;
  if (load == Load::all) return 9.0 * cube + 0.5;
  if (load == Load::single) return c ? 3.4 * cube + 0.3 : 0.3;
  return 0.2;
}

[[gnu::noinline]] static SimResult simulate(bool proportional, uint32_t pollMs, Load sustained, double startC, uint32_t seconds)
{
  static Governor g[2];
  static Plant p;
  GovernorConfig gc;
  gc.stepMs = 5;
  gc.riseMs = 100;   // the full table's rule
  for (unsigned c = 0; c < 2; ++c) {
    g[c].init(CpuMode::govern, gc, kOpp[c], 16, 15, 15);
    g[c].setJunctionClampKhz(kClampKhz[c]);
    g[c].setJunctionStages(kDefault);
    g[c].setProportionalJunction(proportional);
  }
  p = {startC, {startC, startC}, {startC, startC}};
  uint64_t sum[2] = {0, 0};
  uint32_t n = 0;
  SimResult r{{0, 0}, {4320, 4320}, 0.0, 0, 0};
  simClampPolls = 0;
  unsigned level[2] = {15, 15};
  for (uint32_t ms = 0; ms < seconds * 1000u; ++ms) {
    // the sustained load runs 8 s of every 10 (subtests and their gaps)
    const Load load = sustained == Load::all && ms % 10000 >= 8000 ? Load::idle : sustained;
    if (ms % pollMs == 0) {
      ThermalInput in[2];
      for (unsigned c = 0; c < 2; ++c) {
        const int32_t t = int32_t(p.ts[c] * 10.0);
        in[c] = {true, t - 950, t - 870, false, t};
      }
      Governor::thermalPair(g, in, {true, true}, ms);
      for (unsigned c = 0; c < 2; ++c) {
        if (g[c].limit() <= 3 && level[c] > 3 && c) ++r.floorTransitions;
        level[c] = g[c].limit();
        simClampPolls += g[c].junction().clamped() ? 1u : 0u;
      }
    }
    const double w0 = clusterWatts(0, kOpp[0][level[0]], load), w1 = clusterWatts(1, kOpp[1][level[1]], load);
    p.tp += 0.001 * (kBoardC + kPackageCPerW * (w0 + w1) - p.tp) / kPackageTauS;
    p.tj[0] += 0.001 * (p.tp + kJunctionCPerW[0] * w0 - p.tj[0]) / kJunctionTauS;
    p.tj[1] += 0.001 * (p.tp + kJunctionCPerW[1] * w1 - p.tj[1]) / kJunctionTauS;
    for (unsigned c = 0; c < 2; ++c) p.ts[c] += 0.001 * (p.tj[c] - p.ts[c]) / kSensorTauS;
    if (p.ts[1] > r.peak) r.peak = p.ts[1];
    if (p.ts[0] > r.peak) r.peak = p.ts[0];
    if (load == Load::idle || ms < 10000) continue;   // the first subtest is the cold-start transient
    for (unsigned c = 0; c < 2; ++c) {
      const uint32_t mhz = kOpp[c][level[c]] / 1000u;
      sum[c] += mhz;
      if (mhz < r.minMhz[c]) r.minMhz[c] = mhz;
    }
    if (level[1] <= 3) ++r.lowMs;
    ++n;
  }
  for (unsigned c = 0; c < 2; ++c) r.meanMhz[c] = n ? uint32_t(sum[c] / n) : 0;
  return r;
}

[[gnu::noinline]] static void testPlant()
{
  // the model's Prime junction under the 8-core load at the top heats at ~200 C/s from the package temperature
  const double slope = kJunctionCPerW[1] * clusterWatts(1, kOpp[1][15], Load::all) / kJunctionTauS;
  CHECK(slope >= 180.0 && slope <= 240.0);
  // the 8-core sustained load, 5 ms fast poll: the ladder plunges to 1689.6 MHz and below and dwells there; the loop converges
  // around 3300 MHz with no 4320 -> 1689.6 walk. Its first cut is the ladder's own 95 C trip, so the reading overshoots further
  // than it did under a 90 C Fair entry (101.3 C), but the all-core ramp still turns under the 104.5 C clamp entry
  static uint32_t clampPolls[3];   // static: this frame sits near the 384-byte limit as well
  const SimResult ladder = simulate(false, 5, Load::all, 72.0, 60);
  const SimResult loop = simulate(true, 5, Load::all, 72.0, 60);
  clampPolls[0] = simClampPolls;
  std::printf("junction plant, 8 cores, 5 ms: ladder Prime mean %u min %u MHz, %u ms at <= 1689.6 MHz, peak %.1f C; "
              "loop Prime mean %u min %u MHz, Perf mean %u MHz, peak %.1f C\n",
              ladder.meanMhz[1], ladder.minMhz[1], ladder.lowMs, ladder.peak, loop.meanMhz[1], loop.minMhz[1], loop.meanMhz[0],
              loop.peak);
  CHECK(ladder.minMhz[1] <= 1689 && ladder.lowMs >= 2000 && ladder.floorTransitions >= 3);
  CHECK(ladder.peak * 10.0 > kDefault.clampEnter);
  CHECK(loop.minMhz[1] >= 2649 && loop.lowMs == 0 && loop.floorTransitions == 0 && clampPolls[0] == 0);
  CHECK(loop.meanMhz[1] >= 3072 && loop.meanMhz[1] <= 3513);
  CHECK(loop.meanMhz[1] >= ladder.meanMhz[1] + 300 && loop.meanMhz[0] >= ladder.meanMhz[0]);
  CHECK(loop.peak * 10.0 < kDefault.clampEnter);   // the all-core ramp settles under the clamp entry: never the clamp OPP
  // the same loop at a 10 / 100 ms poll: the same convergence (time constants on elapsed ms, not poll counts). A 100 ms poll
  // samples the cold-start transient too sparsely to turn it before the clamp entry (103.7 C against 102.5 C under the former
  // table as well); near a trip the 5 ms tier polls, so only the 5 / 10 ms tiers are held to the clamp
  const SimResult loop10 = simulate(true, 10, Load::all, 72.0, 60);
  clampPolls[1] = simClampPolls;
  const SimResult loop100 = simulate(true, 100, Load::all, 72.0, 60);
  clampPolls[2] = simClampPolls;
  std::printf("junction plant, 8 cores: loop Prime mean %u MHz at 10 ms, %u MHz at 100 ms (peak %.1f / %.1f C, %u / %u clamp polls)\n",
              loop10.meanMhz[1], loop100.meanMhz[1], loop10.peak, loop100.peak, clampPolls[1], clampPolls[2]);
  CHECK(loop10.meanMhz[1] + 40 >= loop.meanMhz[1] && loop.meanMhz[1] + 40 >= loop10.meanMhz[1] &&
        loop10.peak * 10.0 < kDefault.clampEnter && clampPolls[1] == 0);
  CHECK(loop100.meanMhz[1] * 100 >= loop.meanMhz[1] * 95 && loop.meanMhz[1] * 100 >= loop100.meanMhz[1] * 95);
  CHECK(loop100.lowMs == 0 && loop100.minMhz[1] > 1689);
  // a single Prime thread from a warm desktop peaks in the 80s: full 4320 MHz throughout, at either poll, under either controller
  for (const uint32_t poll : {5u, 100u}) {
    const SimResult one = simulate(true, poll, Load::single, 62.0, 30), oneLadder = simulate(false, poll, Load::single, 62.0, 30);
    CHECK(one.peak < 90.0 && one.minMhz[1] == 4320 && one.meanMhz[1] == 4320 && oneLadder.minMhz[1] == 4320);
  }
  const SimResult warm = simulate(true, 5, Load::single, 62.0, 30);
  std::printf("junction plant, one Prime thread: peak %.1f C, Prime %u MHz\n", warm.peak, warm.minMhz[1]);
  CHECK(warm.peak > 79.0);
}

int main()
{
  testStages();
  testShiftRange();
  testCurve();
  testDynamics(5);
  testDynamics(10);
  testDynamics(100);
  testInvariance();
  testCoupling();
  testGovernor();
  testGovernorLost();
  for (unsigned d : {0u, 1u})
    for (bool cut : {false, true})
      for (bool already : {false, true})
        for (uint32_t poll : {5u, 100u}) testClampFault(d, cut, already, poll);
  for (unsigned hot : {0u, 1u})
    for (int32_t t : {1010, 1025, 1050}) testSameSampleCoupling(hot, t);
  for (const uint32_t poll : {5u, 100u}) testSingleThreadUnderTrip(poll);
  testPlant();
  std::printf("junction_host: %u checks, %u failures\n", checks, failures);
  return failures ? 1 : 0;
}
