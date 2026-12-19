// SPDX-License-Identifier: GPL-2.0-or-later
// c++ -std=c++20 -O2 -Wall -Wextra -Werror gpu_floor_host.cpp -o /tmp/gpu_floor_host && /tmp/gpu_floor_host
// The GPU-active CPU floor policy (GpuActiveFloor.h) and its interaction with the Governor's ceiling (Governor.h).
// Since 2026-12-20 the floor engages on GPU load, the busy scaled by the GPU clock (busy x current / top), at 85 % of the 100 ms
// window: engage once the window's load mean reaches the threshold, not before and not on a 50 ms burst; release after 500 ms
// below; no flapping on a 90/80 % square wave; no AC hold - on strong AC with an idle GPU the floor stays released (S48 measured
// the idle ac-strong hold at +1559 mW drain); strong AC + GPU load still engages; Low Power never engages; a thermal cap below the
// floor wins; the clock scales the load (nothing at 832 or 900 MHz however busy, 967 MHz and above when saturated).
// Two measured traces then run through the rule and through the rule it replaces, transcribed below (BusyFloor1216: the raw busy
// mean, engage at 40 %): the Geekbench 6 GPU polls of pad2 (93-100 % busy at the top clock inside the scenes) engage as before,
// decision for decision inside every scene; since 2026-12-20 the shipped target is 0 (no CPU floor request on any tick), and the
// target -1 (machdep.piano_cpufreq_gpu_floor_mhz) reproduces the old requests exactly; the Apps grid of pad1 (2.5 s bursts of 62-73 % busy at the top clock, then
// 17-20 %) no longer pins c0 (the old rule engaged in every burst). Each DCVS window closes every 10 ms (pagani-gpu-governor=2)
// and the CPU thread ticks every 5 ms (piano-cpufreq-perf-tick-ms).
// In the tick fixtures each tick is 10 ms and carries its own window: a sample's busyNs is the busy time inside it, and the mean
// divides by the fixed 100 ms window.
#include "../GpuActiveFloor.h"
#include "../../include/PianoGpuLoad.h"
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
int heatGate();

// What the two traces showed, for the PASS line.
struct TraceSummary {uint64_t thenMin, thenMax, nowMin, nowMax; unsigned sceneTicks, edgeTicks, deskThen, deskNow;};
TraceSummary gTrace{};

constexpr uint32_t kTopKhz = 1100000;   // piano's A830 table: GMU level 14, the top clock
constexpr unsigned kWindowMs = 10, kTickMs = 5, kPollWindows = 20;   // a window, a CPU thread tick, a GB6 status poll (0.2 s)
constexpr uint64_t kWindowNs = 10000000ull;   // one DCVS window: 10 ms
unsigned gChecks, gFailed;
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

// Exercise the same GPU producer and CPU consumer as the two kexts, with independently timed closes and polls.
struct FloorFixture : GpuActiveFloor {
  PianoGpuLoadHistory history;
  uint64_t packed = 0;

  void close(uint64_t t, uint64_t span, uint32_t duty, uint32_t khz)
  {
    packed = history.close(t * 1000000, span, span * duty / 1000, khz, kTopKhz).pack(t * 1000000);
  }
  void update(uint64_t t, bool blocked = false) { GpuActiveFloor::update(t, avgPermille(t), blocked); }
  uint32_t avgPermille(uint64_t t) const { return PianoGpuLoad::recent(packed, t).loadPermille; }
  uint32_t busyPermille(uint64_t t) const { return PianoGpuLoad::recent(packed, t).busyPermille; }
};

// One 10 ms window of `duty` permille that ran at `khz`, closed and read at t.
void tick(FloorFixture &f, uint64_t t, uint32_t duty, uint32_t khz = kTopKhz, bool blocked = false)
{
  f.close(t, kWindowNs, duty, khz);
  f.update(t, blocked);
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
  auto now = std::make_unique<FloorFixture>();
  auto then = std::make_unique<BusyFloor1216>();
  Trace trace;
  trace.windows = windows;
  size_t fed = 0;
  bool wasNow = false, wasThen = false;
  const uint64_t totalMs = uint64_t(windows.size()) * kWindowMs;
  for (uint64_t t = kTickMs; t <= totalMs; t += kTickMs) {
    while (fed < windows.size() && (fed + 1) * kWindowMs <= t) {
      const uint64_t closeMs = (fed + 1) * kWindowMs;
      now->close(closeMs, kWindowNs, windows[fed].busyPermille, windows[fed].khz);
      then->sample(closeMs, kWindowNs * windows[fed].busyPermille / 1000);
      ++fed;
    }
    now->update(t);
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
    auto f = std::make_unique<FloorFixture>();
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
    auto edge = std::make_unique<FloorFixture>(), under = std::make_unique<FloorFixture>();
    for (uint64_t t = 0; t <= 300; t += 10) { tick(*edge, t, 850); tick(*under, t, 849); }
    CHECK(edge->on() && edge->engages() == 1 && !under->on() && under->engages() == 0);
  }
  {  // the Apps grid's burst on pad1: 62-73 % busy at the top clock is 62-73 % of the GPU - no engage, however long it lasts
    auto f = std::make_unique<FloorFixture>();
    uint32_t low = 1000, high = 0;
    for (uint64_t t = 0; t <= 20000; t += 10) {
      tick(*f, t, (t / 2500) % 2 ? 170 : 660);
      CHECK(!f->on());
      if (t >= 100) { low = std::min(low, f->avgPermille(t)); high = std::max(high, f->avgPermille(t)); }
    }
    CHECK(f->engages() == 0 && low == 170 && high == 660);
  }
  {  // a 50 ms burst at 100 % duty: 50 ms of load never reaches the 85 ms the window asks for: no engage
    auto f = std::make_unique<FloorFixture>();
    for (uint64_t t = 0; t <= 200; t += 10) { tick(*f, t, t < 50 ? 1000u : 0u); CHECK(!f->on()); }
    CHECK(f->engages() == 0);
  }
  {  // release after 500 ms continuously below the threshold (100 % duty to t=100, idle from t=110: below since 120, release at 620)
    auto f = std::make_unique<FloorFixture>();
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
    auto f = std::make_unique<FloorFixture>();
    int flaps = 0;
    bool prev = false;
    for (uint64_t t = 0; t <= 5000; t += 10) {
      tick(*f, t, (t / 50) % 2 ? 800u : 900u);
      if (f->on() != prev) { ++flaps; prev = f->on(); }
    }
    CHECK(flaps == 1);  // engages once at the threshold, never releases
  }
  {  // Idle leaves the GPU floor released, including on AC: the policy takes GPU load as its only activity input.
    auto f = std::make_unique<FloorFixture>();
    f->update(1000);
    CHECK(!f->on() && !f->gpuEngaged() && f->reason() == GpuFloorReason::idle);
    for (uint64_t t = 1000; t <= 3000; t += 10) { tick(*f, t, 0); }
    CHECK(!f->on() && f->engages() == 0);
    for (uint64_t t = 3010; t <= 3100; t += 10) tick(*f, t, 950);
    CHECK(f->on() && f->gpuEngaged() && f->reason() == GpuFloorReason::gpu);
    uint64_t releasedAt = 0;
    for (uint64_t t = 3110; t <= 3700 && !releasedAt; t += 10) {
      tick(*f, t, 0);
      if (!f->on()) releasedAt = t;
    }
    CHECK(releasedAt && releasedAt - 3110 >= 500);
    CHECK(f->reason() == GpuFloorReason::idle && f->engages() == 1 && f->releases() == 1);
  }
  {  // Low Power (blocked) never engages and drops an engaged floor at once
    auto f = std::make_unique<FloorFixture>();
    for (uint64_t t = 0; t <= 100; t += 10) tick(*f, t, 1000);
    CHECK(f->on() && f->engages() == 1);
    f->update(110, true);
    CHECK(!f->on());
    for (uint64_t t = 110; t <= 2000; t += 10) { tick(*f, t, 1000, kTopKhz, true); }
    CHECK(!f->on() && f->reason() == GpuFloorReason::idle && f->engages() == 1);
  }
  {  // counters move; reinitializing the history and the policy clears both
    auto f = std::make_unique<FloorFixture>();
    for (uint64_t t = 0; t <= 100; t += 10) tick(*f, t, 1000);
    CHECK(f->engages() == 1);
    for (uint64_t t = 110; t <= 620; t += 10) { tick(*f, t, 0); }
    CHECK(!f->on() && f->engages() == 1 && f->releases() == 1);
    f->history.reset();
    f->packed = 0;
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
      auto f = std::make_unique<FloorFixture>();
      for (uint64_t t = 0; t <= 80; t += 10) { tick(*f, t, 1000, level.khz); CHECK(!f->on()); }   // the window fills first
      tick(*f, 90, 1000, level.khz);
      CHECK(!f->on() || level.engages);   // nine windows hold 85 ms of load from 94 % of the top clock up
      for (uint64_t t = 100; t <= 2000; t += 10) { tick(*f, t, 1000, level.khz); CHECK(f->on() == level.engages); }
      CHECK(f->engages() == (level.engages ? 1u : 0u) && f->busyPermille(2000) == 1000 && f->avgPermille(2000) == level.load);
    }
  }
  {  // GPU windows and CPU polls have independent cadences.
    auto f = std::make_unique<FloorFixture>();
    CHECK(f->avgPermille(0) == 0 && f->busyPermille(0) == 0);
    for (uint64_t t = 10; t <= 150; t += 10) {
      f->close(t, kWindowNs, 980, kTopKhz);
      if (t % 50 == 0) {
        f->update(t);
        CHECK(f->on() == (t >= 100));
      }
    }
    const auto slowPoll = f->avgPermille(150);
    CHECK(slowPoll == 980 && f->avgPermille(151) == 980);
    CHECK(f->avgPermille(250) == 0 && f->busyPermille(250) == 0);
    f->update(250);
    f->update(749);
    CHECK(f->on());
    f->update(750);
    CHECK(!f->on() && f->engages() == 1 && f->releases() == 1);
    std::printf("50 ms CPU polls with 10 ms GPU closes: %u permille (latest-window polling would contribute 196)\n", slowPoll);
  }
  {  // Seven 16 ms windows overlap the trailing 100 ms. Including all seven would report 89.6% on an 80% workload.
    auto f = std::make_unique<FloorFixture>();
    for (uint64_t t = 16; t <= 320; t += 16) {
      f->close(t, 16000000, 800, kTopKhz);
      f->update(t);
      CHECK(!f->on());
    }
    CHECK(f->avgPermille(320) == 800 && f->busyPermille(320) == 800);
    std::printf("16 ms windows at 80%% duty: trailing mean %u permille (896 without clipping)\n", f->avgPermille(320));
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
    /* Since 2026-12-20 (Step 81) the shipped target is 0: the engagement above no longer reaches the governor and no tick of the
     * benchmark asks a CPU floor; with machdep.piano_cpufreq_gpu_floor_mhz = -1 every tick asks exactly the levels it asked before
     * (3532 / 3513 MHz while engaged, nothing while released), so the A/B on the tablet compares the old rule with the new default. */
    for (size_t i = tickAt(startMs + kTickMs); i <= tickAt(s.gapLast * kWindowMs); ++i) {
      CHECK(gpuFloorRequestMhz(gb.nowOn[i], true, kGpuFloorShippedMhz, 3532) == 0 &&
            gpuFloorRequestMhz(gb.nowOn[i], true, kGpuFloorShippedMhz, 3513) == 0);
      CHECK(gpuFloorRequestMhz(gb.nowOn[i], true, kGpuFloorLegacy, 3532) == (gb.nowOn[i] ? 3532u : 0u) &&
            gpuFloorRequestMhz(gb.nowOn[i], true, kGpuFloorLegacy, 3513) == (gb.nowOn[i] ? 3513u : 0u));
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

namespace {
// The heat gate (GpuFloorHeatGate, smooth-1220 round 2). Fixtures at piano's defaults (hot 105 C: gate-open 90 C, gate-end
// 100 C), then pad1's measured Weather run on Step 80 (r2c/default-s.txt: c0's hottest zone and the floor state every 0.5 s;
// the floor was on in 38 of 50 samples, 33 of them with the zone at or above 100 C).
int heatGate()
{
  constexpr int32_t open = 900, end = 1000;
  {
    GpuFloorHeatGate g;
    CHECK(g.allow(true, 450, open, end));           // a cool cluster: the floor may engage
    CHECK(g.allow(true, 999, open, end));           // just below gate-end
    CHECK(!g.allow(true, 1000, open, end));         // gate-end closes it
    CHECK(!g.allow(true, 950, open, end));          // between the two: stays closed (no flapping at 100 C)
    CHECK(!g.allow(true, 900, open, end));          // at gate-open: still closed
    CHECK(g.allow(true, 899, open, end));           // below gate-open: open again
    CHECK(!g.allow(false, 450, open, end));         // no valid reading counts as hot
    CHECK(!g.allow(true, 950, open, end));
    CHECK(g.closes() == 2);
  }
  // the run-time target (machdep.piano_cpufreq_gpu_floor_mhz): default = boot level, 0 off, N below the boot level, never above
  static_assert(gpuFloorTargetMhz(kGpuFloorLegacy, 3532) == 3532 && gpuFloorTargetMhz(0, 3532) == 0);
  static_assert(kGpuFloorShippedMhz == 0 && gpuFloorRequestMhz(true, true, kGpuFloorShippedMhz, 3532) == 0);
  static_assert(gpuFloorRequestMhz(true, false, kGpuFloorLegacy, 3532) == 0 && gpuFloorRequestMhz(false, true, 2227, 3532) == 0);
  static_assert(gpuFloorTargetMhz(2227, 3532) == 2227 && gpuFloorTargetMhz(4320, 3513) == 3513);
  static const int32_t hot[] = {1023,988,988,1023,984,1019,1023,1015,1031,1019,1000,1000,1008,1019,1004,1004,1008,1035,1027,1035,1015,
                                1023,1038,1031,950,915,903,946,892,896,876,984,1000,1027,938,896,888,872,1019,1031,996,1027,1008,1027,
                                1015,1038,1042,1031,1019,930};
  static const uint8_t floorOn[] = {1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,0,0,0,0,0,0,0,1,1,1,0,0,0,0,1,1,1,1,1,1,1,1,1,1,1,0};
  static_assert(sizeof hot / sizeof hot[0] == sizeof floorOn, "one temperature per floor sample");
  GpuFloorHeatGate g;
  unsigned before = 0, after = 0, hotOn = 0;
  for (size_t i = 0; i < sizeof floorOn; ++i) {
    const bool cool = g.allow(true, hot[i], open, end);
    before += floorOn[i];
    after += floorOn[i] && cool;
    hotOn += floorOn[i] && hot[i] >= end;
  }
  CHECK(before == 38 && hotOn == 33);
  // The gate closes at the first sample (102.3 C) and opens again only once the zone is below 90 C (index 28: 89.2 C); the floor's
  // next engagement there (indices 31-33) is the only one it lets through, and it closes on 100.0 C at index 32.
  CHECK(after == 1);
  std::printf("heat gate: Weather (pad1 Step 80) floor-on samples %u -> %u, %u of them at or above gate-end\n", before, after, hotOn);
  return 0;
}
}  // namespace

int main()
{
  int bad = fixtures();
  bad |= traces();
  bad |= desktopTrace();
  bad |= heatGate();
  if (bad || gFailed) {
    std::printf("FAIL: GPU-active CPU floor: %u failed checks (the FAIL lines above, the first eight)\n", gFailed);
    return 1;
  }
  std::printf("PASS: GPU-active CPU floor on GPU load (busy x clock / top, 85 %% of the 100 ms window), shipped target 0 (no request), "
              "-1 = the old requests: %u checks; GB6 trace: %u "
              "workloads, %u scene ticks with the floor on for both rules, the floor on after %llu-%llu ms (the rule of 2026-12-16: "
              "%llu-%llu ms), %u differing ticks, all at workload edges; Apps-grid trace: engaged in %u of 20 bursts on 2026-12-16, "
              "in %u now\n",
              gChecks, kGbWorkloads, gTrace.sceneTicks, (unsigned long long)gTrace.nowMin, (unsigned long long)gTrace.nowMax,
              (unsigned long long)gTrace.thenMin, (unsigned long long)gTrace.thenMax, gTrace.edgeTicks, gTrace.deskThen,
              gTrace.deskNow);
  return 0;
}
