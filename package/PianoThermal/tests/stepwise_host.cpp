// SPDX-License-Identifier: GPL-2.0-or-later
// Host tests of Governor::thermal's step_wise CPU junction ladder: trend-gated stepping per fast poll, tripped state and
// hysteresis release, +5 C backstop, UI burst, monotonic ramp, MC heat soak (normal and adversarial noise), band hold,
// pad1 single-thread plateau (with and without overshoot), invalid/cut recovery, stable hold, and ladder telemetry counters.
#include "Cluster.h"
#include "Envelope.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <vector>
#include "pad1_weather_s83.inc"
#include "pad2_heavy_s84.inc"

using namespace pianothermal;

static unsigned checks, failures;
#define CHECK(c) do { ++checks; if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

constexpr uint32_t kPrime[16] = {
    1017600, 1209600, 1401600, 1689600, 1958400, 2246400, 2438400, 2649600,
    2841600, 3072000, 3283200, 3513600, 3801600, 4089600, 4204800, 4320000,
};
constexpr unsigned kTop = 15;
constexpr int32_t kTrip = 950;
constexpr int32_t kRelease = 870;
constexpr int32_t kCoolRelease = 920;
constexpr int32_t kCutDeci = 1150;
constexpr uint64_t kPollMs = 5;

static ThermalInput reading(int32_t deci, int32_t release = kRelease, bool valid = true, bool cut = false)
{
  return {valid, deci - kTrip, deci - release, cut || deci >= kCutDeci, deci};
}

static void initPrime(Governor &g)
{
  GovernorConfig cfg;
  cfg.stepMs = 5;
  cfg.riseMs = 100;
  cfg.externalKhz = capKhz(4320);
  g.init(CpuMode::govern, cfg, kPrime, 16, 13, kTop);
  g.setRuntimeCaps(false, 0, capKhz(4320), true);
}

static int32_t noise1(uint32_t &state)
{
  state = state * 1664525u + 1013904223u;
  return int32_t((state >> 16) % 3u) - 1;  // uniform {-1, 0, +1} deci-C = [-0.1, +0.1] C
}

// 3a. UI burst: 80 -> 96 C (+1 C/call), 96.0 C stable 5 s, +-0.1 C alternation 1 s, falling 0.5 C/call to 70 C.
[[gnu::noinline]] static unsigned runUiBurst(int32_t release)
{
  auto gStorage = std::make_unique<Governor>();
  auto &g = *gStorage;
  initPrime(g);
  uint64_t ms = 0;

  // Phase 1: rising 80 C to 96 C at +1 C per call.
  unsigned p1Min = kTop, p1Max = 0;
  for (int32_t d = 800; d <= 960; d += 10, ms += kPollMs) {
    const unsigned before = g.limit();
    g.thermal(reading(d, release), ms);
    if (d < kTrip) {
      CHECK(g.limit() == kTop && !g.ladderTripped() && g.ladderDown() == 0);
    } else {
      CHECK(g.limit() == before - 1 && g.ladderTripped());
    }
    if (g.limit() < p1Min) p1Min = g.limit();
    if (g.limit() > p1Max) p1Max = g.limit();
  }
  const unsigned p1End = g.limit();
  CHECK(p1End == 13 && g.ladderDown() == 2 && g.ladderUp() == 0 && g.ladderClears() == 0);

  // Phase 2: 96.0 C stable for 5 s (1000 calls).
  unsigned p2Min = kTop, p2Max = 0;
  for (unsigned i = 0; i < 1000; ++i, ms += kPollMs) {
    CHECK(!g.thermal(reading(960, release), ms));
    CHECK(g.limit() == p1End && g.ladderTripped());
    if (g.limit() < p2Min) p2Min = g.limit();
    if (g.limit() > p2Max) p2Max = g.limit();
  }
  CHECK(g.ladderDown() == 2 && g.ladderUp() == 0 && g.ladderClears() == 0);

  // Phase 3: deterministic +-0.1 C alternation for 1 s (200 calls).
  const unsigned p3Start = g.limit();
  unsigned p3Min = kTop, p3Max = 0;
  for (unsigned i = 0; i < 200; ++i, ms += kPollMs) {
    const int32_t d = (i & 1u) ? 959 : 961;
    const unsigned lim = g.limit(), up = g.ladderUp();
    g.thermal(reading(d, release), ms);
    // Over the trip the ladder never lifts (section 9 of ANALYSIS-cpufreq-heat-1220.md): the falling polls hold, the rising
    // ones step down one level, so a die that stays over its trip is throttled to the floor (the reading here does not respond).
    CHECK(g.ladderUp() == up && g.limit() <= lim && g.limit() + 1 >= lim && g.limit() <= p3Start);
    CHECK(g.limit() <= kTop - 1 && g.ladderTripped());
    if (g.limit() < p3Min) p3Min = g.limit();
    if (g.limit() > p3Max) p3Max = g.limit();
  }
  const unsigned p3End = g.limit();
  CHECK(p3End == 0);   // 100 rising polls over the trip: one level down each, never back

  // Phase 4: falling 0.5 C per call from 95.5 C to 70.0 C.
  int firstUnderTrip = -1, topReachedAt = -1, clearedAt = -1;
  int32_t clearedTemp = 0;
  unsigned p4Min = kTop, p4Max = 0;
  int call = 0;
  for (int32_t d = 955; d >= 700; d -= 5, ms += kPollMs, ++call) {
    g.thermal(reading(d, release), ms);
    if (d >= kTrip) CHECK(g.limit() <= kTop - 1 && g.ladderTripped());
    if (d < kTrip && firstUnderTrip < 0) firstUnderTrip = call;
    if (firstUnderTrip >= 0 && g.limit() == kTop && topReachedAt < 0) topReachedAt = call;
    if (topReachedAt >= 0) CHECK(g.limit() == kTop && g.khz(g.limit()) == 4320000u);
    if (clearedAt < 0 && !g.ladderTripped()) {
      clearedAt = call;
      clearedTemp = d;
    }
    if (d >= release) CHECK(g.ladderTripped());
    if (g.limit() < p4Min) p4Min = g.limit();
    if (g.limit() > p4Max) p4Max = g.limit();
  }
  CHECK(firstUnderTrip >= 0 && topReachedAt >= firstUnderTrip && (topReachedAt - firstUnderTrip) <= 20);
  CHECK(clearedAt >= 0 && clearedTemp < release && g.ladderClears() == 1 && !g.ladderTripped());
  CHECK(g.limit() == kTop && g.khz(g.limit()) == 4320000u);
  std::printf("stepwise 3a (rel %d): p1=%u..%u (end %u) p2=%u..%u p3=%u..%u (end %u) p4=%u..%u top_after=%d calls (%d ms) "
              "clear_at=%d.%d C (call %d) dn=%u up=%u clr=%u\n",
              release, p1Min, p1Max, p1End, p2Min, p2Max, p3Min, p3Max, p3End, p4Min, p4Max,
              topReachedAt - firstUnderTrip, (topReachedAt - firstUnderTrip) * int(kPollMs),
              clearedTemp / 10, clearedTemp % 10, clearedAt, g.ladderDown(), g.ladderUp(), g.ladderClears());
  return unsigned(clearedAt);
}

[[gnu::noinline]] static void testUiBurst()
{
  const unsigned clear870 = runUiBurst(kRelease);
  const unsigned clear920 = runUiBurst(kCoolRelease);
  CHECK(clear920 < clear870);
}

// 3b. Monotonic rise 85 -> 112 C (+0.5 C/call), then cut -> level 0 at once.
[[gnu::noinline]] static void testMonotonicRise()
{
  auto gStorage = std::make_unique<Governor>();
  auto &g = *gStorage;
  initPrime(g);
  uint64_t ms = 0;
  for (int32_t d = 850; d <= 1120; d += 5, ms += kPollMs) {
    const unsigned before = g.limit();
    const bool changed = g.thermal({true, d - kTrip, d - kRelease, false, d}, ms);
    if (d < kTrip) {
      CHECK(!changed && g.limit() == kTop && !g.ladderTripped() && g.ladderDown() == 0);
    } else {
      const unsigned steps = unsigned((d - kTrip) / 5) + 1u;
      const unsigned want = steps >= kTop ? 0u : kTop - steps;
      CHECK(g.limit() == want && g.ladderTripped());
      CHECK(before - g.limit() <= 1u);  // rows 5 and 5b never stack
    }
  }
  CHECK(g.limit() == 0 && g.ladderDown() == kTop && g.ladderUp() == 0 && g.ladderClears() == 0);
  // Cut at once from full speed as well as from level 0.
  CHECK(!g.thermal(reading(1150, kRelease, true, true), ms += kPollMs) && g.limit() == 0 && g.ladderTripped());
  initPrime(g);
  CHECK(g.thermal(reading(800, kRelease, true, true), 0) && g.limit() == 0 && g.ladderTripped());
  std::printf("stepwise 3b: monotonic 85->112 C reached level 0 in %u steps, cut -> 0\n", kTop);
}

// 3c & 3c2. MC heat soak: first-order plant model for 300 s, normal PRNG noise and adversarial +-0.2 C noise.
[[gnu::noinline]] static void runHeatSoak(bool adversarial)
{
  auto gStorage = std::make_unique<Governor>();
  auto &g = *gStorage;
  initPrime(g);
  constexpr double dt = 0.005, tau = 0.6, tAmb = 40.0, kGain = 78.0;
  constexpr unsigned totalCalls = 300u * 200u;  // 300 s at 5 ms
  constexpr unsigned warmCalls = 100u * 200u;   // first 100 s skipped for last-200 s mean
  double tempC = tAmb;
  double maxT = tempC, sumT = 0.0;
  int32_t maxSensor = 0;
  uint64_t sumLevel = 0, sumKhz = 0;
  unsigned meanSamples = 0, cuts = 0;
  uint32_t rng = 0x12345678u;

  for (unsigned i = 0; i < totalCalls; ++i) {
    const uint32_t khz = kPrime[g.limit()];
    const double ratio = double(khz) / 4320000.0;
    const double power = std::pow(ratio, 2.5);
    tempC += (dt / tau) * (tAmb + kGain * power - tempC);
    const int32_t noise = adversarial ? ((i & 1u) ? -2 : 2) : noise1(rng);
    const int32_t sensor = int32_t(std::lround(tempC * 10.0)) + noise;
    const bool cut = sensor >= kCutDeci;
    if (cut) ++cuts;
    g.thermal({true, sensor - kTrip, sensor - kRelease, cut, sensor}, uint64_t(i) * kPollMs);
    if (tempC > maxT) maxT = tempC;
    if (sensor > maxSensor) maxSensor = sensor;
    if (i >= warmCalls) {
      sumT += tempC;
      sumLevel += g.limit();
      sumKhz += kPrime[g.limit()];
      ++meanSamples;
    }
  }
  const double meanT = sumT / double(meanSamples);
  const double meanLevel = double(sumLevel) / double(meanSamples);
  const double meanMhz = double(sumKhz) / double(meanSamples) / 1000.0;
  CHECK(maxT < 105.0 && maxSensor < 1050 && cuts == 0);
  if (!adversarial) CHECK(meanT >= 90.0 && meanT <= 98.0);
  // The trip holds under sensor noise (no lift at/over the trip; before: mean 97.9 / 97.5 C, max 100.1 / 100.3 C, the noise
  // walking the level up to the +5 C backstop).
  CHECK(meanT <= 95.3 && maxT <= 96.0);
  std::printf("stepwise %s: maxT=%.2f C maxSensor=%d.%d C last200s meanT=%.2f C meanLvl=%.2f (%.1f MHz) "
              "dn=%u up=%u clr=%u trip=%u\n",
              adversarial ? "3c2 (adversarial +-0.2 C)" : "3c (soak +-0.1 C)",
              maxT, maxSensor / 10, maxSensor % 10, meanT, meanLevel, meanMhz,
              g.ladderDown(), g.ladderUp(), g.ladderClears(), g.ladderTripped() ? 1u : 0u);
}

[[gnu::noinline]] static void testHeatSoak()
{
  runHeatSoak(false);
  runHeatSoak(true);
}

// 3d. Band hold: tripped, oscillate 88 <-> 94 C for 10 s -> never decreases, rises to top on falling calls,
// clears only on a falling call under release. Also verifies row 9 (under release, rising/stable holds).
[[gnu::noinline]] static void testBandHold()
{
  auto gStorage = std::make_unique<Governor>();
  auto &g = *gStorage;
  initPrime(g);
  uint64_t ms = 0;
  // Cross trip and drop 4 levels to level 11.
  for (int32_t d : {940, 950, 960, 970, 980}) {
    g.thermal(reading(d), ms);
    ms += kPollMs;
  }
  CHECK(g.limit() == 11 && g.ladderTripped() && g.ladderDown() == 4);

  int32_t d = 940;
  int32_t dir = -5;
  unsigned minBand = kTop, maxBand = 0;
  for (unsigned i = 0; i < 2000; ++i, ms += kPollMs) {
    const unsigned before = g.limit();
    const bool falling = d < (i == 0 ? 980 : d - dir);
    g.thermal(reading(d), ms);
    CHECK(g.limit() >= before);  // never decreases under the trip
    if (falling && before < kTop) CHECK(g.limit() == before + 1);
    CHECK(g.ladderTripped() && g.ladderClears() == 0);
    if (g.limit() < minBand) minBand = g.limit();
    if (g.limit() > maxBand) maxBand = g.limit();
    if (d == 880) dir = 5;
    else if (d == 940) dir = -5;
    d += dir;
  }
  CHECK(g.limit() == kTop && g.ladderTripped() && g.ladderUp() == 4 && g.ladderClears() == 0);
  // Falling call under 87.0 C clears tripped.
  g.thermal(reading(870), ms += kPollMs);
  CHECK(g.ladderTripped() && g.ladderClears() == 0);
  g.thermal(reading(865), ms += kPollMs);
  CHECK(!g.ladderTripped() && g.limit() == kTop && g.ladderClears() == 1);

  // Cool-recovery release 920: 920..945 stays tripped, 915 falling clears.
  initPrime(g);
  g.thermal(reading(950, kCoolRelease), 0);
  g.thermal(reading(960, kCoolRelease), 5);
  CHECK(g.limit() == 13 && g.ladderTripped());
  g.thermal(reading(925, kCoolRelease), 10);
  CHECK(g.limit() == 14 && g.ladderTripped());
  g.thermal(reading(920, kCoolRelease), 15);
  CHECK(g.limit() == 15 && g.ladderTripped());
  g.thermal(reading(915, kCoolRelease), 20);
  CHECK(g.limit() == 15 && !g.ladderTripped() && g.ladderClears() == 1);

  // Row 9: tripped and under release, stable/rising holds; next falling call clears.
  initPrime(g);
  g.thermal(reading(950), 0);
  g.thermal(reading(960), 5);
  g.thermal(reading(900, kRelease, false, false), 10);  // invalid -> 0, no previous reading
  CHECK(g.limit() == 0 && g.ladderTripped());
  CHECK(!g.thermal(reading(840), 15) && g.limit() == 0 && g.ladderTripped());  // unknown
  CHECK(!g.thermal(reading(840), 20) && g.limit() == 0 && g.ladderTripped());  // stable
  CHECK(!g.thermal(reading(845), 25) && g.limit() == 0 && g.ladderTripped());  // rising
  CHECK(g.thermal(reading(844), 30) && g.limit() == kTop && !g.ladderTripped() && g.ladderClears() == 1);
  std::printf("stepwise 3d: band 88<->94 C limits %u..%u (final %u), cleared at 86.5 C\n", minBand, maxBand, kTop);
}

// 3g & 3g2. pad1 single-thread trace: T(t) = 66 + 27.5*(1 - exp(-t/0.12)) + noise [-0.1, +0.1] C for 60 s.
[[gnu::noinline]] static void runPad1Trace(int32_t spike0, int32_t spike1)
{
  auto gStorage = std::make_unique<Governor>();
  auto &g = *gStorage;
  initPrime(g);
  constexpr unsigned calls = 60u * 200u;  // 60 s at 5 ms
  uint32_t rng = 0x5b249133u;
  const bool withOvershoot = spike0 > 0;
  unsigned minLimit = kTop;
  int firstFallingUnderTrip = -1, backAtTop = -1;
  int32_t prev = -100000;

  for (unsigned i = 0; i < calls; ++i) {
    const double t = double(i) * 0.005;
    const double base = 66.0 + 27.5 * (1.0 - std::exp(-t / 0.12));
    int32_t d = int32_t(std::lround(base * 10.0)) + noise1(rng);
    if (withOvershoot && i == 70) d = spike0;
    else if (withOvershoot && i == 71) d = spike1;
    g.thermal(reading(d), uint64_t(i) * kPollMs);
    if (g.limit() < minLimit) minLimit = g.limit();
    if (!withOvershoot) {
      CHECK(g.limit() == kTop && !g.ladderTripped());
    } else if (i >= 72) {
      if (firstFallingUnderTrip < 0 && d < kTrip && d < prev) firstFallingUnderTrip = int(i);
      if (firstFallingUnderTrip >= 0 && backAtTop < 0 && g.limit() == kTop) backAtTop = int(i);
      if (backAtTop >= 0) CHECK(g.limit() == kTop);
    }
    prev = d;
  }
  if (withOvershoot) {
    CHECK(minLimit >= kTop - 2);
    CHECK(firstFallingUnderTrip == 72 && backAtTop >= firstFallingUnderTrip && (backAtTop - firstFallingUnderTrip) <= 10);
    std::printf("stepwise 3g2 (%d/%d dC overshoot): minLvl=%u (%u MHz) back_at_top=+%d ms dn=%u up=%u clr=%u\n",
                spike0, spike1, minLimit, kPrime[minLimit] / 1000u,
                (backAtTop - firstFallingUnderTrip) * int(kPollMs),
                g.ladderDown(), g.ladderUp(), g.ladderClears());
  } else {
    CHECK(minLimit == kTop && g.ladderDown() == 0);
    std::printf("stepwise 3g: 60 s plateau 93-94 C minLvl=%u (%u MHz) dn=%u\n",
                minLimit, kPrime[minLimit] / 1000u, g.ladderDown());
  }
}

[[gnu::noinline]] static void testPad1SingleThread()
{
  runPad1Trace(0, 0);
  runPad1Trace(953, 953);  // 2-call flat overshoot at 95.3 C
  runPad1Trace(951, 953);  // 2-call rising overshoot to 95.3 C (2 levels down)
}

// 3e. Invalid reading and cut -> level 0 at once; valid falling applies rows 6/8; counters count each step.
// Also verifies resetCooling() preserves the limit and tripped state.
[[gnu::noinline]] static void testInvalidAndCut()
{
  auto gStorage = std::make_unique<Governor>();
  auto &g = *gStorage;
  initPrime(g);

  // Invalid reading -> 0 at once, tripped stays set.
  CHECK(g.thermal({false, 0, 0, false, -100000}, 0) && g.limit() == 0 && g.ladderTripped());
  CHECK(g.ladderDown() == 0 && g.ladderUp() == 0 && g.ladderClears() == 0);
  // First valid reading after invalid has unknown trend -> holds.
  CHECK(!g.thermal(reading(900), 5) && g.limit() == 0 && g.ladderTripped());
  // Falling in band -> row 6 steps up one level per call.
  CHECK(g.thermal(reading(895), 10) && g.limit() == 1 && g.ladderUp() == 1 && g.ladderTripped());
  CHECK(g.thermal(reading(890), 15) && g.limit() == 2 && g.ladderUp() == 2 && g.ladderTripped());
  // resetCooling() must not alter limit or tripped.
  g.resetCooling();
  CHECK(g.limit() == 2 && g.ladderTripped());
  // Rising in band -> hold.
  CHECK(!g.thermal(reading(895), 20) && g.limit() == 2 && g.ladderUp() == 2);
  // Falling under release -> row 8 clears to top.
  CHECK(g.thermal(reading(865), 25) && g.limit() == kTop && !g.ladderTripped() && g.ladderClears() == 1);

  // Cut with valid reading -> 0 at once, tripped stays set, lastDeci recorded so falling recovers immediately.
  CHECK(g.thermal(reading(1160, kRelease, true, true), 30) && g.limit() == 0 && g.ladderTripped());
  // Falling over trip but still >= trip + 5 C -> backstop holds at 0 (does not rise above 100 C!).
  CHECK(!g.thermal(reading(1020), 35) && g.limit() == 0 && g.ladderTripped());
  // Falling over trip under backstop (98.0 -> 97.5) -> holds: no lift at/over the trip.
  CHECK(!g.thermal(reading(980), 40) && g.limit() == 0 && g.ladderUp() == 2);
  CHECK(!g.thermal(reading(975), 45) && g.limit() == 0 && g.ladderUp() == 2);
  // Falling in the band under the trip -> steps up.
  CHECK(g.thermal(reading(945), 47) && g.limit() == 1 && g.ladderUp() == 3);
  // Falling under release -> clears to top.
  CHECK(g.thermal(reading(860), 50) && g.limit() == kTop && !g.ladderTripped() && g.ladderClears() == 2);
}

// 3f. Stable at/over the trip holds; backstop at >= trip + 5 C overrides stable.
[[gnu::noinline]] static void testStableOverTrip()
{
  auto gStorage = std::make_unique<Governor>();
  auto &g = *gStorage;
  initPrime(g);
  // First call at 95.0 C: unknown trend at trip -> one level down (row 4).
  CHECK(g.thermal(reading(950), 0) && g.limit() == 14 && g.ladderTripped() && g.ladderDown() == 1);
  // Subsequent stable calls at 95.0 C hold (row 7).
  for (unsigned i = 1; i <= 50; ++i) CHECK(!g.thermal(reading(950), i * kPollMs) && g.limit() == 14);
  CHECK(g.ladderDown() == 1);
  // Rise to 99.9 C (+4.9 C, just under backstop) -> one level down, then stable holds.
  CHECK(g.thermal(reading(999), 300) && g.limit() == 13 && g.ladderDown() == 2);
  for (unsigned i = 1; i <= 50; ++i) CHECK(!g.thermal(reading(999), 300 + i * kPollMs) && g.limit() == 13);
  CHECK(g.ladderDown() == 2);
  // Backstop at 100.0 C (+5.0 C): steps down every call even when stable or falling.
  CHECK(g.thermal(reading(1000), 600) && g.limit() == 12 && g.ladderDown() == 3);
  CHECK(g.thermal(reading(1000), 605) && g.limit() == 11 && g.ladderDown() == 4);
  CHECK(g.thermal(reading(1010), 610) && g.limit() == 10 && g.ladderDown() == 5);
  CHECK(g.thermal(reading(1005), 615) && g.limit() == 9 && g.ladderDown() == 6);  // falling >= +5 C still steps down
  // Falling to 99.9 C (< backstop): holds (no lift at/over the trip); the first fall under the trip lifts.
  CHECK(!g.thermal(reading(999), 620) && g.limit() == 9 && g.ladderUp() == 0);
  CHECK(!g.thermal(reading(960), 625) && g.limit() == 9 && g.ladderUp() == 0);
  CHECK(g.thermal(reading(945), 630) && g.limit() == 10 && g.ladderUp() == 1);
}

// Both clusters share Governor: verify the Perf (c0) table follows the same step_wise rules.
[[gnu::noinline]] static void testPerfClusterTable()
{
  static constexpr uint32_t kPerf[16] = {
      384000, 556800, 748800, 960000, 1152000, 1363200, 1555200, 1785600,
      1996800, 2227200, 2400000, 2745600, 2918400, 3072000, 3321600, 3532800,
  };
  auto gStorage = std::make_unique<Governor>();
  auto &g = *gStorage;
  GovernorConfig cfg;
  cfg.stepMs = 5;
  cfg.riseMs = 100;
  cfg.externalKhz = capKhz(3532);
  g.init(CpuMode::govern, cfg, kPerf, 16, 15, kTop);
  CHECK(!g.thermal(reading(940), 0) && g.limit() == 15 && !g.ladderTripped());
  CHECK(g.thermal(reading(950), 5) && g.limit() == 14 && g.ladderTripped() && g.ladderDown() == 1);
  CHECK(g.thermal(reading(960), 10) && g.limit() == 13 && g.ladderDown() == 2);
  CHECK(!g.thermal(reading(960), 15) && g.limit() == 13);
  CHECK(!g.thermal(reading(955), 20) && g.limit() == 13 && g.ladderUp() == 0);  // falling at/over the trip holds
  CHECK(!g.thermal(reading(950), 25) && g.limit() == 13);
  CHECK(g.thermal(reading(940), 30) && g.limit() == 14 && g.ladderUp() == 1 && g.ladderTripped());
  CHECK(g.thermal(reading(930), 35) && g.limit() == 15 && g.ladderUp() == 2 && g.ladderTripped());
  CHECK(!g.thermal(reading(865), 40) && g.limit() == 15 && !g.ladderTripped() && g.ladderClears() == 1);
}


// 3h. pad1 Step 83 Weather replay (pad1_weather_s83.inc): the prime cluster's four cpu-1-* zones through Tsens.h's Monitor and
// clusterThermal, the step_wise ladder unbound (the old single hottest series) against bound to the zones (per zone, deepest
// target). Plant, per zone: T = B(t) + F(core) + offset + TSENS noise [-0.1, +0.1] C (both runs see the same noise sequence).
//   B(t)  the slow die baseline, open loop from the fixture: each sample's hot_dC minus the fast part its now_mhz explains
//         (27.5 C x busy x (f / 4320)^2.5: the measured pad1 single-thread rise at 4320 MHz, Governor 3g), linear between samples;
//   F     per core, first order (tau 0.12 s, the pad1 single-thread trace) toward 27.5 C x busy x (f / 4320)^2.5, f = the request
//         capped by the ladder's limit;
//   load  window 0 (the Weather launch, c1 at 98.8 C, 156 down / 153 up in it) heavy on both cores at the top request; every
//         later window with ladder activity in the fixture one 250 ms burst at the top request on one core; else light (busy 0.6,
//         the window's now_mhz).
// The open-loop B does not credit a deeper throttle with less slow heat, so it favours the old ladder.
struct ZoneModel {
  uint32_t words[kControllers][kMaxSensors] = {};
  Monitor monitor;
  TsensIo io()
  {
    return {this, [](void *ctx, unsigned c, uint32_t reg) { return static_cast<ZoneModel *>(ctx)->words[c][(reg - kTmStatus) / 4]; },
            [](void *, unsigned c) { return c == 1; }};
  }
};

struct ReplayStats {
  unsigned dn = 0, up = 0, clr = 0, reversals = 0, polls = 0, pollsOverTrip = 0, overTripAtTop = 0, holdBroken = 0;
  unsigned badReleases = 0, bandClears = 0, retripsWithin1s = 0;
  int32_t peak = -100000, warmPeak = -100000, peakZone = -1, sustainedPeak = -100000;
  double msOverTrip = 0, meanMhz = 0;
};

constexpr double kGainC = 27.5, kTauS = 0.12;
constexpr int32_t kZoneOffsetDeci[4] = {0, -3, -5, -9};

static double fastTarget(double busy, uint32_t khz)
{
  return kGainC * busy * std::pow(double(khz) / 4320000.0, 2.5);
}

struct WeatherReplay {
  ZoneModel model;
  ZoneReadings zones;
  Governor g;
  ClusterTrips trips = cpuJunctionTrips({}, 95, true, 0);   // 95 C / 87 C, the Step 83 daily trips
  bool perZone = false;
  uint32_t rng = 0x0e3a1c77u;
  double fast[2] = {fastTarget(0.6, 2841600), fastTarget(0.6, 2841600)};
  ReplayStats st;
  int lastMove = 0;
  int32_t prevZone[4] = {-100000, -100000, -100000, -100000};
  bool everTripped[4] = {};
  int64_t lastClearMs = -100000;
  uint64_t sumKhz = 0;
  bool sustained = false;   // windows 0-1: the Weather launch's sustained load (the dither the trace shows)

  static double baseAt(unsigned i)
  {
    const WeatherSample &w = kWeatherS83[i];
    return double(w.c1Hot) / 10.0 - fastTarget(i <= 1 ? 1.0 : 0.6, uint32_t(w.c1NowMhz) * 1000u);
  }

  [[gnu::noinline]] void poll(uint64_t ms, double base, double busy6, double busy7, unsigned reqLevel, bool count)
  {
    const Controller &k = kMap[1];
    const unsigned level = reqLevel < g.limit() ? reqLevel : g.limit();
    const uint32_t khz = kPrime[level];
    const double a = 1.0 - std::exp(-0.005 / kTauS);
    fast[0] += a * (fastTarget(busy6, khz) - fast[0]);
    fast[1] += a * (fastTarget(busy7, khz) - fast[1]);
    int32_t zoneNow[4];
    for (unsigned z = 0; z < 4; ++z) {
      zoneNow[z] = int32_t(std::lround((base + fast[z / 2]) * 10.0)) + kZoneOffsetDeci[z] + noise1(rng);
      model.words[1][k.cpuFirst + z] = kStatusValid | uint32_t(zoneNow[z] & 0xfff);
    }
    model.monitor.poll(model.io());
    const ThermalInput in = clusterThermal(model.monitor, 1, trips, false, &zones);
    const unsigned before = g.limit();
    const bool wasTripped = g.ladderTripped();
    const unsigned dn0 = g.ladderDown(), up0 = g.ladderUp(), clr0 = g.ladderClears();
    g.thermal(in, ms);
    if (!count) {
      if (in.hottestDeci > st.warmPeak) st.warmPeak = in.hottestDeci;
      for (unsigned z = 0; z < 4; ++z) prevZone[z] = zoneNow[z];
      return;
    }
    ++st.polls;
    sumKhz += kPrime[reqLevel < g.limit() ? reqLevel : g.limit()];
    st.dn += g.ladderDown() - dn0;
    st.up += g.ladderUp() - up0;
    st.clr += g.ladderClears() - clr0;
    const int move = g.limit() < before ? -1 : g.limit() > before ? 1 : 0;
    if (move && lastMove && move != lastMove) ++st.reversals;
    if (move) lastMove = move;
    // Hold rule: a zone at/over its trip that is rising or not falling never lets the limit rise in that poll.
    bool holdZone = false, anyOver = false;
    for (unsigned z = 0; z < 4; ++z) {
      const int32_t d = zones.deci[z];
      if (d >= zones.hotDeci[z]) {
        anyOver = true;
        everTripped[z] = true;
        if (prevZone[z] != -100000 && d >= prevZone[z]) holdZone = true;
      }
      if (d > st.peak) {
        st.peak = d;
        st.peakZone = int(z);
      }
      if (sustained && d > st.sustainedPeak) st.sustainedPeak = d;
    }
    if (holdZone && g.limit() > before) ++st.holdBroken;
    if (anyOver) {
      ++st.pollsOverTrip;
      st.msOverTrip += 5.0;
      if (g.limit() == kTop) ++st.overTripAtTop;
    }
    if (wasTripped && !g.ladderTripped()) {
      // Release: every zone under its trip, every zone that tripped in this episode under its release point (87 C).
      for (unsigned z = 0; z < 4; ++z) {
        if (zones.deci[z] >= zones.hotDeci[z] || (everTripped[z] && zones.deci[z] >= zones.releaseDeci[z])) ++st.badReleases;
        if (zones.deci[z] >= zones.releaseDeci[z]) ++st.bandClears;
        everTripped[z] = false;
      }
      lastClearMs = int64_t(ms);
    }
    if (!wasTripped && g.ladderTripped() && int64_t(ms) - lastClearMs < 1000) ++st.retripsWithin1s;
    for (unsigned z = 0; z < 4; ++z) prevZone[z] = zoneNow[z];
  }

  [[gnu::noinline]] ReplayStats run(bool zoned)
  {
    perZone = zoned;
    initPrime(g);
    if (perZone) g.bindZones(&zones);
    constexpr unsigned nSamples = sizeof kWeatherS83 / sizeof kWeatherS83[0];
    // Warm-up: 1 s of the window-0 load at the first sample's baseline, from the top level (not counted).
    uint64_t ms = 0;
    for (unsigned i = 0; i < 200; ++i, ms += kPollMs) poll(ms, baseAt(0), 1.0, 0.8, kTop, false);
    for (unsigned i = 0; i + 1 < nSamples; ++i) {
      const WeatherSample &w = kWeatherS83[i], &n = kWeatherS83[i + 1];
      const unsigned polls = (n.uptimeMs - w.uptimeMs) / kPollMs;
      const bool active = n.c1Dn > w.c1Dn;
      const unsigned light = g.slowestAtLeast(uint32_t(w.c1NowMhz) * 1000u);
      sustained = i <= 1;
      for (unsigned j = 0; j < polls; ++j, ms += kPollMs) {
        const double base = baseAt(i) + (baseAt(i + 1) - baseAt(i)) * double(j) / double(polls);
        if (i == 0) poll(ms, base, 1.0, 0.8, kTop, true);
        else if (active && j < 50) poll(ms, base, i & 1u ? 0.5 : 1.0, i & 1u ? 1.0 : 0.5, kTop, true);
        else poll(ms, base, 0.6, 0.6, light, true);
      }
    }
    st.meanMhz = double(sumKhz) / double(st.polls) / 1000.0;
    return st;
  }
};

[[gnu::noinline]] static ReplayStats runWeatherReplay(bool perZone)
{
  auto r = std::make_unique<WeatherReplay>();
  return r->run(perZone);
}

[[gnu::noinline]] static void testWeatherReplay()
{
  constexpr unsigned n = sizeof kWeatherS83 / sizeof kWeatherS83[0];
  const WeatherSample &a = kWeatherS83[0], &b = kWeatherS83[n - 1];
  int32_t tracePeak = 0;
  for (const WeatherSample &w : kWeatherS83) tracePeak = w.c1Hot > tracePeak ? w.c1Hot : tracePeak;
  std::printf("stepwise 3h trace (pad1 s83 Weather, c1, %u samples, %.1f s): dn=%d up=%d clr=%d peak(2 s samples)=%d.%d C\n", n,
              double(b.uptimeMs - a.uptimeMs) / 1000.0, b.c1Dn - a.c1Dn, b.c1Up - a.c1Up, b.c1Clr - a.c1Clr, tracePeak / 10,
              tracePeak % 10);
  const ReplayStats old = runWeatherReplay(false), now = runWeatherReplay(true);
  for (const ReplayStats *s : {&old, &now})
    std::printf("stepwise 3h %s: dn=%u up=%u clr=%u reversals=%u peak=%d.%d C (zone %d) warm-up peak=%d.%d C over-trip %.0f ms "
                "(%u polls, %u at top) mean %.0f MHz hold-broken=%u bad-releases=%u band-clears=%u retrips<1s=%u\n",
                s == &old ? "old (single series)" : "new (per zone)", s->dn, s->up, s->clr, s->reversals, s->peak / 10,
                s->peak % 10, s->peakZone, s->warmPeak / 10, s->warmPeak % 10, s->msOverTrip, s->pollsOverTrip, s->overTripAtTop,
                s->meanMhz, s->holdBroken, s->badReleases, s->bandClears, s->retripsWithin1s);
  std::printf("stepwise 3h sustained windows 0-1 peak: old %d.%d C, new %d.%d C (trip 95.0 C)\n", old.sustainedPeak / 10,
              old.sustainedPeak % 10, now.sustainedPeak / 10, now.sustainedPeak % 10);
  // (1) The trace's dither (335 down / 342 up at 98-99 C) came from the lift at/over the trip on a falling reading (before section
  // 9 of ANALYSIS-cpufreq-heat-1220.md, this replay: single series 413 / 421, peak 99.4 C, sustained 99.4 C, hold broken 219
  // times; per zone 361 / 371, 3620 ms over the trip). With no lift at/over the trip both series hold: no lift while a zone is
  // at/over its trip, the sustained load at the trip + one poll's rise, the burst peaks under 97.5 C.
  CHECK(old.holdBroken == 0 && now.holdBroken == 0 && now.overTripAtTop == 0 && old.overTripAtTop == 0);
  CHECK(old.sustainedPeak <= 960 && old.peak <= 975 && old.dn < 330 && old.up < 330);
  CHECK(now.sustainedPeak <= 960 && now.peak <= 970);
  // Per zone against the single series: no more time over the trip (2435 vs 2895 ms; per zone before: 3620 ms).
  CHECK(now.msOverTrip <= old.msOverTrip && now.msOverTrip <= 2600.0);
  // (3) releases only with every zone under its trip and every tripped zone under 87 C; no trip / release cycling (no re-trip
  // within 1 s of a release); no more releases than the old ladder.
  CHECK(now.badReleases == 0 && now.retripsWithin1s == 0 && now.clr <= old.clr);
}

// 3i. pad2 Step 84 heavy-load replay (pad2_heavy_s84.inc; ANALYSIS-cpufreq-heat-1220.md section 9). Measured on the tablet: the
// prime cluster under 8 frame-paced processes (~15 of each 16.7 ms busy, 300 s) sat at 95-104 C (median 97.7 C, 93 % of the 200 ms
// samples at/over 95 C, 65 % at/over 97 C) with the limit dithering over 2246-2841 MHz and ~58 ladder steps/s each way (17.6k down,
// 17.6k up: every 10 ms poll a step). Mechanism: the hotspot answers a one-rung step within a poll (tens of ms, ~200 C/s at onset),
// so each step down reads as "falling" at the next poll and the over-trip falling rule lifted it back: over the trip the ladder had
// no net pull (down on rising = up on falling), only the +5 C backstop and the under-trip lift bias bounded it, and the level sat
// wherever the dither left it between 95 and 100 C.
// Plant per zone of c1 (4 cpu-1-* zones at their 95 C trips, through the Monitor and clusterThermal, the per-zone ladder bound,
// the 10 ms hotspot poll): T = B(t) + F + offset + N. B open loop from the trace: each sample's hot_dC minus the fast part its
// now_mhz explains, averaged over +-2.5 s (the 200 ms samples' swings are the dither, uncorrelated with the limit: r = 0.05). F
// first order (tau) toward gain x 27.5 C x 0.9 x (f / 4320)^2.5, f = the request capped by the limit. N white, sd `white`. The
// calibrated points (tau 5-10 ms, white 0.1 C, gain 1-2) reproduce the measurement with the pre-change ladder (old ladder replay,
// the same file built against 9eb3c6421's Governor.h: median 98.1 C, >= 95 C 94-97 %, >= 97 C 80-92 %, 47-50 steps/s each way,
// mean 2676-2715 MHz). The open-loop B does not credit a deeper throttle with less slow heat, so the hot side is favoured.
struct HeavyStats {
  unsigned dn = 0, up = 0, polls = 0, overTrip = 0, overTrip2 = 0;
  int32_t peak = -100000, peakSettled = -100000, median = 0;
  double meanMhz = 0;
};
struct HeavyReplay {
  ZoneModel model;
  ZoneReadings zones;
  Governor g;
  ClusterTrips trips = cpuJunctionTrips({}, 95, true, 0);
  uint32_t rng = 0x5eed2084u;
  double fast = 0, gain = 2.0, white = 0.1, tauS = 0.01;
  unsigned pollMs = 10;
  int32_t trip = kTrip;      // the trip the counts are taken against
  uint32_t leaveMs = 0;      // 0: never; else the 105 C state ends here (runLeave)
  // The heat the package stores from this cluster's clock (0: B is open loop, as in 3i): first order toward slowGain x 27.5 C x 0.9 x
  // (f / 4320)^2.5, B less its value at the trace's mean clock, so that the trace is met at that clock.
  double slowGain = 0, slowTauS = 1, slow = 0;
  uint32_t hist[400] = {};   // poll counts by the hottest zone, 70.0 .. 109.9 C
  static constexpr unsigned kLoadStartMs = 10200, kLoadEndMs = 310000, kSettledMs = 12200, kN = sizeof kHeavyS84 / sizeof kHeavyS84[0];

  static bool loaded(uint32_t ms) { return ms >= kLoadStartMs && ms < kLoadEndMs; }
  double rawBase(unsigned i) const
  {
    const HeavySample &w = kHeavyS84[i];
    return double(w.hotDeci) / 10.0 - gain * fastTarget(loaded(w.ms) ? 0.9 : 0.1, uint32_t(w.nowMhz) * 1000u);
  }
  double baseAt(unsigned i) const   // +-12 samples (+-2.5 s), not across the load's start or end
  {
    const bool load = loaded(kHeavyS84[i].ms);
    double sum = 0;
    unsigned cnt = 0;
    for (unsigned j = i >= 12 ? i - 12 : 0; j < kN && j <= i + 12; ++j)
      if (loaded(kHeavyS84[j].ms) == load) {
        sum += rawBase(j);
        ++cnt;
      }
    return sum / double(cnt);
  }
  double gauss()   // Irwin-Hall, unit sd
  {
    double u = 0;
    for (int k = 0; k < 12; ++k) {
      rng = rng * 1664525u + 1013904223u;
      u += double(rng >> 8) / 16777216.0;
    }
    return u - 6.0;
  }
  // The limit of every poll in the window from watchMs, and the fastest level whose steady reading at that moment is under 95 C.
  static constexpr unsigned kWatchMs = 12000;
  static constexpr double kTraceMeanKhz = 2550000;
  uint32_t watchMs = 0;
  std::vector<uint8_t> limits, fits;
  double slowRef() const { return slowGain * fastTarget(0.9, uint32_t(kTraceMeanKhz)); }
  [[gnu::noinline]] void dip(uint32_t ms, uint32_t khz, bool load, double base)
  {
    if (slowGain > 0) slow += (1.0 - std::exp(-double(pollMs) / 1000.0 / slowTauS)) * (slowGain * fastTarget(load ? 0.9 : 0.1, khz) - slow);
    if (ms < watchMs || ms >= watchMs + kWatchMs) return;
    unsigned fit = 0;
    while (fit < kTop && base + gain * fastTarget(0.9, kPrime[fit + 1]) < double(kTrip) / 10.0) ++fit;
    limits.push_back(uint8_t(g.limit()));   // after the poll before this one
    fits.push_back(uint8_t(fit));
  }
  [[gnu::noinline]] HeavyStats run()
  {
    HeavyStats st;
    initPrime(g);
    g.bindZones(&zones);
    const Controller &k = kMap[1];
    const double alpha = 1.0 - std::exp(-double(pollMs) / 1000.0 / tauS);
    uint64_t sumKhz = 0, ms = 0;
    double b0 = baseAt(0);
    for (unsigned i = 0; i + 1 < kN; ++i) {
      const HeavySample &w = kHeavyS84[i], &nx = kHeavyS84[i + 1];
      const unsigned polls = (nx.ms - w.ms) / pollMs;
      const bool load = loaded(w.ms) || loaded(nx.ms);
      const double b1 = baseAt(i + 1);
      for (unsigned j = 0; j < polls; ++j, ms += pollMs) {
        const double base = b0 + (b1 - b0) * double(j) / double(polls) + (slowGain > 0 ? slow - slowRef() : 0.0);
        if (leaveMs && ms == leaveMs) trips = cpuJunctionTrips({}, 95, true, 0);   // this pass's trips
        const uint32_t khz = kPrime[load ? g.limit() : (g.limit() < 8u ? g.limit() : 8u)];
        fast += alpha * (gain * fastTarget(load ? 0.9 : 0.1, khz) - fast);
        for (unsigned z = 0; z < 4; ++z) {
          const int32_t d = int32_t(std::lround((base + fast + (load ? white * gauss() : 0.0)) * 10.0)) + kZoneOffsetDeci[z];
          model.words[1][k.cpuFirst + z] = kStatusValid | uint32_t(d & 0xfff);
        }
        model.monitor.poll(model.io());
        const ThermalInput in = clusterThermal(model.monitor, 1, trips, false, &zones);
        const unsigned dn0 = g.ladderDown(), up0 = g.ladderUp();
        g.thermal(in, ms);
        if (watchMs) dip(uint32_t(ms), khz, load, base);
        if (!loaded(uint32_t(ms))) continue;
        ++st.polls;
        st.dn += g.ladderDown() - dn0;
        st.up += g.ladderUp() - up0;
        sumKhz += kPrime[g.limit()];
        const int32_t h = in.hottestDeci;
        if (h > st.peak) st.peak = h;
        if (ms >= kSettledMs && h > st.peakSettled) st.peakSettled = h;
        if (h >= trip) ++st.overTrip;
        if (h >= trip + 20) ++st.overTrip2;
        ++hist[h < 700 ? 0 : h > 1099 ? 399 : h - 700];
      }
      b0 = b1;
    }
    unsigned acc = 0;
    for (unsigned bin = 0; bin < 400; ++bin) {
      acc += hist[bin];
      if (acc * 2 >= st.polls) {
        st.median = int32_t(bin) + 700;
        break;
      }
    }
    st.meanMhz = double(sumKhz) / double(st.polls) / 1000.0;
    return st;
  }
};

[[gnu::noinline]] static HeavyStats runHeavyReplay(double tauS, double gain, double white)
{
  auto r = std::make_unique<HeavyReplay>();
  r->tauS = tauS;
  r->gain = gain;
  r->white = white;
  return r->run();
}

[[gnu::noinline]] static void testHeavyReplay()
{
  unsigned traceOver = 0, traceOver2 = 0, traceN = 0;
  int32_t tracePeak = 0;
  for (const HeavySample &w : kHeavyS84)
    if (HeavyReplay::loaded(w.ms)) {
      ++traceN;
      traceOver += w.hotDeci >= kTrip;
      traceOver2 += w.hotDeci >= kTrip + 20;
      tracePeak = w.hotDeci > tracePeak ? w.hotDeci : tracePeak;
    }
  const double traceShare2 = double(traceOver2) / double(traceN);
  std::printf("stepwise 3i trace (pad2 s84 heavy, c1, %u samples): >= 95 C %.0f %%, >= 97 C %.0f %%, peak %d.%d C\n", traceN,
              100.0 * traceOver / traceN, 100.0 * traceShare2, tracePeak / 10, tracePeak % 10);
  CHECK(traceN > 1400 && traceShare2 > 0.6 && tracePeak == 1038);
  struct Point { double tau, gain, white; };
  for (const Point pt : {Point{0.01, 2.0, 0.1}, Point{0.005, 1.0, 0.1}, Point{0.01, 1.0, 0.3}, Point{0.005, 2.0, 0.3}}) {
    const HeavyStats s = runHeavyReplay(pt.tau, pt.gain, pt.white);
    const double secs = double(s.polls) * 0.010, share2 = double(s.overTrip2) / double(s.polls);
    std::printf("stepwise 3i heavy (tau %.0f ms, gain x%.0f, noise sd %.1f C): median %d.%d C, >= 95 C %.0f %%, >= 97 C %.1f %%, "
                "peak %d.%d C (after the first 2 s %d.%d C), steps %.0f/s down %.0f/s up, mean %.0f MHz\n", pt.tau * 1000.0,
                pt.gain, pt.white, s.median / 10, s.median % 10, 100.0 * s.overTrip / s.polls, 100.0 * share2, s.peak / 10,
                s.peak % 10, s.peakSettled / 10, s.peakSettled % 10, double(s.dn) / secs, double(s.up) / secs, s.meanMhz);
    // The trip holds: the median at the trip, time at/over trip + 2 C down >= 80 % (against the measured trace and the old
    // ladder's replay, 80-92 %), the settled peak within trip + 5 C (the backstop) and the step rate below the measured ~58/s.
    CHECK(s.median <= kTrip && s.median >= kTrip - 15);
    CHECK(share2 <= 0.2 * traceShare2 && share2 <= 0.05);
    CHECK(s.peakSettled < kTrip + 50);
    CHECK(double(s.dn) / secs < 45.0 && double(s.up) / secs < 45.0);
    CHECK(s.meanMhz >= 1900.0);
  }
  // The calibrated point's settled peak within trip + 3 C (the coordinator's target), the onset spike aside.
  const HeavyStats cal = runHeavyReplay(0.01, 2.0, 0.1);
  CHECK(cal.peakSettled <= kTrip + 30);
}

// 3j. The same load at the 105 C trip of the cool state (Envelope.h JunctionEnvelope), then the 105 -> 95 C transition: a condition
// leaves with the die at 105 C. The backstop (trip + 5 C on any trend) takes one level per 5 ms poll until the die is under 100 C,
// and the ladder holds until it is under 95 C. Against the same replay with the 95 C trip throughout, from the transition:
//   dip         until the 100 ms mean clock is back within 3 % of that replay's at the same moment, and the lowest such ratio;
//   undershoot  the time in the first 3 s with the limit under the fastest level that would hold 95 C at that moment, less the
//               same time in the 95 C replay: what the ladder itself loses, not the stored heat.
// The stored heat (HeavyReplay slowGain) from the trace: B rises 6 to 12 C in the first 4 s of the load and falls 10 C in the 3 s
// after it, all eight cores together, a gain of at most about 1.5 at 1 to 2 s.
struct Dip {
  unsigned ms = 0, undershootMs = 0;
  uint8_t lowest = 15;
  double depth = 1;
};
struct SlowHeat { double gain, tauS; };
struct Point { double tau, gain, white; };
constexpr Point kPoints[] = {{0.01, 2.0, 0.1}, {0.005, 1.0, 0.1}, {0.01, 1.0, 0.3}, {0.005, 2.0, 0.3}};

[[gnu::noinline]] static std::unique_ptr<HeavyReplay> runWatched(const Point &pt, const SlowHeat &sh, uint32_t atMs, bool leave)
{
  auto r = std::make_unique<HeavyReplay>();
  r->tauS = pt.tau, r->gain = pt.gain, r->white = pt.white, r->slowGain = sh.gain, r->slowTauS = sh.tauS;
  r->pollMs = kPollMs, r->watchMs = atMs;
  if (leave) r->trips = cpuJunctionTrips({}, perf::kMaxJunctionC, true, 0), r->leaveMs = atMs;
  r->run();
  return r;
}

[[gnu::noinline]] static Dip runLeave(const Point &pt, const SlowHeat &sh, uint32_t atMs)
{
  const auto cool = runWatched(pt, sh, atMs, true), ref = runWatched(pt, sh, atMs, false);
  Dip d;
  constexpr unsigned kMean = 100 / kPollMs, second = 1000 / kPollMs;
  double a = 0, b = 0;
  for (unsigned i = 1; i < cool->limits.size() && !d.ms; ++i) {   // [0] is the decision before the transition
    a += kPrime[cool->limits[i]], b += kPrime[ref->limits[i]];
    if (i > kMean) a -= kPrime[cool->limits[i - kMean]], b -= kPrime[ref->limits[i - kMean]];
    d.lowest = std::min(d.lowest, cool->limits[i]);
    if (i < kMean) continue;
    d.depth = std::min(d.depth, a / b);
    if (d.depth < 0.97 && a >= 0.97 * b) d.ms = i * unsigned(kPollMs);
    if (i == second && d.depth >= 0.97) break;                     // it never was under it
    if (i + 1 == cool->limits.size()) d.ms = HeavyReplay::kWatchMs;
  }
  int lost = 0;
  for (unsigned i = 1; i <= 3 * second; ++i) lost += int(cool->limits[i] < cool->fits[i]) - int(ref->limits[i] < ref->fits[i]);
  d.undershootMs = lost > 0 ? unsigned(lost) * unsigned(kPollMs) : 0;
  return d;
}

[[gnu::noinline]] static void testCoolTripHeavy()
{
  for (const Point &pt : kPoints) {
    auto r = std::make_unique<HeavyReplay>();
    r->tauS = pt.tau, r->gain = pt.gain, r->white = pt.white, r->pollMs = kPollMs;
    r->trips = cpuJunctionTrips({}, perf::kMaxJunctionC, true, 0);
    r->trip = 1050;
    const HeavyStats s = r->run();
    const double share2 = double(s.overTrip2) / double(s.polls);
    std::printf("stepwise 3j 105 C (tau %.0f ms, gain x%.0f, noise sd %.1f C): median %d.%d C, >= 107 C %.1f %%, peak %d.%d C (after "
                "the first 2 s %d.%d C), mean %.0f MHz\n", pt.tau * 1000.0, pt.gain, pt.white, s.median / 10, s.median % 10,
                100.0 * share2, s.peak / 10, s.peak % 10, s.peakSettled / 10, s.peakSettled % 10, s.meanMhz);
    CHECK(s.median <= 1050 && s.peak < 1100 && share2 <= 0.05);   // the trip holds, the backstop (110 C) and the cut stay unreached
  }
}

struct DipSum {
  unsigned worst = 0, sum = 0, over = 0, under = 0, worstUnder = 0, n = 0;
  uint8_t lowest = 15;
  double depth = 0, deepest = 1;

  [[gnu::noinline]] void add(const Dip &d)
  {
    worst = std::max(worst, d.ms), sum += d.ms, over += d.ms > 500, ++n;
    under += d.undershootMs, worstUnder = std::max(worstUnder, d.undershootMs);
    lowest = std::min(lowest, d.lowest), depth += d.depth, deepest = std::min(deepest, d.depth);
  }
  [[gnu::noinline]] void print(const SlowHeat &sh) const
  {
    std::printf("stepwise 3j leave 105 -> 95 C (stored heat x%.1f, %.0f s; %u transitions): dip mean %u max %u ms, %u over 500 ms; 100 ms "
                "mean clock down to %.0f %% (mean), %.0f %% (worst) of the 95 C replay, lowest level %u MHz; undershoot mean %u max %u "
                "ms\n", sh.gain, sh.tauS, n, sum / n, worst, over, 100.0 * depth / n, 100.0 * deepest, kPrime[lowest] / 1000, under / n,
                worstUnder);
  }
};

[[gnu::noinline]] static void testCoolTripLeave()
{
  static constexpr SlowHeat kStored[] = {{0, 1}, {0.5, 1}, {0.5, 2}, {1, 1}, {1, 2}, {1.5, 1}, {1.5, 2}};
  for (const SlowHeat &sh : kStored) {
    DipSum sum;
    for (const Point &pt : kPoints)
      for (uint32_t at = 60000; at < 290000; at += 45000) sum.add(runLeave(pt, sh, at));
    sum.print(sh);
    // The ladder's own loss stays short whatever the stored heat; without stored heat the whole dip does. The rest of the dip is the
    // die shedding what it stored at 105 C, which any controller that holds 95 C pays (docs/drivers/thermal.md section 16).
    CHECK(sum.worstUnder <= 500 && sum.under / sum.n <= 150);
    CHECK(sh.gain > 0 || !sum.over);
  }
}

int main()
{
  testUiBurst();
  testMonotonicRise();
  testHeatSoak();
  testBandHold();
  testPad1SingleThread();
  testInvalidAndCut();
  testStableOverTrip();
  testPerfClusterTable();
  testWeatherReplay();
  testHeavyReplay();
  testCoolTripHeavy();
  testCoolTripLeave();
  std::printf("stepwise_host: %u of %u checks passed\n", checks - failures, checks);
  return failures ? 1 : 0;
}
