// SPDX-License-Identifier: GPL-2.0-or-later
// Host tests of Governor::thermal's step_wise CPU junction ladder: trend-gated stepping per fast poll, tripped state and
// hysteresis release, +5 C backstop, UI burst, monotonic ramp, MC heat soak (normal and adversarial noise), band hold,
// pad1 single-thread plateau (with and without overshoot), invalid/cut recovery, stable hold, and ladder telemetry counters.
#include "Cluster.h"
#include <cmath>
#include <cstdio>
#include <memory>
#include "pad1_weather_s83.inc"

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
    g.thermal(reading(d, release), ms);
    CHECK(g.limit() + 1 >= p3Start && g.limit() <= p3Start + 1);
    CHECK(g.limit() <= kTop - 1 && g.ladderTripped());
    if (g.limit() < p3Min) p3Min = g.limit();
    if (g.limit() > p3Max) p3Max = g.limit();
  }
  const unsigned p3End = g.limit();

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
// Also verifies resetCooling() preserves limit/tripped and setProportionalJunction(false) handoff.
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
  // Falling over trip under backstop (98.0 -> 97.5) -> row 6 steps up toward top-1.
  CHECK(g.thermal(reading(980), 40) && g.limit() == 1 && g.ladderUp() == 3);
  CHECK(g.thermal(reading(975), 45) && g.limit() == 2 && g.ladderUp() == 4);
  // Falling under release -> clears to top.
  CHECK(g.thermal(reading(860), 50) && g.limit() == kTop && !g.ladderTripped() && g.ladderClears() == 2);

  // setProportionalJunction(false) handoff: tripped = (limit < top) and unknown previous reading.
  initPrime(g);
  g.setProportionalJunction(true);
  g.thermal(reading(1020), 0);  // proportional cuts below top
  const unsigned propLim = g.limit();
  CHECK(propLim < kTop);
  g.setProportionalJunction(false);
  CHECK(g.ladderTripped() && g.limit() == propLim);
  CHECK(!g.thermal(reading(900), 5) && g.limit() == propLim);  // unknown trend in band -> hold
  CHECK(g.thermal(reading(895), 10) && g.limit() == propLim + 1);  // falling -> up 1
  g.setProportionalJunction(true);
  g.thermal(reading(700), 5000);  // fresh proportional reset -> top
  CHECK(g.limit() == kTop);
  g.setProportionalJunction(false);
  CHECK(!g.ladderTripped() && g.limit() == kTop);
  CHECK(g.thermal(reading(950), 5005) && g.limit() == kTop - 1 && g.ladderTripped());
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
  // Falling to 99.9 C (< backstop) now steps up toward top-1.
  CHECK(g.thermal(reading(999), 620) && g.limit() == 10 && g.ladderUp() == 1);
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
  CHECK(g.thermal(reading(955), 20) && g.limit() == 14 && g.ladderUp() == 1);
  CHECK(!g.thermal(reading(950), 25) && g.limit() == 14);  // capped at top-1 at/over trip
  CHECK(g.thermal(reading(940), 30) && g.limit() == 15 && g.ladderUp() == 2 && g.ladderTripped());
  CHECK(!g.thermal(reading(865), 35) && g.limit() == 15 && !g.ladderTripped() && g.ladderClears() == 1);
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
  // (1) the old single series reproduces the trace's dither: as many lifts as drops, hundreds of reversals, ~99 C.
  CHECK(old.dn >= 300 && old.up >= 300 && old.reversals >= 400 && old.peak >= 985 && old.sustainedPeak >= 985);
  // Per zone: no lift while a zone at/over its trip is not falling; the sustained load held at the trip + one poll's rise
  // (<= 96.0 C); the burst peaks (one level per 5 ms poll against a ~0.5 C/poll climb) and the time over the trip lower.
  CHECK(now.holdBroken == 0 && old.holdBroken > 0 && now.overTripAtTop == 0 && old.overTripAtTop == 0);
  CHECK(now.sustainedPeak <= 960 && now.peak <= 970 && now.peak + 20 <= old.peak);
  CHECK(now.msOverTrip <= 0.8 * old.msOverTrip);
  // (3) releases only with every zone under its trip and every tripped zone under 87 C; no trip / release cycling (no re-trip
  // within 1 s of a release); no more releases than the old ladder.
  CHECK(now.badReleases == 0 && now.retripsWithin1s == 0 && now.clr <= old.clr);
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
  std::printf("stepwise_host: %u of %u checks passed\n", checks - failures, checks);
  return failures ? 1 : 0;
}
