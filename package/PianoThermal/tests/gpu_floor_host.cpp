// SPDX-License-Identifier: GPL-2.0-or-later
// c++ -std=c++20 -O2 -Wall -Wextra -Werror gpu_floor_host.cpp -o /tmp/gpu_floor_host && /tmp/gpu_floor_host
// The GPU-active CPU floor policy (GpuActiveFloor.h) and its interaction with the Governor's ceiling (Governor.h).
// Since 2026-12-20 the floor engages on GPU load, the busy scaled by the GPU clock (busy x current / top), at 85 % of the 100 ms
// window: engage once the window's load mean reaches the threshold, not before and not on a 50 ms burst; release after 500 ms
// below; no flapping on a 90/80 % square wave; no AC hold - on strong AC with an idle GPU the floor stays released (S48 measured
// the idle ac-strong hold at +1559 mW drain); strong AC + GPU load still engages; Low Power never engages; a thermal cap below the
// floor wins; the clock scales the load (nothing at 832 or 900 MHz however busy, 967 MHz and above when saturated).
// Two measured traces then run through the rule and through the rule it replaces, transcribed below (BusyFloor1216: the raw busy
// mean, engage at 40 %): the Geekbench 6 GPU polls of pad2 (93-100 % busy at the top clock inside the scenes) give the same floor
// as before, decision for decision inside every scene; the Apps grid of pad1 (2.5 s bursts of 62-73 % busy at the top clock, then
// 17-20 %) no longer pins c0 (the old rule engaged in every burst). Each DCVS window closes every 10 ms (pagani-gpu-governor=2)
// and the CPU thread ticks every 5 ms (piano-cpufreq-perf-tick-ms).
// In the tick fixtures each tick is 10 ms and carries its own window: a sample's busyNs is the busy time inside it, and the mean
// divides by the fixed 100 ms window.
#include "../GpuActiveFloor.h"
#include "../Governor.h"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <utility>
#include <vector>

using namespace pianothermal;
using namespace pianothermal::perf;

// A failed check is counted and reported (the first eight); the run goes on, so one report shows every group a change broke.
// A failed check the code after it cannot survive (an index) stops the run there.
#define CHECK(cond) do { ++gChecks; if (!(cond)) fail(__FILE__, __LINE__, #cond); } while (0)
#define FATAL(cond) do { if (!(cond)) { fail(__FILE__, __LINE__, #cond); return 1; } } while (0)

namespace {

int fixtures();
int traces();
int desktopTrace();

// What the two traces showed, for the PASS line.
struct TraceSummary {uint64_t thenMin, thenMax, nowMin, nowMax; unsigned sceneTicks, edgeTicks, deskThen, deskNow;};
TraceSummary gTrace{};

constexpr uint32_t kTopKhz = 1100000;   // piano's A830 table: GMU level 14, the top clock
constexpr unsigned kWindowMs = 10, kTickMs = 5, kPollWindows = 20;   // a window, a CPU thread tick, a GB6 status poll (0.2 s)
constexpr uint64_t kWindowNs = 10000000ull;   // one DCVS window: 10 ms
unsigned gChecks, gFailed, gFeedErrors;
[[clang::noinline]] void fail(const char *file, int line, const char *what)
{
  ++gFailed;
  if (gFailed <= 8) fprintf(stderr, "FAIL %s:%d %s\n", file, line, what);
}

// The rule as it shipped on 2026-12-16 and ran until 2026-12-20 (GpuActiveFloor.h before the clock scaling), transcribed: the raw
// busy of the windows that closed in the last 100 ms, engaged at 40 %, released after 500 ms below. The oracle for "the decisions
// of today" on a trace.
class BusyFloor1216 {
 public:
  void sample(uint64_t nowMs, uint64_t busyNs)
  {
    if (count_ && nowMs <= at_[(head_ + kRing - 1) % kRing]) return;
    at_[head_] = nowMs;
    busy_[head_] = busyNs;
    head_ = (head_ + 1) % kRing;
    if (count_ < kRing) ++count_;
  }
  void update(uint64_t nowMs, bool blocked)
  {
    if (blocked) { on_ = false; belowSince_ = 0; return; }
    if (mean(nowMs) >= 400) {
      belowSince_ = 0;
      if (!on_) { on_ = true; ++engages_; }
    } else if (!belowSince_) {
      belowSince_ = nowMs;
    } else if (on_ && nowMs - belowSince_ >= 500) {
      on_ = false;
      belowSince_ = 0;
      ++releases_;
    }
  }
  bool on() const { return on_; }
  uint32_t engages() const { return engages_; }
  uint32_t releases() const { return releases_; }

 private:
  uint32_t mean(uint64_t nowMs) const
  {
    const uint64_t cutoff = nowMs > 100 ? nowMs - 100 : 0;
    uint64_t busy = 0;
    for (unsigned i = 0; i < count_; ++i) {
      const unsigned idx = (head_ + kRing - 1 - i) % kRing;
      if (at_[idx] <= cutoff) break;
      busy += busy_[idx];
    }
    const uint64_t avg = busy / 100000u;
    return avg > 1000u ? 1000u : uint32_t(avg);
  }
  static constexpr unsigned kRing = 32;
  uint64_t at_[kRing] = {}, busy_[kRing] = {};
  unsigned head_ = 0, count_ = 0;
  bool on_ = false;
  uint64_t belowSince_ = 0;
  uint32_t engages_ = 0, releases_ = 0;
};

// One tick of the tick fixtures: a 10 ms window of `duty` permille that ran at `khz`, closed at t and seen by the tick at t.
void tick(GpuActiveFloor &f, uint64_t t, uint32_t duty, uint32_t khz = kTopKhz, bool acStrong = false, bool blocked = false)
{
  f.sample(t, kWindowNs * duty / 1000u, khz, kTopKhz);
  f.update(t, acStrong, blocked);
}

struct Window {uint32_t busyPermille; uint32_t khz;};   // one closed DCVS window

// A trace and what the two rules decided on it.
struct Trace {
  std::vector<Window> windows;
  std::vector<bool> nowOn, thenOn;   // per CPU thread tick
  uint32_t nowEngages = 0, nowReleases = 0, thenEngages = 0, thenReleases = 0;
};

// The DCVS windows close every kWindowMs; the CPU thread ticks every kTickMs and feeds each closed window at its first tick.
Trace replay(const std::vector<Window> &windows)
{
  auto now = std::make_unique<GpuActiveFloor>();
  auto then = std::make_unique<BusyFloor1216>();
  Trace trace;
  trace.windows = windows;
  size_t fed = 0;
  bool wasNow = false, wasThen = false;
  const uint64_t totalMs = uint64_t(windows.size()) * kWindowMs;
  for (uint64_t t = kTickMs; t <= totalMs; t += kTickMs) {
    while (fed < windows.size() && (fed + 1) * kWindowMs <= t) {
      // the report of adreno830_dcvs_window: busy permille, close ns, busy ns, the window's clock, the top clock
      const uint64_t report[5] = {windows[fed].busyPermille, (fed + 1) * kWindowMs * 1000000u,
                                  uint64_t(windows[fed].busyPermille) * kWindowMs * 1000u, windows[fed].khz, kTopKhz};
      if (!now->feed(report) || now->feed(report)) ++gFeedErrors;   // fed once: the poll sees the same window again until the next closes
      then->sample((fed + 1) * kWindowMs, report[2]);
      ++fed;
    }
    now->update(t, false, false);
    then->update(t, false);
    if (now->on() != wasNow) { trace.nowEngages += now->on(); trace.nowReleases += !now->on(); wasNow = now->on(); }
    if (then->on() != wasThen) { trace.thenEngages += then->on(); trace.thenReleases += !then->on(); wasThen = then->on(); }
    trace.nowOn.push_back(now->on());
    trace.thenOn.push_back(then->on());
  }
  return trace;
}

void appendWindows(std::vector<Window> &windows, uint32_t busyPermille, size_t count, uint32_t khz = kTopKhz)
{
  windows.insert(windows.end(), count, Window{busyPermille, khz});
}
void appendPolls(std::vector<Window> &windows, uint32_t busyPermille, unsigned polls, uint32_t khz = kTopKhz)
{
  appendWindows(windows, busyPermille, polls * kPollWindows, khz);
}

// A GB6 GPU workload of pad2: its polled onset, the busy inside its scene and its polled tail (REA-gpu-dcvs-subtest-ramp-1216:
// test_a830dcvs.cpp testFpRampResume's table, status polls of 0.2 s at the top clock). The two workloads of that table with an
// onset poll only (Photo Filter 71 %, Feature Matching 83 %) are not in this trace: their in-scene busy was not polled.
struct GbWorkload {const char *name; std::vector<uint32_t> onset; uint32_t inScene; std::vector<uint32_t> tail;};
constexpr unsigned kGbScenePolls = 10, kGbGapPolls = 6;   // 2 s in scene, 1.2 s idle between two workloads
const GbWorkload kGb[] = {
    {"Background Blur", {970, 930, 970, 960, 970}, 970, {}},
    {"Face Tracking", {930}, 930, {780, 810}},
    {"Super Resolution", {700}, 980, {980, 1000, 930, 1000, 960}},
    {"Horizon Detection", {1000, 960}, 980, {}},
    {"Video Filter", {520, 610, 940}, 940, {830}},
    {"RAW", {1000}, 1000, {810}},
    {"Path Tracer", {930, 1000, 1000, 960}, 980, {850, 1000}},
    {"Particle Physics", {930}, 960, {1000}},
    {"Fluid Simulation", {1000}, 1000, {}},
};
constexpr unsigned kGbWorkloads = sizeof kGb / sizeof kGb[0];

// The tick (0-based) at `ms`: tick i is at (i + 1) x kTickMs and has fed every window that closed by then.
size_t tickAt(uint64_t ms) { return ms / kTickMs - 1; }

[[clang::noinline]] int fixtures()   // kept out of its caller's frame: the kext recipe guards host frames at 384 bytes
{
  {  // engage once the trailing 100 ms window's load mean reaches the threshold: 90 % duty at the top clock -> at t=100 (t=90: 81 %)
    auto f = std::make_unique<GpuActiveFloor>();
    CHECK(!f->on());
    for (uint64_t t = 0; t <= 90; t += 10) { tick(*f, t, 900); CHECK(!f->on()); }
    CHECK(f->avgPermille(90) == 810 && f->busyPermille(90) == 810);
    tick(*f, 100, 900);
    CHECK(f->on() && f->gpuEngaged() && f->reason() == GpuFloorReason::gpu);
    CHECK(f->avgPermille(100) == 900 && f->busyPermille(100) == 900);
    CHECK(f->engages() == 1 && f->releases() == 0);
    tick(*f, 110, 900);
    CHECK(f->on() && f->engages() == 1);  // stays engaged, does not count again
  }
  {  // the boundary: 85.0 % duty at the top clock engages at t=100, 84.9 % never does
    auto edge = std::make_unique<GpuActiveFloor>(), under = std::make_unique<GpuActiveFloor>();
    for (uint64_t t = 0; t <= 300; t += 10) { tick(*edge, t, 850); tick(*under, t, 849); }
    CHECK(edge->on() && edge->engages() == 1 && !under->on() && under->engages() == 0);
  }
  {  // the Apps grid's burst on pad1: 62-73 % busy at the top clock is 62-73 % of the GPU - no engage, however long it lasts
    auto f = std::make_unique<GpuActiveFloor>();
    uint32_t low = 1000, high = 0;
    for (uint64_t t = 0; t <= 20000; t += 10) {
      tick(*f, t, (t / 2500) % 2 ? 170 : 660);
      CHECK(!f->on());
      if (t >= 100) { low = std::min(low, f->avgPermille(t)); high = std::max(high, f->avgPermille(t)); }
    }
    CHECK(f->engages() == 0 && low == 170 && high == 660);
  }
  {  // a 50 ms burst at 100 % duty: 50 ms of load never reaches the 85 ms the window asks for: no engage
    auto f = std::make_unique<GpuActiveFloor>();
    for (uint64_t t = 0; t <= 200; t += 10) { tick(*f, t, t < 50 ? 1000u : 0u); CHECK(!f->on()); }
    CHECK(f->engages() == 0);
  }
  {  // release after 500 ms continuously below the threshold (100 % duty to t=100, idle from t=110: below since 120, release at 620)
    auto f = std::make_unique<GpuActiveFloor>();
    for (uint64_t t = 0; t <= 100; t += 10) tick(*f, t, 1000);
    CHECK(f->on());
    for (uint64_t t = 110; t <= 620; t += 10) {
      tick(*f, t, 0);
      CHECK(t < 620 ? f->on() : !f->on());
    }
    CHECK(!f->gpuEngaged() && f->reason() == GpuFloorReason::idle);
    CHECK(f->engages() == 1 && f->releases() == 1);
  }
  {  // no flapping on a 90/80 % square wave: the mean touches the threshold, belowSince_ never runs 500 ms
    auto f = std::make_unique<GpuActiveFloor>();
    int flaps = 0;
    bool prev = false;
    for (uint64_t t = 0; t <= 5000; t += 10) {
      tick(*f, t, (t / 50) % 2 ? 800u : 900u);
      if (f->on() != prev) { ++flaps; prev = f->on(); }
    }
    CHECK(flaps == 1);  // engages once at the threshold, never releases
  }
  {  // no AC hold: strong AC with the GPU idle keeps the floor released (the S48 ac-strong hold cost +1559 mW idle); strong AC
     // with the GPU at a benchmark-like load still engages, and a later idle releases after 500 ms
    auto f = std::make_unique<GpuActiveFloor>();
    f->update(1000, true, false);
    CHECK(!f->on() && !f->gpuEngaged() && f->reason() == GpuFloorReason::idle);
    for (uint64_t t = 1000; t <= 3000; t += 10) { tick(*f, t, 0, kTopKhz, true); }
    CHECK(!f->on() && f->engages() == 0);
    for (uint64_t t = 3010; t <= 3100; t += 10) tick(*f, t, 950, kTopKhz, true);
    CHECK(f->on() && f->gpuEngaged() && f->reason() == GpuFloorReason::gpu);
    uint64_t releasedAt = 0;
    for (uint64_t t = 3110; t <= 3700 && !releasedAt; t += 10) {
      tick(*f, t, 0, kTopKhz, true);
      if (!f->on()) releasedAt = t;
    }
    CHECK(releasedAt && releasedAt - 3110 >= 500);
    CHECK(f->reason() == GpuFloorReason::idle && f->engages() == 1 && f->releases() == 1);
  }
  {  // Low Power (blocked) never engages and drops an engaged floor at once
    auto f = std::make_unique<GpuActiveFloor>();
    for (uint64_t t = 0; t <= 100; t += 10) tick(*f, t, 1000);
    CHECK(f->on() && f->engages() == 1);
    f->update(110, false, true);
    CHECK(!f->on());
    for (uint64_t t = 110; t <= 2000; t += 10) { tick(*f, t, 1000, kTopKhz, true, true); }
    CHECK(!f->on() && f->reason() == GpuFloorReason::idle && f->engages() == 1);
  }
  {  // counters move; a timestamp at or before the last fed one is ignored; reset restores
    auto f = std::make_unique<GpuActiveFloor>();
    for (uint64_t t = 0; t <= 100; t += 10) tick(*f, t, 1000);
    CHECK(f->engages() == 1);
    f->sample(50, kWindowNs, kTopKhz, kTopKhz);  // stale: ignored (50 <= 100)
    for (uint64_t t = 110; t <= 620; t += 10) { tick(*f, t, 0); }
    CHECK(!f->on() && f->engages() == 1 && f->releases() == 1);
    f->reset();
    CHECK(!f->on() && f->engages() == 0 && f->releases() == 0 && f->avgPermille(1000) == 0 && f->busyPermille(1000) == 0);
    for (uint64_t t = 10; t <= 100; t += 10) tick(*f, t, 1000);
    CHECK(f->on() && f->engages() == 1);  // usable again after reset
  }
  {  // the clock scales the load: a saturated GPU engages from 967 MHz (88 % of the top) up, never at 900 MHz (82 %) or below;
     // the busy mean stays the raw busy
    struct Level {uint32_t khz; uint32_t load; bool engages;};
    const Level levels[] = {{1100000, 1000, true}, {1050000, 954, true}, {967000, 879, true}, {900000, 818, false},
                            {832000, 756, false}, {734000, 667, false}, {607000, 551, false}, {160000, 145, false}};
    for (const Level &level : levels) {
      auto f = std::make_unique<GpuActiveFloor>();
      for (uint64_t t = 0; t <= 80; t += 10) { tick(*f, t, 1000, level.khz); CHECK(!f->on()); }   // the window fills first
      tick(*f, 90, 1000, level.khz);
      CHECK(!f->on() || level.engages);   // nine windows hold 85 ms of load from 94 % of the top clock up
      for (uint64_t t = 100; t <= 2000; t += 10) { tick(*f, t, 1000, level.khz); CHECK(f->on() == level.engages); }
      CHECK(f->engages() == (level.engages ? 1u : 0u) && f->busyPermille(2000) == 1000 && f->avgPermille(2000) == level.load);
    }
  }
  {  // the report of adreno830_dcvs_window as the kext hands it over: without a timestamp (the GPU driver inert) nothing is
     // fed; a window fed twice counts once; its clock is the fourth word and the top clock the fifth
    auto f = std::make_unique<GpuActiveFloor>();
    const uint64_t none[5] = {};
    CHECK(!f->feed(none));
    uint64_t report[5] = {1000, 0, kWindowNs, kTopKhz, kTopKhz};
    for (uint64_t closeMs = 10; closeMs <= 700; closeMs += 10) {
      report[1] = closeMs * 1000000u;
      report[3] = closeMs > 100 ? 832000 : kTopKhz;   // the first ten windows saturated at the top clock, then at 832 MHz
      CHECK(f->feed(report) && !f->feed(report));
      f->update(closeMs, false, false);
      CHECK(f->on() == (closeMs >= 90 && closeMs < 670));   // on at 90 ms (85 ms of load or more), released 500 ms after the load fell below 85 %
    }
    CHECK(f->engages() == 1 && f->releases() == 1 && f->busyPermille(700) == 1000 && f->avgPermille(700) == 756);
  }
  {  // a thermal cap below the floor wins: enforce() clamps to the ceiling, the floor never lifts past it
    static const uint32_t levels[] = {1000000, 2000000, 3000000, 3532000};
    auto g = std::make_unique<Governor>();
    GovernorConfig cfg{};
    g->init(CpuMode::govern, cfg, levels, 4, 3, 0);
    g->setBoostFloor(3532000);
    CHECK(g->boostFloorKhz() == 3532000);
    ThermalInput in{};
    in.valid = true;
    in.cut = true;
    in.hottestDeci = 11000;
    g->thermal(in, 100);
    CHECK(g->limit() == 0);
    CHECK(g->enforce(PowerSource::external) == 0);  // the critical cut beats the 3532 MHz floor
    in.cut = false;
    in.hotExcessDeci = -500;
    in.hottestDeci = 12000;
    g->thermal(in, 200);
    CHECK(g->limit() == 0);  // rising, tripped: hold
    in.hottestDeci = 7500;
    in.releaseExcessDeci = -100;
    g->thermal(in, 300);
    CHECK(g->limit() == 3);  // falling under the release point: back to top
    CHECK(g->enforce(PowerSource::external) == 3);  // the floor's level is reachable once the cap releases
  }
  return 0;
}

// The two measured traces through the rule and through the rule of 2026-12-16.
[[clang::noinline]] int traces()   // kept out of its caller's frame: the kext recipe guards host frames at 384 bytes
{
  // ---- the benchmark: GB6's GPU workloads on pad2, each after idle, at the top clock from its first window.
  struct Span {const GbWorkload *work; size_t first, inFirst, inLast, gapLast;};
  std::vector<Window> windows;
  std::vector<Span> spans;
  for (const GbWorkload &w : kGb) {
    Span s{&w, windows.size(), 0, 0, 0};
    for (uint32_t poll : w.onset) appendPolls(windows, poll, 1);
    s.inFirst = windows.size();
    appendPolls(windows, w.inScene, kGbScenePolls);
    s.inLast = windows.size();
    for (uint32_t poll : w.tail) appendPolls(windows, poll, 1);
    appendPolls(windows, 0, kGbGapPolls);
    s.gapLast = windows.size();
    spans.push_back(s);
  }
  const auto gbPtr = std::make_unique<Trace>(replay(windows));   // the kext recipe's host fixtures guard frames at 384 bytes
  const Trace &gb = *gbPtr;
  FATAL(gb.nowOn.size() == spans.back().gapLast * kWindowMs / kTickMs);
  std::printf("GB6 GPU trace (windows of 10 ms at the top clock; ms from the workload's first window):\n");
  uint64_t thenMin = UINT64_MAX, thenMax = 0, nowMin = UINT64_MAX, nowMax = 0;
  unsigned sceneTicks = 0, edgeTicks = 0;
  for (const Span &s : spans) {
    const uint64_t startMs = s.first * kWindowMs;
    const auto firstOn = [&](const std::vector<bool> &on) {
      for (size_t i = tickAt(startMs + kTickMs); i < gb.nowOn.size(); ++i)
        if (on[i]) return (i + 1) * kTickMs - startMs;
      return uint64_t(UINT64_MAX);
    };
    const uint64_t thenAt = firstOn(gb.thenOn), nowAt = firstOn(gb.nowOn);
    std::printf("  %-18s floor on after %4llu ms (2026-12-16: %3llu ms)\n", s.work->name, (unsigned long long)nowAt,
                (unsigned long long)thenAt);
    thenMin = std::min(thenMin, thenAt); thenMax = std::max(thenMax, thenAt);
    nowMin = std::min(nowMin, nowAt); nowMax = std::max(nowMax, nowAt);
    /* Inside the scene - from 150 ms into it to its last window - both rules hold the floor on every tick: the same floor as before. */
    for (size_t i = tickAt(s.inFirst * kWindowMs + 150); i <= tickAt(s.inLast * kWindowMs); ++i) {
      CHECK(gb.nowOn[i] && gb.thenOn[i]);
      ++sceneTicks;
    }
    /* Both are released again before the next workload starts, and every tick the two rules disagree on is at an edge of the
     * workload: its onset (the 100 ms window must fill with 85 ms of load where 40 ms of busy did) or after its scene (a tail
     * below the load threshold starts the release earlier than idle starts it for the old rule). The rule is never on where the
     * old one was off. */
    const size_t last = tickAt(s.gapLast * kWindowMs);
    CHECK(!gb.nowOn[last] && !gb.thenOn[last]);
    for (size_t i = tickAt(startMs + kTickMs); i <= last; ++i) {
      if (gb.nowOn[i] == gb.thenOn[i]) continue;
      CHECK(gb.thenOn[i] && !gb.nowOn[i]);
      const uint64_t ms = (i + 1) * kTickMs - startMs;
      const bool atOnset = ms < (s.inFirst - s.first) * kWindowMs + 150;
      const bool afterScene = i > tickAt(s.inLast * kWindowMs);
      CHECK(atOnset || afterScene);
      ++edgeTicks;
    }
  }
  CHECK(gb.nowEngages == kGbWorkloads && gb.nowReleases == kGbWorkloads && gb.thenEngages == kGbWorkloads &&
        gb.thenReleases == kGbWorkloads);
  gTrace.thenMin = thenMin; gTrace.thenMax = thenMax; gTrace.nowMin = nowMin; gTrace.nowMax = nowMax;
  gTrace.sceneTicks = sceneTicks; gTrace.edgeTicks = edgeTicks;
  return 0;
}

// ---- the desktop: the Apps grid open on pad1 (live-1219-apps-s78 s12-dvfs: bursts of 2.5 s at 62.5-72.8 %% busy with the GPU at
// 1,100 MHz, then 16.8-20.2 %%), 20 cycles, through both rules.
[[clang::noinline]] int desktopTrace()   // kept out of its caller's frame: the kext recipe guards host frames at 384 bytes
{
  const uint32_t burst[] = {660, 625, 690, 728, 636}, quiet[] = {168, 202, 169};
  std::vector<Window> grid, lower;
  for (unsigned cycle = 0; cycle < 20; ++cycle) {
    appendWindows(grid, burst[cycle % 5], 250);
    appendWindows(grid, quiet[cycle % 3], 250);
    // the same bursts with the GPU lower inside them (the arm of 2026-12-19 without the display-bound jump: 832-1,050 MHz)
    appendWindows(lower, burst[cycle % 5], 125, 832000);
    appendWindows(lower, burst[cycle % 5], 125, 1050000);
    appendWindows(lower, quiet[cycle % 3], 250, 1050000);
  }
  const Trace desk = replay(grid), arm = replay(lower);
  std::printf("Apps-grid trace (20 bursts): engages/releases %u/%u on 2026-12-16, now %u/%u; bursts at 832-1,050 MHz: %u/%u then, "
              "now %u/%u\n", desk.thenEngages, desk.thenReleases, desk.nowEngages, desk.nowReleases, arm.thenEngages, arm.thenReleases,
              arm.nowEngages, arm.nowReleases);
  CHECK(desk.thenEngages == 20 && desk.thenReleases == 20 && desk.nowEngages == 0 && desk.nowReleases == 0);
  CHECK(arm.thenEngages == 20 && arm.thenReleases == 20 && arm.nowEngages == 0 && arm.nowReleases == 0);
  gTrace.deskThen = desk.thenEngages; gTrace.deskNow = desk.nowEngages;
  return 0;
}

}  // namespace

int main()
{
  int bad = fixtures();
  bad |= traces();
  bad |= desktopTrace();
  CHECK(gFeedErrors == 0);
  if (bad || gFailed) {
    std::printf("FAIL: GPU-active CPU floor: %u failed checks (the FAIL lines above, the first eight)\n", gFailed);
    return 1;
  }
  std::printf("PASS: GPU-active CPU floor on GPU load (busy x clock / top, 85 %% of the 100 ms window): %u checks; GB6 trace: %u "
              "workloads, %u scene ticks with the floor on for both rules, the floor on after %llu-%llu ms (the rule of 2026-12-16: "
              "%llu-%llu ms), %u differing ticks, all at workload edges; Apps-grid trace: engaged in %u of 20 bursts on 2026-12-16, "
              "in %u now\n",
              gChecks, kGbWorkloads, gTrace.sceneTicks, (unsigned long long)gTrace.nowMin, (unsigned long long)gTrace.nowMax,
              (unsigned long long)gTrace.thenMin, (unsigned long long)gTrace.thenMax, gTrace.edgeTicks, gTrace.deskThen,
              gTrace.deskNow);
  return 0;
}
