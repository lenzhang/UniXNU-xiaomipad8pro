// SPDX-License-Identifier: GPL-2.0-or-later
#include "Envelope.h"
#include "Governor.h"
#include "../../PianoPower/CpuIcc.h"
#include "../../include/PianoDarkIdle.h"
#include <cstdio>
#include <initializer_list>

using namespace pianothermal;
using namespace pianothermal::perf;

static unsigned checks, failures;
#define CHECK(c) do { ++checks; if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

constexpr uint32_t kOpp[2][16] = {
    {384000, 556800, 748800, 960000, 1152000, 1363200, 1555200, 1785600, 1996800, 2227200, 2400000, 2745600,
     2918400, 3072000, 3321600, 3532800},
    {1017600, 1209600, 1401600, 1689600, 1958400, 2246400, 2438400, 2649600, 2841600, 3072000, 3283200,
     3513600, 3801600, 4089600, 4204800, 4320000},
};

[[gnu::noinline]] static void testHispeed()
{
  CHECK(validHispeedMhz(0, kOpp[0][0], kOpp[0][15]));
  CHECK(validHispeedMhz(0, kOpp[1][0], kOpp[1][15]));
  CHECK(!validHispeedMhz(-1, kOpp[0][0], kOpp[0][15]));
  CHECK(!validHispeedMhz(383, kOpp[0][0], kOpp[0][15]));
  CHECK(validHispeedMhz(384, kOpp[0][0], kOpp[0][15]));
  CHECK(validHispeedMhz(3532, kOpp[0][0], kOpp[0][15]));
  CHECK(!validHispeedMhz(3533, kOpp[0][0], kOpp[0][15]));
  CHECK(!validHispeedMhz(1016, kOpp[1][0], kOpp[1][15]));
  CHECK(validHispeedMhz(1017, kOpp[1][0], kOpp[1][15]));
  CHECK(validHispeedMhz(4320, kOpp[1][0], kOpp[1][15]));
  CHECK(!validHispeedMhz(4321, kOpp[1][0], kOpp[1][15]));
  CHECK(hispeedKhz(0, 1500, true, kOpp[0][15]) == 3532800);
  CHECK(hispeedKhz(0, 1500, false, kOpp[0][15]) == 1500000);
  CHECK(hispeedKhz(0, 1400, false, kOpp[0][15]) == 1400000);   // explicit boot override
  CHECK(hispeedKhz(0, 4320, false, kOpp[1][13]) == 4320000);
  CHECK(hispeedKhz(1500, 1500, true, kOpp[0][15]) == 1500000); // root override in High Power
  CHECK(hispeedKhz(3072, 4320, false, kOpp[1][13]) == 3072000);
  static Governor g;
  constexpr auto power = PowerSource::external;
  g.init(CpuMode::govern, {}, kOpp[0], 16, 15, 0);
  g.setHispeedKhz(hispeedKhz(1500, 1500, true, kOpp[0][15]));
  CHECK(g.khz(g.tick({900, power})) == 1555200);
  g.setHispeedKhz(hispeedKhz(0, 1500, true, kOpp[0][15]));
  CHECK(g.khz(g.tick({900, power})) == 3532800);
  g.setRuntimeCaps(true, 2400000, 0);
  CHECK(g.khz(g.tick({900, power})) == 2400000);
}

[[gnu::noinline]] static void testSingleWorker(unsigned cluster, bool walt)
{
  constexpr uint64_t ms = 1000000ull;
  constexpr auto power = PowerSource::external;
  const unsigned coreCount = cluster ? 2 : 6;
  const uint32_t top = kOpp[cluster][15];
  static Governor g;
  static CoreLoad loads[6];
  static WaltCore work[6];
  GovernorConfig config;
  config.hispeedKhz = cluster ? hispeedKhz(0, 4320, false, top) : hispeedKhz(0, 1500, true, top);
  g.init(CpuMode::govern, config, kOpp[cluster], 16, cluster ? 13 : 14, 0);
  g.setRuntimeCaps(false, 0, top, true);
  ActivityCadence cadence;
  for (unsigned cpu = 0; cpu < coreCount; ++cpu) {
    loads[cpu].fail();
    work[cpu].reset();
    CHECK(loads[cpu].read(0, 0, 0, false) == -1);
  }
  int firstTopMs = -1, firstIdleMs = -1;
  const bool responsive = responsiveCpuLoad(Profile::performance, false);
  const uint32_t activeMs = pianodark::cpuTickMs(5, true, !responsive);
  uint32_t period = cadence.period(0, activeMs, 0, 0, 0, 0, responsive);
  CHECK(period == 20);
  for (uint64_t now = period; now <= 450; now += period) {
    int32_t busiest = -1;
    int32_t busy[6];
    for (unsigned cpu = 0; cpu < coreCount; ++cpu) {
      // Only the last core runs, starting from rest. The scheduler supplies 10 ms counters.
      const uint64_t active = cpu == coreCount - 1 ? (now > 200 ? 200 : now) / 10 * 10 * ms : 0;
      busy[cpu] = loads[cpu].read(now * ms, active, 0, false);
      if (busy[cpu] > busiest) busiest = busy[cpu];
    }
    cadence.observe(now * ms, busiest, 0);
    if (busiest >= 0) {
      uint32_t demand = 0;
      for (unsigned cpu = 0; cpu < coreCount; ++cpu) {
        if (busy[cpu] < 0) continue;
        const uint32_t sample = work[cpu].push(workKhz(uint32_t(busy[cpu]), g.khz(g.level())), busiest == 0);
        if (sample > demand) demand = sample;
      }
      const unsigned level = g.tick({uint32_t(busiest), power, walt ? demand : 0u, period * ms, 100 * ms});
      if (busiest == 1000 && now <= 200) CHECK(g.khz(level) == top);
      if (g.khz(level) == top && firstTopMs < 0) firstTopMs = int(now);
      if (now > 200 && !level && firstIdleMs < 0) firstIdleMs = int(now);
      if (busiest == 0) CHECK(demand == 0);
    }
    period = cadence.period(now * ms, activeMs, 0, 0, 0, 0, responsive);
  }
  CHECK(firstTopMs == 30);
  CHECK(firstIdleMs >= 300 && firstIdleMs <= 350);
  CHECK(g.khz(g.level()) == (cluster ? 1017600u : 384000u));
}

[[gnu::noinline]] static void testLease()
{
  PerfMaxLease lease;
  constexpr ThermalInput cool{true, -100, -50, false};
  CHECK(!lease.active(0));
  CHECK(!lease.set(1, 0));
  lease.permit(PerfMaxLease::awake, true);
  CHECK(!lease.set(1, 0));
  // Display and skin policy are outside the admission path.
  lease.updateGuard(true, false, false, cool, cool);
  CHECK(lease.set(2, 100));
  CHECK(lease.active(2099));
  CHECK(!lease.active(2100));
  CHECK(lease.set(9000, 2100));
  CHECK(lease.active(1802099));
  CHECK(!lease.active(1802100));
  CHECK(lease.set(1, 1802100));
  CHECK(lease.active(3602099));
  CHECK(!lease.active(3602100));
  for (unsigned fault = 0; fault < 7; ++fault) {
    CHECK(lease.set(10, 3602100));
    if (fault == 0) lease.permit(PerfMaxLease::awake, false);
    auto first = cool, second = cool;
    if (fault == 4) first.cut = true;
    if (fault == 5) second.cut = true;
    if (fault == 6) second.valid = false;
    lease.updateGuard(fault != 1, fault == 2, fault == 3, first, second);
    CHECK(!lease.active(3602101) && !lease.set(1, 3602101));
    lease.permit(PerfMaxLease::awake, true);
    lease.updateGuard(true, false, false, cool, cool);
    CHECK(!lease.active(3602102));  // Wake or a valid thermal sample requires a new write.
  }
  CHECK(lease.set(1, 3602103) && lease.set(0, 3602104) && !lease.active(3602104));
}

[[gnu::noinline]] static void testDarkCadence()
{
  constexpr uint64_t ms = 1000000;
  for (bool perfMax : {false, true}) {
    const Profile profile = perfMax ? Profile::balanced : Profile::performance;
    const bool responsive = responsiveCpuLoad(profile, perfMax);
    CHECK(responsive);
    ActivityCadence cadence;
    const uint32_t tick = pianodark::cpuTickMs(5, true, !responsive);
    CHECK(cadence.period(0, tick, 0, 0, 0, 0, responsive) == 20);
    cadence.observe(20 * ms, 0, 1000);
    CHECK(cadence.period(20 * ms, tick, 0, 0, 0, 0, responsive) == 5);
    CHECK(cadence.period(220 * ms, tick, 0, 0, 0, 0, responsive) == 20);
    for (uint32_t loadMs : {4u, 5u, 20u}) {
      CHECK(governorSensorPeriodMs(Poll::base, loadMs, 250, 5, 100) == 100);
      CHECK(governorSensorPeriodMs(Poll::clock, loadMs, 250, 5, 100) == 100);
      CHECK(governorSensorPeriodMs(Poll::warm, loadMs, 250, 5, 100) == 100);
      CHECK(governorSensorPeriodMs(Poll::fast, loadMs, 250, 5, 100) == 5);
    }
  }
  const bool responsive = responsiveCpuLoad(Profile::balanced, false);
  CHECK(!responsive && pianodark::cpuTickMs(5, true, !responsive) == 250);
}

[[gnu::noinline]] static void testCeilings(unsigned cluster)
{
  constexpr auto power = PowerSource::external;
  GovernorConfig config;
  config.stepMs = 5;
  config.riseMs = 100;
  config.batteryKhz = capKhz(cluster ? 1958 : 1785);
  static Governor g;
  const unsigned sustained = cluster ? 13 : 15;
  g.init(CpuMode::govern, config, kOpp[cluster], 16, sustained, 0);
  const uint32_t top = kOpp[cluster][15];
  g.setRuntimeCaps(false, 0, top, true);
  CHECK(g.khz(g.enforce(power, true)) == top);
  CHECK(g.khz(g.enforce(PowerSource::battery, true)) == kOpp[cluster][cluster ? 4 : 7]);
  CHECK(!g.thermal({true, -1, 79, false, 949}, 95));  // just below the 95 C trip
  CHECK(g.thermal({true, 0, 80, false, 950}, 100));
  CHECK(g.enforce(power, true) == 14);
  for (uint64_t ms = 105; ms < 150; ms += 5) CHECK(!g.thermal({true, 0, 80, false, 950}, ms));  // stable at trip holds
  CHECK(g.thermal({true, 1, 81, false, 951}, 150));                                             // rising over trip steps down
  CHECK(g.enforce(power, true) == 13);
  CHECK(g.thermal({true, -40, 40, false, 910}, 200) && g.ladderTripped());                      // 91 C falling in band: +1, stays tripped (87 C release)
  CHECK(!g.thermal({true, -40, 40, false, 910}, 300) && g.ladderTripped());                     // stable in band holds
  CHECK(g.enforce(power, true) == 14);
  CHECK(!g.thermal({true, -40, -10, false, 910}, 305) && g.ladderTripped());                    // stable under 92 C release holds (row 9)
  CHECK(g.thermal({true, -41, -11, false, 909}, 310) && !g.ladderTripped() && g.enforce(power, true) == 15);  // falling under 92 C clears
  CHECK(g.thermal({false, 0, 0, false}, 510) && g.enforce(power, true) == 0);
}

[[gnu::noinline]] static void testSkinAndBattery(unsigned cluster)
{
  constexpr auto power = PowerSource::external;
  static Governor g;
  g.init(CpuMode::govern, {}, kOpp[cluster], 16, cluster ? 13 : 15, 0);
  const uint32_t top = kOpp[cluster][15];
  EnvelopeCap cap;
  for (unsigned rung = 0; rung < kEnvelopeSteps; ++rung) {
    const Step &step = envelopeTable(cluster)[rung];
    g.setRuntimeCaps(false, 0, top, true);
    g.clampPerfKhz(cap.update(cluster, true, step.trigMilli));
    CHECK(g.khz(g.enforce(power, true)) == step.khz);
    g.setHispeedKhz(top);
    CHECK(g.khz(g.tick({1000, power})) == step.khz);
  }
  BatteryGuard pack;
  auto heat = pack.update(true, 45000);
  CHECK(heat == BatteryHeat::warm);
  CHECK(batteryDemoted(PowerState::acStrong, heat) == PowerState::acWeak);
  CHECK(!coolJunctionRecovery(true, {true, 39000, kSkinMask}, heat));
  heat = pack.update(true, 48000);
  CHECK(heat == BatteryHeat::hot);
  g.setRuntimeCaps(false, 0, top, true);
  g.clampPerfKhz(capKhz(batteryCapMhz(cluster, heat, 1958, 1555, 1958, 1785)));
  CHECK(g.khz(g.enforce(power, true)) == kOpp[cluster][cluster ? 4 : 6]);
  CHECK(g.khz(g.tick({1000, power})) == kOpp[cluster][cluster ? 4 : 6]);
  heat = pack.update(true, 55000);
  g.clampPerfKhz(capKhz(batteryCapMhz(cluster, heat, 1958, 1555, 1958, 1785)));
  CHECK(g.enforce(power, true) == 0);
  CHECK(g.tick({1000, power}) == 0);
}

[[gnu::noinline]] static void testBriefJunctionExcursion(bool bridge)
{
  constexpr auto power = PowerSource::external;
  GovernorConfig config;
  config.stepMs = 10;
  config.riseMs = 100;
  static Governor g;
  g.init(CpuMode::govern, config, kOpp[1], 16, 13, 15);
  g.setRuntimeCaps(false, 0, 4320000, true);
  g.setBridgeReleaseBand(bridge);
  const auto read = [&](int32_t deci, uint64_t now, bool valid = true, bool cut = false) {
    return g.thermal({valid, deci - 950, deci - 920, cut, deci}, now);
  };
  CHECK(!read(949, 90) && g.enforce(power, true) == 15);
  CHECK(read(950, 100) && g.enforce(power, true) == 14 && g.ladderTripped());
  CHECK(read(915, 110) && g.enforce(power, true) == 15 && !g.ladderTripped());  // falling under 92 C release clears at once
  CHECK(!read(915, 170));
  CHECK(!read(940, 180));
  CHECK(!read(915, 190));
  CHECK(!read(915, 220));
  CHECK(!read(915, 230) && g.enforce(power, true) == 15);

  CHECK(read(955, 300) && g.enforce(power, true) == 14 && g.ladderTripped());
  CHECK(read(915, 310) && g.enforce(power, true) == 15 && !g.ladderTripped());
  CHECK(!read(915, 390));
  CHECK(!read(940, 400));
  CHECK(!read(940, 430));
  CHECK(!read(915, 440));
  CHECK(!read(915, 530));
  CHECK(read(950, 540) && g.enforce(power, true) == 14 && g.ladderTripped());
  CHECK(read(920, 550, false) && g.enforce(power, true) == 0 && g.ladderTripped());
  CHECK(!read(910, 560) && g.enforce(power, true) == 0);                       // first valid after invalid: unknown trend holds
  CHECK(!read(1200, 565, true, true) && g.enforce(power, true) == 0);          // critical cut holds at 0
  CHECK(read(910, 665) && g.enforce(power, true) == 15 && !g.ladderTripped()); // valid falling under 92 C clears to top
}

static void testBus()
{
  cpuicc::Demand demand;
  CHECK(demand.update(100, true, true, -1, 0, false, true) == 19046400);
  CHECK(demand.update(105, true, true, 0, 0, false, true) == 19046400);
  CHECK(demand.update(110, true, false, -1, 0, false) == 0);
  CHECK(demand.update(115, true, false, -1, 0, false, true) == 19046400);
  EnvelopeCap skin;
  skin.update(0, true, 45000);
  CHECK(skin.atCeiling() && demand.update(116, true, false, -1, 0, false, !skin.atCeiling()) == 0);
  const bool hotAllowed = cpuicc::voteAllowed(false, false, true, true, true, false, false, true, true);
  CHECK(!hotAllowed && demand.update(120, hotAllowed, false, -1, 0, false, true) == 0);
  const bool faultAllowed = cpuicc::voteAllowed(false, false, false, true, false, false, false, true, true);
  CHECK(!faultAllowed && demand.update(125, faultAllowed, false, -1, 0, false, true) == 0);
  const bool unresolved = cpuicc::voteAllowed(false, true, false, true, true, false, false, true, true);
  CHECK(!unresolved && demand.update(130, unresolved, false, -1, 0, false, true) == 0);
}

static void testMaxStats()
{
  PerfMaxStats stats;
  stats.tick(0, false, true, false, false);
  stats.tick(100, true, true, false, false);
  // Firmware reported a lower level. No new request was accepted.
  stats.tick(10100, true, true, false, false);
  stats.tick(10111, true, false, true, false);
  stats.tick(10116, true, false, true, true);
  stats.tick(10124, false, false, false, false);
  stats.tick(10124, false, false, false, false);
  CHECK(stats.elapsedMs() == 10024 && stats.topMs() == 10011);
  CHECK(stats.limitedMs() == 13 && stats.lightMs() == 8);
  stats.tick(20200, true, true, false, false);
  stats.rebase();
  stats.tick(99999, false, true, false, false);
  CHECK(stats.elapsedMs() == 10024 && stats.topMs() == 10011);
  stats.tick(100000, true, true, false, false);
  stats.tick(90, true, false, false, true);
  stats.tick(110, false, false, false, false);
  CHECK(stats.elapsedMs() == 10044 && stats.topMs() == 10011);
  CHECK(stats.limitedMs() == 13 && stats.lightMs() == 28);
}

[[gnu::noinline]] static void testMaxOptions()
{
  constexpr auto power = PowerSource::external;
  constexpr uint64_t ms = 1000000ull;
  const auto dark = pianodark::cpuFwCheckMs(1000, true);
  CHECK(dark == 10000);
  for (unsigned bits : {0u, 1u, 2u, 3u, 7u}) {
    PerfMaxOptions options{bits};
    CHECK(options.checkMs(false, dark) == dark);
    CHECK(options.checkMs(true, dark) == ((bits & 2) ? 250u : dark));
    CHECK(options.checkMs(true, 100) == 100);
    CHECK(!options.pin(0, false, true, 1000, 6000, true));
    CHECK(!options.pin(1, false, false, -1, 0, true));
    CHECK(options.pin(1, true, true, 0, 0, false));
    CHECK(options.pin(0, true, true, -1, 0, false));
    CHECK(options.pin(0, true, true, 250, 500, false));
    CHECK(options.pin(0, true, true, 500, 500, false));
    CHECK(options.pin(0, true, true, 250, 499, true) == !(bits & 1));
    CHECK(options.pin(0, true, false, -1, 0, false) == !(bits & 1));
    CHECK(options.pin(0, true, false, -1, 0, true));

    static Governor g;
    g.init(CpuMode::govern, {}, kOpp[0], 16, 14, 15);
    g.setRuntimeCaps(false, 0, kOpp[0][15], true);
    auto step = [&](unsigned busy, unsigned total) {
      return options.pin(0, true, true, int(busy), total, true)
          ? g.enforce(power, true) : g.tick({busy, power, 0, 5 * ms, 100 * ms});
    };
    for (unsigned i = 0; i < 19; ++i) {
      CHECK(step(0, 0) == 15);
      CHECK(g.enforce(power, options.pin(0, true, false, -1, 0, !(bits & 1))) == 15);
    }
    CHECK(step(0, 0) == ((bits & 1) ? 0u : 15u));
    CHECK(step(250, 750) == 15);
    g.clampPerfKhz(kOpp[0][10]);
    CHECK(step(1000, 6000) == 10);
    g.setBoostFloor(kOpp[0][12]);
    CHECK(step(0, 0) == 10);
    CHECK(g.thermal({true, 0, 0, true}, 200));
    CHECK(step(1000, 6000) == 0);
  }

  // A stale under-read can be retried after two settled checks. No
  // further SET spam when the firmware persistently enforces a lower level.
  PerfMaxOptions fast{PerfMaxOptions::kFastCheck};
  const uint64_t period = fast.checkMs(true, dark) * ms;
  ScmiReadback sample;
  sample.accepted(15, 0);
  CHECK(!sample.shouldReassert(9, 15, period, true));
  CHECK(sample.shouldReassert(9, 15, 2 * period, true));
  sample.accepted(15, 2 * period);
  for (unsigned i = 3; i <= 40; ++i) CHECK(!sample.shouldReassert(9, 15, i * period, true));
  CHECK(!sample.shouldReassert(15, 15, 41 * period, true));
  CHECK(!sample.shouldReassert(9, 15, 42 * period, true));
  CHECK(!sample.shouldReassert(9, 14, 43 * period, true));
}

[[gnu::noinline]] static void testReadback()
{
  constexpr auto power = PowerSource::external;
  static Governor g;
  g.init(CpuMode::govern, {}, kOpp[0], 16, 15, 7);
  ScmiReadback sample;
  sample.accepted(7, 100);
  ScmiReadback::Counts counts;
  CHECK(sample.observed(7, counts, 100, true) == ScmiReadback::Direction::match);
  CHECK(sample.observed(1, counts, 100, true) == ScmiReadback::Direction::under);
  CHECK(sample.observed(10, counts, 100, true) == ScmiReadback::Direction::over);
  CHECK(counts.checks == 3 && counts.mismatches == 2 && counts.under == 1 && counts.over == 1);
  g.setLevel(sample.controlLevel(1));
  CHECK(g.tick({850, power}) == 8);  // 1.7856 GHz ramps to 1.9968 GHz despite the 556.8 MHz observation.
  constexpr uint64_t settle = ScmiReadback::kSettleNs;
  CHECK(!sample.shouldReassert(1, 15, 100 + settle - 1, true));
  CHECK(!sample.shouldReassert(1, 15, 100 + settle, true));
  CHECK(!sample.shouldReassert(1, 15, 100 + 2 * settle, false));
  CHECK(!sample.shouldReassert(1, 15, 100 + 3 * settle, true));
  sample.missed();
  CHECK(!sample.shouldReassert(1, 15, 100 + 3 * settle + 1, true));
  CHECK(sample.shouldReassert(1, 15, 100 + 4 * settle, true));
  sample.accepted(7, 100 + 4 * settle);
  CHECK(!sample.shouldReassert(1, 15, 100 + 5 * settle, true));
  CHECK(!sample.shouldReassert(1, 15, 100 + 6 * settle, true));
  CHECK(!sample.shouldReassert(7, 15, 100 + 7 * settle, true));
  CHECK(!sample.shouldReassert(1, 15, 100 + 8 * settle, true));
  CHECK(sample.shouldReassert(1, 15, 100 + 9 * settle, true));
  const unsigned hotCeiling = 6;
  g.setRuntimeCaps(true, kOpp[0][hotCeiling], 0);
  ScmiRetry retry;
  g.setLevel(sample.controlLevel(11));
  CHECK(g.enforce(power) == hotCeiling);
  CHECK(retry.shouldRequest(sample.controlLevel(11), hotCeiling, hotCeiling, 100));
  CHECK(retry.shouldRequest(sample.controlLevel(1), hotCeiling, hotCeiling, 100));
  CHECK(!sample.shouldReassert(1, hotCeiling, 100 + 10 * settle, true));
  CHECK(!retry.shouldRequest(7, 7, 15, 100));
  CHECK(retry.shouldRequest(7, 7, 15, 100, true));
  retry.transportFailed(100, 7);
  CHECK(!retry.shouldRequest(7, 7, 15, 101, true));
  CHECK(retry.shouldRequest(7, hotCeiling, hotCeiling, 101));
  sample.rebase(7, 50);
  CHECK(!sample.shouldReassert(1, 15, 50 + settle, true));
  CHECK(sample.shouldReassert(1, 15, 50 + 2 * settle, true));
}

[[gnu::noinline]] static void testPrimeConfirmation()
{
  constexpr uint64_t ms = 1000000;
  constexpr auto ac = PowerSource::external;
  CHECK(profilePower(PowerSource::battery, Profile::performance) == ac);
  ScmiReadback sample;
  sample.accepted(15, 0);
  CHECK(sample.checkMs(1000, true, 1, 15) == 1000);
  CHECK(!sample.shouldReassert(13, 15, 1000 * ms, true));
  for (unsigned bits : {0u, 1u, 2u, 3u, 4u, 7u, 0x104u}) {
    const PerfMaxOptions options{bits};
    CHECK(!options.confirmPrime(false, ac, false));
    CHECK(!options.confirmPrime(true, ac, true));
    CHECK(!options.confirmPrime(true, PowerSource::battery, false));
    CHECK(!options.confirmPrime(true, PowerSource::unknown, false));
    const bool enabled = options.confirmPrime(true, ac, false);
    for (uint32_t period : {100u, 125u, 250u, 1000u}) {
      CHECK(sample.checkMs(period, false, 1, 15) == period);
      CHECK(sample.checkMs(period, enabled, 0, 15) == period);
      CHECK(sample.checkMs(period, enabled, 1, 16) == period);
      CHECK(sample.checkMs(period, enabled, 1, 15) == ((bits & 4) && period > 125 ? 125u : period));
    }
  }
  CHECK(sample.shouldReassert(13, 15, 1125 * ms, true));
  CHECK(sample.checkMs(1000, true, 1, 15) == 1000);
  sample.accepted(15, 1125 * ms, true);
  ScmiReadback::Counts counts;
  for (unsigned i = 1; i <= 125; ++i) {
    const uint64_t now = (1125 + i * 1000) * ms;
    sample.observed(13, counts, now, true);
    CHECK(!sample.shouldReassert(13, 15, now, true));
    CHECK(sample.checkMs(1000, true, 1, 15) == 1000);
  }
  CHECK(counts.postChecks == 1 && counts.postMatches == 0 && counts.under == 125);
  CHECK(!sample.shouldReassert(15, 15, 127000 * ms, true));
  CHECK(!sample.shouldReassert(13, 15, 128000 * ms, true));
  CHECK(sample.checkMs(1000, true, 1, 15) == 125);
  CHECK(!sample.shouldReassert(13, 14, 128125 * ms, true));
  CHECK(sample.checkMs(1000, true, 1, 15) == 1000);
  CHECK(!sample.shouldReassert(13, 15, 129125 * ms, true));
  sample.missed();
  CHECK(sample.checkMs(1000, true, 1, 15) == 1000);

  // Neither unrelated GETs nor a superseded command may look like a recovery.
  for (unsigned scenario = 0; scenario < 7; ++scenario) {
    sample.accepted(15, 1000 * ms, true);
    if (scenario == 0) sample.missed();
    if (scenario == 1) sample.accepted(15, 1000 * ms);
    if (scenario == 2) sample.rebase(15, 1000 * ms);
    const uint64_t at = scenario == 3 ? 999 : scenario == 4 ? 1099 : 1100;
    sample.observed(15, counts, at * ms, scenario != 5);
    sample.observed(15, counts, 2000 * ms, true);
    CHECK(counts.postChecks == 1 + unsigned(scenario == 6));
    CHECK(counts.postMatches == unsigned(scenario == 6));
  }
}

[[gnu::noinline]] static void testTopRetryGuards()
{
  constexpr auto ac = PowerSource::external;
  constexpr auto strong = PowerState::acStrong;
  constexpr ThermalInput cool{true, -1, 0, false};
  for (unsigned bits : {0u, 4u, 7u, 8u, 12u, 15u, 0x108u}) {
    const PerfMaxOptions opt{bits};
    CHECK(allowTopRetry(opt, true, ac, strong, false, true, true, cool) == bool(bits & 8));
    CHECK(!allowTopRetry(opt, false, ac, strong, false, true, true, cool));
    CHECK(!allowTopRetry(opt, true, PowerSource::battery, strong, false, true, true, cool));
    CHECK(!allowTopRetry(opt, true, PowerSource::unknown, strong, false, true, true, cool));
    CHECK(!allowTopRetry(opt, true, ac, PowerState::acWeak, false, true, true, cool));
    CHECK(!allowTopRetry(opt, true, ac, PowerState::lowPower, false, true, true, cool));
    CHECK(!allowTopRetry(opt, true, ac, strong, true, true, true, cool));
    CHECK(!allowTopRetry(opt, true, ac, strong, false, false, true, cool));
    CHECK(!allowTopRetry(opt, true, ac, strong, false, true, false, cool));
    CHECK(!allowTopRetry(opt, true, ac, strong, false, true, true, {false, -1, 0, false}));
    CHECK(!allowTopRetry(opt, true, ac, strong, false, true, true, {true, -1, 0, true}));
    CHECK(!allowTopRetry(opt, true, ac, strong, false, true, true, {true, 0, 0, false}));
  }
}

[[gnu::noinline]] static void testPersistentShortfall(unsigned domain, bool refuse)
{
  const unsigned top = 15, low = domain ? 13 : 14;
  constexpr uint64_t ms = 1000000;
  ScmiReadback sample;
  ScmiReadback::Counts counts;
  sample.accepted(top, 0);
  unsigned attempts = 0;
  // Ordinary GETs continue even when the previous SET was refused. Check
  // every opportunity for 62 s, including the saturated 16 s intervals.
  for (unsigned t = 250; t <= 62500; t += 250) {
    sample.observed(low, counts, t * ms, true);
    const bool due = t == 500 || t == 2500 || t == 6500 || t == 14500 ||
                     t == 30500 || t == 46500 || t == 62500;
    if (sample.shouldReassert(low, top, t * ms, true, top)) {
      CHECK(due);
      ++attempts;
      if (!refuse) sample.accepted(top, t * ms, true);
    } else {
      CHECK(!due);
    }
    CHECK(sample.controlLevel(low) == top);
    if (attempts) CHECK(sample.checkMs(1000, true, domain, top) == 1000);
  }
  CHECK(attempts == 7);
  CHECK(counts.postChecks == (refuse ? 0u : 6u) && counts.postMatches == 0);
  CHECK(sample.observed(top, counts, 63000 * ms, true) == ScmiReadback::Direction::match);
  CHECK(counts.postMatches == (refuse ? 0u : 1u));
  CHECK(!sample.shouldReassert(top, top, 63000 * ms, true, top));
  CHECK(!sample.shouldReassert(low, top, 63250 * ms, true, top));
  CHECK(sample.checkMs(1000, true, domain, top) == (domain ? 125u : 1000u));
  CHECK(sample.shouldReassert(low, top, 63500 * ms, true, top));
}

[[gnu::noinline]] static void testRetryInterruptions()
{
  constexpr uint64_t ms = 1000000;
  for (unsigned scenario = 0; scenario < 6; ++scenario) {
    ScmiReadback s;
    s.accepted(15, 0);
    CHECK(!s.shouldReassert(13, 15, 100 * ms, true));
    CHECK(s.shouldReassert(13, 15, 200 * ms, true));
    // No accepted() here. A refused attempt also consumes the interval.
    CHECK(!s.shouldReassert(13, 15, 300 * ms, true, 15));
    CHECK(!s.shouldReassert(13, 15, 2200 * ms - 1, true, 15));
    switch (scenario) {
      case 0: s.missed(); break;
      case 1: CHECK(!s.shouldReassert(13, 15, 2200 * ms, false, 15)); break;
      case 2: CHECK(!s.shouldReassert(13, 15, 2200 * ms, true)); break;
      case 3: CHECK(!s.shouldReassert(13, 14, 2200 * ms, true, 15)); break;
      case 4: CHECK(!s.shouldReassert(13, 15, 150 * ms, true, 15)); break;
      case 5: CHECK(!s.shouldReassert(16, 16, 2200 * ms, true, 15)); break;
    }
    CHECK(!s.shouldReassert(13, 15, 2300 * ms, true, 15));
    CHECK(s.shouldReassert(13, 15, 2400 * ms, true, 15));
    s.accepted(14, 2500 * ms);
    CHECK(!s.shouldReassert(13, 15, 2600 * ms, true, 15));
    CHECK(s.shouldReassert(13, 15, 2700 * ms, true, 15));
    for (unsigned t = 3000; t <= 9000; t += 1000)
      CHECK(!s.shouldReassert(13, 15, t * ms, true, 15)); // below top
    s.rebase(14, 0);
    CHECK(!s.shouldReassert(13, 14, 100 * ms, true));
    CHECK(s.shouldReassert(13, 14, 200 * ms, true));
  }
}

int main()
{
  testHispeed();
  for (unsigned cluster = 0; cluster < 2; ++cluster) {
    testPersistentShortfall(cluster, false);
    testPersistentShortfall(cluster, true);
    testSingleWorker(cluster, false);
    testSingleWorker(cluster, true);
  }
  testBriefJunctionExcursion(false);
  testBriefJunctionExcursion(true);
  testLease();
  testDarkCadence();
  testCeilings(0);
  testCeilings(1);
  testSkinAndBattery(0);
  testSkinAndBattery(1);
  testBus();
  testMaxStats();
  testMaxOptions();
  testReadback();
  testPrimeConfirmation();
  testTopRetryGuards();
  testRetryInterruptions();
  std::printf("governor_delivery_host: %u of %u checks passed\n", checks - failures, checks);
  return failures ? 1 : 0;
}
