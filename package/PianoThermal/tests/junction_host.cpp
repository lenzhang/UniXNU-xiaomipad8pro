// SPDX-License-Identifier: BSD-2-Clause-Patent
// A thermal plant replay for the step-wise ladder.
#include "Governor.h"
#include <cstdio>

using namespace pianothermal;

static unsigned checks, failures;
#define CHECK(c) do { ++checks; if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

constexpr uint32_t kOpp[2][16] = {
    {384000, 556800, 748800, 960000, 1152000, 1363200, 1555200, 1785600, 1996800, 2227200, 2400000, 2745600,
     2918400, 3072000, 3321600, 3532800},
    {1017600, 1209600, 1401600, 1689600, 1958400, 2246400, 2438400, 2649600, 2841600, 3072000, 3283200,
     3513600, 3801600, 4089600, 4204800, 4320000},
};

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
  uint32_t cutPolls; // polls at or above the stock critical trip less the margin (115 C)
};
enum class Load : uint8_t { idle, single, all };

static double clusterWatts(unsigned c, uint32_t khz, Load load)
{
  const double v = double(khz) / double(kOpp[c][15]), cube = v * v * v;
  if (load == Load::all) return 9.0 * cube + 0.5;
  if (load == Load::single) return c ? 3.4 * cube + 0.3 : 0.3;
  return 0.2;
}

[[gnu::noinline]] static SimResult simulate(uint32_t pollMs, Load sustained, double startC, uint32_t seconds)
{
  static Governor g[2];
  static Plant p;
  GovernorConfig gc;
  gc.stepMs = 5;
  gc.riseMs = 100;   // the full table's rule
  for (unsigned c = 0; c < 2; ++c) g[c].init(CpuMode::govern, gc, kOpp[c], 16, 15, 15);
  p = {startC, {startC, startC}, {startC, startC}};
  uint64_t sum[2] = {0, 0};
  uint32_t n = 0;
  SimResult r{{0, 0}, {4320, 4320}, 0.0, 0, 0};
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
        level[c] = g[c].limit();
        r.cutPolls += in[c].hottestDeci >= 1150 ? 1u : 0u;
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

// Pad2 Step 3.6.31, two measured single-thread bursts with samples held over their recorded cadence.
[[gnu::noinline]] static void testSwingReplay()
{
  static const int32_t trace[] = {
      637, 934, 965, 841, 977, 845, 749, 903, 741, 845,
      845, 791, 953, 996, 841, 892, 869, 872, 892, 880,
      977, 845, 911, 876, 892, 880, 892, 907, 841, 884,
      899, 965, 876, 884, 892, 884, 957, 934, 892, 892,
      417, 776, 845, 876, 907, 888, 942, 648, 641, 753,
      896, 880, 953, 911, 946, 923, 938, 911, 926, 919,
      729, 888, 934, 919, 919, 857, 942, 934, 807, 938,
      923, 938, 799, 768, 923, 938, 926, 950, 926, 950,
      853, 911, 953, 957, 880, 861, 950, 953, 764, 845,
      865, 919, 884, 961, 841, 853, 942, 772, 884, 892,
  };
  static Governor g;
  g.init(CpuMode::govern, {}, kOpp[1], 16, 15, 15);
  uint64_t now = 0;
  int32_t last = trace[0];
  for (int32_t t : trace) {
    for (unsigned i = 0; i < 103; ++i, now += 5) {
      const unsigned before = g.limit();
      g.thermal({true, t - 950, t - 870, false, t}, now);
      CHECK(g.limit() + 1 >= before);
      if (t >= 950) CHECK(g.limit() < 15 && g.limit() <= before);
      if (t < 870 && t < last) CHECK(g.limit() == 15 && !g.ladderTripped());
      last = t;
    }
  }
  CHECK(g.ladderDown() > 0 && g.ladderUp() > 0 && g.ladderClears() > 0);
}

int main()
{
  testSwingReplay();
  const double slope = kJunctionCPerW[1] * clusterWatts(1, kOpp[1][15], Load::all) / kJunctionTauS;
  CHECK(slope >= 180.0 && slope <= 240.0);
  const SimResult ladder = simulate(5, Load::all, 72.0, 60);
  std::printf("junction plant, 8 cores, 5 ms: Prime mean %u min %u MHz, %u ms at <= 1689.6 MHz, peak %.1f C\n",
              ladder.meanMhz[1], ladder.minMhz[1], ladder.lowMs, ladder.peak);
  CHECK(ladder.meanMhz[1] >= 2400 && ladder.lowMs < 25000);
  CHECK(ladder.peak < 104.5 && ladder.cutPolls == 0);
  constexpr uint32_t pollPeriods[] = {5, 100};
  for (uint32_t poll : pollPeriods) {
    const SimResult one = simulate(poll, Load::single, 62.0, 30);
    CHECK(one.peak > 79.0 && one.peak < 90.0 && one.minMhz[1] == 4320 && one.meanMhz[1] == 4320);
  }
  std::printf("junction_host: %u checks, %u failures\n", checks, failures);
  return failures ? 1 : 0;
}
