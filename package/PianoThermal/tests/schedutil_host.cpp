// SPDX-License-Identifier: BSD-2-Clause-Patent
// Drive the actual callback entry points with a deterministic clock and
// memory-backed FastChannels. No scheduler or physical MMIO is needed.
#include "Governor.h"
#include "Schedutil.h"
#include "pad1_weather_s83.inc"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <thread>

using namespace pianothermal;
namespace {
unsigned checks;
#define CHECK(x) do { ++checks; if (!(x)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #x); std::abort(); } } while (0)

constexpr unsigned kMaxCpus = 8, kDomains = 2;
constexpr unsigned PERFCONTROL_CLASS_IDLE = 1, PERFCONTROL_CLASS_BACKGROUND = 4, PERFCONTROL_CLASS_UTILITY = 5;
constexpr unsigned PERFCONTROL_CLASS_USER_INITIATED = 7;
constexpr unsigned SCHED_PERFCONTROL_CALLBACKS_VERSION_5 = 5;
enum perfcontrol_event { CONTEXT_SWITCH, QUANTUM_EXPIRY, OTHER };
struct perfcontrol_thread_data {
  unsigned perfctl_class;
  void *perfctl_state;
};
struct perfcontrol_cpu_counters {};
struct sched_perfcontrol_callbacks {
  unsigned version;
  void (*csw)(perfcontrol_event, uint32_t, uint64_t, uint32_t, perfcontrol_thread_data *, perfcontrol_thread_data *,
              perfcontrol_cpu_counters *, uint64_t *);
  void (*state_update)(perfcontrol_event, uint32_t, uint64_t, uint32_t, perfcontrol_thread_data *, uint64_t *);
};
sched_perfcontrol_callbacks *installed;
unsigned stateSize, inherited;
void sched_perfcontrol_register_callbacks(sched_perfcontrol_callbacks *c, unsigned bytes)
{
  installed = c;
  stateSize = bytes;
}
void sched_perfcontrol_inherit_recommendation_from_tg(unsigned cls, bool on)
{
  if (on) inherited |= 1u << cls;
  else inherited &= ~(1u << cls);
}
constexpr bool FALSE = false;
std::atomic<bool> crossed;
void cpu_broadcast_xcall_simple(bool, void (*call)(void *), void *arg)
{
  call(arg);
  crossed.store(true);
}
void IOSleep(unsigned) { std::this_thread::yield(); }
using IOInterruptState = unsigned;
struct IOSimpleLock {
  bool held = false;
  unsigned tries = 0, blocks = 0;
};
bool IOSimpleLockTryLock(IOSimpleLock *l)
{
  ++l->tries;
  if (l->held) return false;
  return l->held = true;
}
void IOSimpleLockUnlock(IOSimpleLock *l) { l->held = false; }
unsigned IOSimpleLockLockDisableInterrupt(IOSimpleLock *l)
{
  CHECK(!l->held);
  ++l->blocks;
  l->held = true;
  return 7;
}
void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *l, unsigned state)
{
  CHECK(l->held && state == 7);
  l->held = false;
}
PerfMaxLease gPerfMax;
uint64_t nowUs;
uint64_t scmiNowUs(void *) { return nowUs; }
#include "SchedulerCallbacks.inc"

constexpr uint64_t halfLife = 32000;
Scheduler scheduler;
scmi::Domain tables[2]{};
scmi::FastChannel channels[2]{};
volatile uint32_t words[2]{};
IOSimpleLock locks[2]{};
perfcontrol_thread_data idle{PERFCONTROL_CLASS_IDLE, nullptr};

void setup()
{
  scheduler.halfLife = halfLife;
  scheduler.base = 100;
  for (unsigned d = 0; d < 2; ++d) {
    auto &t = tables[d];
    t.canSet = true;
    t.rateLimitUs = 50;
    scmi::addLevel(t, {10, 0, d ? 1017600u : 384000u, 0, 0});
    scmi::addLevel(t, {20, 0, d ? 1689600u : 1785600u, 0, 0});
    scmi::addLevel(t, {30, 0, 2745600, 0, 0});
    scmi::addLevel(t, {40, 0, d ? 4320000u : 3532800u, 80, 0});
    CHECK(schedutil::rateLimitUs(t, 100) == 100);
    CHECK(schedutil::rateLimitUs(t) == 50);
    t.rateLimitUs = 0;
    CHECK(schedutil::rateLimitUs(t) == 120);
    channels[d].chan = &words[d];
    channels[d].rateLimitUs = 100;
    auto &ds = scheduler.domains[d];
    ds.mask = d ? 0xc0 : 0x3f;
    ds.lock.raw = &locks[d];
    ds.table = &t;
    ds.set = &channels[d];
    ds.policy = {0, 3, true};
  }
  registerPerfcontrol(scheduler, true);
  CHECK(installed && installed->version == 5 && stateSize == sizeof(ThreadLoad) && stateSize <= 64);
  CHECK(gFcReady && gSchedutil);
  inheritRecommendation(true);
  scheduler.inherited = true;
  CHECK(inherited == ((1u << 4) | (1u << 5)));
}

void switchAt(unsigned cpu, uint64_t us, perfcontrol_thread_data &off, perfcontrol_thread_data &on)
{
  nowUs = us;
  installed->csw(CONTEXT_SWITCH, cpu, us, 0, &off, &on, nullptr, nullptr);
}

void quantum(unsigned cpu, uint64_t us, perfcontrol_thread_data &thread)
{
  nowUs = us;
  installed->state_update(QUANTUM_EXPIRY, cpu, us, 0, &thread, nullptr);
}

void testProjection()
{
  using namespace schedutil;
  CHECK(remains(halfLife, halfLife) == kOneFrac / 2);
  CHECK(remains(40 * halfLife, halfLife) == 0);
  schedutil::CoreLoad core;
  ThreadLoad a{}, b{};
  core.contextSwitch(100, halfLife, nullptr, &a, kUtilOne);
  CHECK(a.util == kUtilOne / 2 && a.fiUtil == kUtilOne / 2);
  CHECK(core.demandKhz(100, halfLife, 384000, 3532800) == 2208000);
  core.contextSwitch(32100, halfLife, &a, &b, kUtilOne / 4);
  CHECK(a.util == 3 * kUtilOne / 4 && a.fiUtil == 3 * kUtilOne / 8 && a.fiEst == a.fiUtil);
  core.contextSwitch(64100, halfLife, &b, &a, kUtilOne);
  CHECK(a.util == 3 * kUtilOne / 8 && a.fiUtil == 3 * kUtilOne / 16);
  CHECK(core.wall == core.rqUtil && core.wall == 3 * kUtilOne / 4);
  core.contextSwitch(96100, halfLife, &a, &b, kUtilOne / 16);
  CHECK(a.fiEst == 5 * kUtilOne / 16 && core.fi >= core.rqFiUtil);
  for (unsigned i = 0; i < 128; ++i) {
    ThreadLoad fresh{};
    core.contextSwitch(97100 + i * 1000, halfLife, &b, &fresh, kUtilOne / 8);
    b = fresh;
  }
  CHECK(core.wall > kUtilOne * 99 / 100 && core.wall > b.util);
  CHECK(core.demandKhz(core.stamp, halfLife, 384000, 3532800) == 3532800);
}

void testFloor()
{
  for (unsigned d = 0; d < 2; ++d) {
    schedutil::CoreLoad core;
    ThreadLoad a{1, 0, 0, 0}, b{1, 0, 0, 0};
    const uint32_t scale = schedutil::kUtilOne / 8;
    core.contextSwitch(1000, halfLife, nullptr, &a, scale);
    core.contextSwitch(1100, halfLife, &a, &b, scale);
    core.contextSwitch(1200, halfLife, &b, &a, scale);
    CHECK(core.interactiveFloor(1200, halfLife) == 1689600);
    CHECK(core.demandKhz(1200, halfLife, 384000, 3532800) == 1689600);
    core.contextSwitch(1300, halfLife, &a, nullptr, scale);
    CHECK(core.interactiveFloor(1300, halfLife) == 0);
    const auto level = scmi::slowestAtLeast(tables[d], core.demandKhz(3300, halfLife, 384000, 3532800));
    CHECK(tables[d].levels[level].khz == (d ? 1017600u : 384000u));
    core.contextSwitch(3300, halfLife, nullptr, &a, scale);
    CHECK(!core.burst && !core.interactiveFloor(3300, halfLife));
  }
}

void testEvents()
{
  ThreadLoad a{}, b{};
  perfcontrol_thread_data task{7, &a}, worker{5, &b};
  switchAt(0, 99, idle, task);
  switchAt(kMaxCpus, 110, idle, task);
  CHECK(gCswUpdates == 0);
  switchAt(0, 200, idle, task);
  CHECK(words[0] == 30 && !words[1] && gCswUpdates == 1);
  installed->state_update(OTHER, 0, 210, 0, &task, nullptr);
  quantum(0, 220, idle);
  CHECK(!gQuantumUpdates);
  auto &lock = locks[0];
  const unsigned calls = lock.blocks;
  lock.held = true;
  quantum(0, 90000, task);
  CHECK(lock.tries == 1 && lock.held && lock.blocks == calls && words[0] == 30);
  lock.held = false;
  quantum(0, 90001, task);
  CHECK(words[0] == 40 && gQuantumUpdates == 1 && gFcChanges == 2 && a.stamp == 200);
  auto &ds = scheduler.domains[0];
  ds.policy.ceiling = 1;
  quantum(0, 91000, task);
  CHECK(words[0] == 40 && lock.blocks == calls && !lock.held);  // RiseOnly
  switchAt(0, 92000, task, worker);
  CHECK(words[0] == 20);  // ceiling beats hold
  switchAt(0, 92099, worker, idle);
  CHECK(words[0] == 20);  // rate limited
  switchAt(1, 92100, idle, task);
  CHECK(words[0] == 20);
  switchAt(1, 92200, task, idle);
  CHECK(words[0] == 10);
  int idx = -1;
  CHECK(scmi::fastLevelGet(channels[0], tables[0], idx) && idx == 0);
  words[0] = 99;
  CHECK(!scmi::fastLevelGet(channels[0], tables[0], idx) && idx == -1);
  switchAt(6, 100000, idle, task);
  quantum(6, 200000, task);
  CHECK(words[1] == 40);
  gPerfMax.permit(PerfMaxLease::awake, true);
  gPerfMax.permit(PerfMaxLease::guarded, true);
  CHECK(gPerfMax.set(1, 200));
  switchAt(6, 201000, task, idle);
  CHECK(words[1] == 40 && gPerfMax.pending());
  CHECK(gPerfMax.set(0, 202));
  gSchedutil = 0;
  synchronizeWriters();
  switchAt(6, 203000, idle, worker);
  switchAt(6, 204000, worker, idle);
  CHECK(words[1] == 40);
  gSchedutil = 1;
  scheduler.domains[1].policy.floor = 1;
  switchAt(6, 205000, idle, worker);
  switchAt(6, 206000, worker, idle);
  CHECK(words[1] == 20);
  // Poll refresh cannot undo a busy handoff or hold a stale floor after idle.
  auto &prime = scheduler.domains[1];
  const schedutil::Policy normal{0, 3, true};
  CHECK(schedTarget(scheduler, prime, normal, nowUs) == 0);
  prime.current = 3;
  auto &core = scheduler.cores[6];
  core.running = true;
  core.wall = core.fi = core.burst = 0;
  CHECK(schedTarget(scheduler, prime, normal, nowUs) == 3);
  CHECK(schedTarget(scheduler, prime, {0, 1, true}, nowUs) == 1);
  prime.idleSinceUpdate = true;
  CHECK(schedTarget(scheduler, prime, normal, nowUs) == 0);
  core.running = false;
  CHECK(ds.policy.target(0, 1, true) == 1 && ds.policy.target(0, 1, false) == 0);
}

void testInteractiveClasses()
{
  using namespace schedutil;
  CHECK(!interactiveFloorEligible(nullptr) && !interactiveFloorEligible(&idle));
  for (unsigned cpu : {5u, 7u}) {
    ThreadLoad a{1, 0, 0, 0}, b{1, 0, 0, 0}, c{1, 0, 0, 0}, d{1, 0, 0, 0};
    perfcontrol_thread_data user{PERFCONTROL_CLASS_USER_INITIATED, &a};
    perfcontrol_thread_data utility{PERFCONTROL_CLASS_UTILITY, &b};
    perfcontrol_thread_data background{PERFCONTROL_CLASS_BACKGROUND, &c};
    perfcontrol_thread_data worker{PERFCONTROL_CLASS_USER_INITIATED, &d};
    auto &core = scheduler.cores[cpu];
    switchAt(cpu, 1000000, idle, utility);
    switchAt(cpu, 1000100, utility, background);
    switchAt(cpu, 1000200, background, utility);
    CHECK(core.running && core.wall && core.burst == 0 && !core.interactiveFloor(1000200, halfLife));
    CHECK(core.saturationKhz(1032000, halfLife, 4320000) == 4320000);
    switchAt(cpu, 1000300, utility, user);
    switchAt(cpu, 1000400, user, worker);
    CHECK(core.interactiveFloor(1000400, halfLife) == kInteractiveFloorKhz);
    switchAt(cpu, 1000500, worker, background);
    CHECK(core.burst >= kInteractiveThreshold && !core.interactiveFloor(1000500, halfLife));
    quantum(cpu, 1000600, background);
    CHECK(!core.interactiveFloor(1000600, halfLife));
    switchAt(cpu, 1000700, background, idle);
    CHECK(!core.running && !core.interactiveFloor(1000700, halfLife));
  }
}

// The saturation curve (Schedutil.h saturationFloorKhz, 12-20; replaced the 12-13 snap at 85 % wall busy): an unbroken run of a
// core raises its demand to 65 % of the top after 8 ms, 80 % after 16 ms, the top after 32 ms (one half-life), on the SM8750 tables
// (Prime c1 16 OPPs to 4320 MHz, Perf c0 to 3532.8 MHz); an idle gap >= 1 ms starts a new run; the ceiling caps it; battery High
// Power caps the demand part (not the floor) at the knee.
void testSaturationCurve()
{
  using namespace schedutil;
  static constexpr uint32_t primeKhz[] = {1017600, 1209600, 1401600, 1689600, 1958400, 2246400, 2438400, 2649600,
                                          2841600, 3072000, 3283200, 3513600, 3801600, 4089600, 4204800, 4320000};
  static constexpr uint32_t perfKhz[] = {384000, 556800, 748800, 960000, 1152000, 1363200, 1555200, 1785600,
                                         1996800, 2227200, 2400000, 2745600, 2918400, 3072000, 3321600, 3532800};
  static_assert(kTargetPermille == 800 && kSatLowPermille == 650 && kSatKneePermille == 800 && kSatGapDiv == 32);
  const auto levelOf = [](const uint32_t (&khz)[16], uint32_t want) {
    for (unsigned i = 0; i < 16; ++i)
      if (khz[i] >= want) return khz[i];
    return khz[15];
  };
  // The rungs land on the cost-table knees: Prime 2841.6 / 3513.6 / 4320, Perf 2400 / 2918.4 / 3532.8.
  CHECK(saturationFloorKhz(halfLife / 4 - 1, halfLife, 4320000) == 0);
  CHECK(levelOf(primeKhz, saturationFloorKhz(halfLife / 4, halfLife, 4320000)) == 2841600);
  CHECK(levelOf(primeKhz, saturationFloorKhz(halfLife / 2, halfLife, 4320000)) == 3513600);
  CHECK(saturationFloorKhz(halfLife, halfLife, 4320000) == 4320000);
  CHECK(levelOf(perfKhz, saturationFloorKhz(halfLife / 4, halfLife, 3532800)) == 2400000);
  CHECK(levelOf(perfKhz, saturationFloorKhz(halfLife / 2, halfLife, 3532800)) == 2918400);
  CHECK(saturationFloorKhz(halfLife, halfLife, 3532800) == 3532800);
  // 86 % wall busy is no longer the top by itself (the old snap): a run that just started stays load-proportional.
  for (const uint32_t maxKhz : {4320000u, 3532800u}) {
    schedutil::CoreLoad core;
    core.running = true;
    core.stamp = core.runStart = 1000;
    core.fi = kUtilOne / 2;
    core.wall = kUtilOne * 86 / 100;
    const uint32_t d = core.demandKhz(1000, halfLife, 2841600, maxKhz);
    CHECK(d < maxKhz && d >= 2841600u * 86 / 80 - 1000);
    CHECK(core.demandKhz(1000 + halfLife, halfLife, 2841600, maxKhz) == maxKhz);   // the same core 32 ms into an unbroken run
    // battery High Power: the demand part stops at the knee, the floor does not
    core.wall = kUtilOne;
    CHECK(core.demandKhz(1000, halfLife, maxKhz, maxKhz, kSatKneePermille) == maxKhz * kSatKneePermille / 1000);
    CHECK(core.demandKhz(1000 + halfLife, halfLife, maxKhz, maxKhz, kSatKneePermille) == maxKhz);
  }
  // Gaps: an idle gap under 1 ms continues the run, one of 1 ms starts a new run.
  {
    schedutil::CoreLoad core;
    ThreadLoad t{};
    core.contextSwitch(1000, halfLife, nullptr, &t, kUtilOne);
    core.contextSwitch(20000, halfLife, &t, nullptr, kUtilOne);
    core.contextSwitch(20500, halfLife, nullptr, &t, kUtilOne);   // 0.5 ms idle
    CHECK(core.runStart == 1000 && core.saturationKhz(33000, halfLife, 4320000) == 4320000);
    core.contextSwitch(34000, halfLife, &t, nullptr, kUtilOne);
    core.contextSwitch(35000, halfLife, nullptr, &t, kUtilOne);   // 1 ms idle
    CHECK(core.runStart == 35000 && core.saturationKhz(36000, halfLife, 4320000) == 0);
    core.contextSwitch(36000, halfLife, &t, nullptr, kUtilOne);
    CHECK(core.saturationKhz(60000, halfLife, 4320000) == 0);     // idle: no floor
  }

  // A fresh thread on one core of a cluster, decisions every 1 ms (callbacks and the 5 ms poll make the same schedTarget call).
  struct Run {
    unsigned topAtUs = 0, intermediate = 0, writes = 0;
  };
  // The table and the scheduler live on the heap: the host build keeps the kext's 384-byte frame limit.
  auto run = [&](const uint32_t (&khz)[16], unsigned ceiling, uint32_t ordinary) {
    const auto tStorage = std::make_unique<scmi::Domain>();
    auto &table = *tStorage;
    table.canSet = true;
    for (unsigned i = 0; i < 16; ++i) scmi::addLevel(table, {i + 1, 0, khz[i], 0, 0});
    const auto sStorage = std::make_unique<Scheduler>();
    auto &sched = *sStorage;
    sched.halfLife = halfLife;
    auto &ds = sched.domains[1];
    ds.table = &table;
    ds.mask = 0x40;
    ds.current = 0;
    ds.idleSinceUpdate = true;
    const Policy policy{0, ceiling, true, ordinary};
    auto &core = sched.cores[6];
    ThreadLoad thread{};
    const uint64_t t0 = 1000;
    core.contextSwitch(t0, halfLife, nullptr, &thread, uint32_t(uint64_t(khz[0]) * kUtilOne / khz[15]));
    ds.idleSinceUpdate = false;
    Run r;
    unsigned seed = ~0u;
    for (uint64_t t = t0; t <= t0 + 200000 && !r.topAtUs; t += 1000) {
      const unsigned level = schedTarget(sched, ds, policy, t);
      if (level != ds.current) {
        if (seed == ~0u) seed = level;
        else if (level != ceiling) ++r.intermediate;
        ds.current = level;
        ++r.writes;
      }
      if (ds.current == ceiling) r.topAtUs = unsigned(t - t0);
    }
    CHECK(seed != ~0u && khz[seed] >= 2700000 * khz[15] / 4320000);   // the 0.5 seed / 0.8 first
    return r;
  };
  // Prime: the ceiling 32 ms into the run (the 12-13 snap: the first 5 ms poll in this model, ~26-30 ms through the kext's 30 ms
  // burst window), over the 2841.6 / 3513.6 rungs.
  const Run prime = run(primeKhz, 15, 0), perf = run(perfKhz, 15, 0);
  CHECK(prime.topAtUs == 32000 && prime.intermediate >= 1 && prime.intermediate <= 6);
  CHECK(perf.topAtUs == 32000);
  std::printf("  saturation curve: Prime 4320 MHz at %u ms over %u intermediate OPPs (%u writes); Perf 3532.8 MHz at %u ms\n",
              prime.topAtUs / 1000, prime.intermediate, prime.writes, perf.topAtUs / 1000);
  // A power cap at 3513.6 MHz (level 11) is the ceiling: reached at the knee rung (16 ms), never above.
  const Run capped = run(primeKhz, 11, 0);
  CHECK(capped.topAtUs == 16000);
  // Battery High Power: sustained ceiling 4089.6 (level 13), demand capped at the knee: the ceiling only through the curve, 32 ms.
  const Run battery = run(primeKhz, 13, kSatKneePermille);
  CHECK(battery.topAtUs == 32000);
  // Fast ramp-down: the domain whose core goes idle drops to the floor at the next decision (no hold, no floor).
  {
    const auto tStorage = std::make_unique<scmi::Domain>();
    auto &table = *tStorage;
    table.canSet = true;
    for (unsigned i = 0; i < 16; ++i) scmi::addLevel(table, {i + 1, 0, primeKhz[i], 0, 0});
    const auto sStorage = std::make_unique<Scheduler>();
    auto &sched = *sStorage;
    sched.halfLife = halfLife;
    auto &ds = sched.domains[1];
    ds.table = &table;
    ds.mask = 0x40;
    ds.current = 15;
    ThreadLoad thread{};
    sched.cores[6].contextSwitch(1000, halfLife, nullptr, &thread, kUtilOne);
    ds.idleSinceUpdate = false;
    const Policy policy{0, 15, true};
    bool top = true;
    CHECK(schedTarget(sched, ds, policy, 3000, &top) == 15 && !top);   // active: held; the run is 2 ms old
    CHECK(schedTarget(sched, ds, policy, 40000, &top) == 15 && top);   // 39 ms: the top rung
    sched.cores[6].contextSwitch(41000, halfLife, &thread, nullptr, kUtilOne);
    ds.idleSinceUpdate = true;
    CHECK(schedTarget(sched, ds, policy, 41000, &top) == 0 && !top);
  }
}

void testDrain()
{
  constexpr unsigned n = 8;
  std::atomic<unsigned> entered{0}, denied{0};
  std::atomic<bool> release{false}, done{false};
  static std::thread users[n];
  for (auto &u : users) u = std::thread([&] {
    {
      CallbackScope scope(gGate);
      if (scope.admitted) ++entered;
      while (!release.load()) std::this_thread::yield();
    }
    CallbackScope late(gGate);
    if (!late.admitted) ++denied;
  });
  while (entered.load() < n) std::this_thread::yield();
  std::thread stop([&] {
    unregisterPerfcontrol(scheduler);
    done = true;
  });
  while (!crossed.load()) std::this_thread::yield();
  CHECK(!done && !gGate.drained() && !installed);
  release = true;
  for (auto &u : users) u.join();
  stop.join();
  CHECK(denied == n && done && gGate.drained());
  CHECK(!gScheduler && !gSchedutil && !gFcReady && !inherited);
  const uint64_t updates = gCswUpdates;
  contextSwitch(CONTEXT_SWITCH, 0, nowUs + 1, 0, &idle, &idle, nullptr, nullptr);
  CHECK(updates == gCswUpdates);
}
}  // namespace

// Replays: the curve (new) against the 12-13 snap (old, modelled here: the event rule "PELT wall busy >= 85 % -> the ceiling" and
// the poll's 5 ms tick "the core's trailing 30 ms busy >= 85 % -> the ceiling", the kext's CoreLoad burst window) on one Prime
// core driven by the real CoreLoad / schedTarget at 100 us resolution, decisions on every switch and every 1 ms (callbacks;
// the FC rate limit is 1 ms), the level applied at once.
//   saturated: one thread that never stops for 2 s (Geekbench-class single-core phase): time to the ceiling, time at 4320,
//              the time to finish its fixed work;
//   weather:   the pad1 Step 83 Weather fixture's 29 windows (c1 demand_mhz per 2 s): 120 Hz frames, each frame's work =
//              that window's demand x 8.33 ms, run as 3 handoffs (one a fresh GCD thread each frame), idle until the next
//              frame; window 0 (the launch, c1 98.8 C) at its sample's demand.
struct CurveSim {
  static constexpr uint32_t kPrime[16] = {1017600, 1209600, 1401600, 1689600, 1958400, 2246400, 2438400, 2649600,
                                          2841600, 3072000, 3283200, 3513600, 3801600, 4089600, 4204800, 4320000};
  scmi::Domain table;
  Scheduler sched;
  ThreadLoad threads[3] = {};
  bool old = false;
  uint8_t busyMs[64] = {};   // per-1-ms busy (x10 = permille) ring for the old poll snap
  uint64_t topUs = 0, sumKhzUs = 0, totalUs = 0, firstTopUs = 0, lateFrames = 0, frames = 0;
  unsigned writes = 0;

  void init(bool useOld)
  {
    old = useOld;
    table.canSet = true;
    for (unsigned i = 0; i < 16; ++i) scmi::addLevel(table, {i + 1, 0, kPrime[i], 0, 0});
    sched.halfLife = halfLife;
    auto &ds = sched.domains[1];
    ds.table = &table;
    ds.mask = 0x40;
    ds.current = 0;
    ds.idleSinceUpdate = true;
  }
  unsigned level() const { return sched.domains[1].current; }
  void decide(uint64_t t, bool demandEvent)
  {
    auto &ds = sched.domains[1];
    auto &core = sched.cores[6];
    const schedutil::Policy policy{0, 15, true};
    unsigned target;
    if (old) {
      const uint64_t keep = core.runStart;
      core.runStart = t;   // no curve: the demand alone, then the old snap rule
      target = schedTarget(sched, ds, policy, t);
      core.runStart = keep;
      const uint32_t busy = core.running ? schedutil::grow(core.wall, schedutil::kUtilOne,
                                                           schedutil::remains(t > core.stamp ? t - core.stamp : 0, halfLife))
                                         : 0;
      if (uint64_t(busy) * 1000u >= 850ull * schedutil::kUtilOne) target = 15;
    } else {
      target = schedTarget(sched, ds, policy, t);
    }
    if (demandEvent) ds.idleSinceUpdate = false;
    if (target != ds.current) {
      ds.current = target;
      ++writes;
    }
  }
  void pollSnap(uint64_t t)   // the old poll: trailing 30 ms busy >= 85 % -> the ceiling (every 5 ms)
  {
    unsigned sum = 0;
    for (unsigned i = 1; i <= 30; ++i) sum += busyMs[(t / 1000 + 64 - i) % 64];
    if (sum * 10 / 30 >= 850 && sched.domains[1].current != 15) {
      sched.domains[1].current = 15;
      ++writes;
    }
  }
  void account(uint64_t t, uint64_t dt, bool running)
  {
    const uint32_t khz = kPrime[level()];
    sumKhzUs += uint64_t(khz) * dt;
    totalUs += dt;
    if (level() == 15) {
      topUs += dt;
      if (!firstTopUs) firstTopUs = t;
    }
    if (running) busyMs[(t / 1000) % 64] = uint8_t(busyMs[(t / 1000) % 64] + dt / 10);
  }
};

struct CurveResult {
  double firstTopMs, topMs, topPct, meanMhz, doneMs;
  uint64_t late, frames;
  unsigned writes;
};

[[gnu::noinline]] static CurveResult runSaturated(bool old)
{
  auto sim = std::make_unique<CurveSim>();
  sim->init(old);
  auto &core = sim->sched.cores[6];
  // fixed work: 2 s at 4320 MHz
  const uint64_t workKhzUs = 4320000ull * 2000000ull;
  uint64_t done = 0, t = 1000;
  core.contextSwitch(t, halfLife, nullptr, &sim->threads[0], uint32_t(uint64_t(1017600) * schedutil::kUtilOne / 4320000));
  sim->decide(t, true);
  uint64_t finished = 0;
  for (; !finished && t < 10000000; t += 100) {
    if (t % 1000 == 0) {
      core.contextSwitch(t, halfLife, &sim->threads[0], &sim->threads[0],
                         uint32_t(uint64_t(CurveSim::kPrime[sim->level()]) * schedutil::kUtilOne / 4320000));   // quantum
      sim->decide(t, false);
      sim->busyMs[(t / 1000) % 64] = 0;
    }
    if (old && t % 5000 == 0) sim->pollSnap(t);
    sim->account(t - 1000, 100, true);
    done += uint64_t(CurveSim::kPrime[sim->level()]) * 100;
    if (done >= workKhzUs) finished = t;
  }
  return {double(sim->firstTopUs) / 1000.0, double(sim->topUs) / 1000.0, 100.0 * double(sim->topUs) / double(sim->totalUs),
          double(sim->sumKhzUs) / double(sim->totalUs) / 1000.0, double(finished - 1000) / 1000.0, 0, 0, sim->writes};
}

[[gnu::noinline]] static CurveResult runWeather(bool old)
{
  auto sim = std::make_unique<CurveSim>();
  sim->init(old);
  auto &core = sim->sched.cores[6];
  constexpr unsigned n = sizeof kWeatherS83 / sizeof kWeatherS83[0];
  constexpr uint64_t frameUs = 8333;
  uint64_t t = 1000, backlog = 0, seg = 0, segWork[3] = {}, frameStart = 1000;
  int cur = -1;   // the running thread, -1 idle
  const auto scale = [&] { return uint32_t(uint64_t(CurveSim::kPrime[sim->level()]) * schedutil::kUtilOne / 4320000); };
  for (unsigned w = 0; w + 1 < n; ++w) {
    const uint64_t end = t + uint64_t(kWeatherS83[w + 1].uptimeMs - kWeatherS83[w].uptimeMs) * 1000;
    const uint64_t frameWork = uint64_t(kWeatherS83[w].c1DemandMhz) * 1000ull * frameUs;   // kHz x us
    for (; t < end; t += 100) {
      if (t >= frameStart) {   // a new frame: its work is queued behind any backlog
        if (backlog) ++sim->lateFrames;
        backlog += frameWork;
        ++sim->frames;
        frameStart += frameUs;
        if (cur < 0 && backlog) {
          sim->threads[2] = ThreadLoad{};   // the frame's fresh GCD worker
          seg = 0;
          for (auto &v : segWork) v = backlog / 3;
          cur = 0;
          core.contextSwitch(t, halfLife, nullptr, &sim->threads[0], scale());
          sim->decide(t, true);
        }
      }
      if (t % 1000 == 0) {
        sim->busyMs[(t / 1000) % 64] = 0;
        if (cur >= 0) {
          core.contextSwitch(t, halfLife, &sim->threads[cur], &sim->threads[cur], scale());
          sim->decide(t, false);
        } else {
          sim->decide(t, false);
        }
      }
      if (old && t % 5000 == 0) sim->pollSnap(t);
      sim->account(t, 100, cur >= 0);
      if (cur < 0) continue;
      const uint64_t did = uint64_t(CurveSim::kPrime[sim->level()]) * 100;
      backlog = backlog > did ? backlog - did : 0;
      segWork[seg] = segWork[seg] > did ? segWork[seg] - did : 0;
      if (!segWork[seg] || !backlog) {
        if (seg + 1 < 3 && backlog) {   // handoff to the next thread of the frame
          core.contextSwitch(t + 100, halfLife, &sim->threads[seg], &sim->threads[seg + 1], scale());
          ++seg;
          cur = int(seg);
          sim->decide(t + 100, true);
        } else if (backlog) {           // still behind: the next frame's threads, no idle
          seg = 0;
          for (auto &v : segWork) v = backlog / 3 + 1;
          sim->threads[2] = ThreadLoad{};
          core.contextSwitch(t + 100, halfLife, &sim->threads[cur], &sim->threads[0], scale());
          cur = 0;
          sim->decide(t + 100, true);
        } else {                        // the frame is done: idle until the next one
          core.contextSwitch(t + 100, halfLife, &sim->threads[cur], nullptr, scale());
          sim->sched.domains[1].idleSinceUpdate = true;
          cur = -1;
          sim->decide(t + 100, true);
        }
      }
    }
  }
  return {double(sim->firstTopUs) / 1000.0, double(sim->topUs) / 1000.0, 100.0 * double(sim->topUs) / double(sim->totalUs),
          double(sim->sumKhzUs) / double(sim->totalUs) / 1000.0, double(t) / 1000.0, sim->lateFrames, sim->frames, sim->writes};
}

void testCurveReplays()
{
  auto results = std::make_unique<CurveResult[]>(4);
  results[0] = runSaturated(true);
  results[1] = runSaturated(false);
  results[2] = runWeather(true);
  results[3] = runWeather(false);
  const CurveResult &so = results[0], &sn = results[1], &wo = results[2], &wn = results[3];
  for (const CurveResult *r : {&so, &sn})
    std::printf("  replay saturated (%s): ceiling at %.1f ms, 4320 for %.0f ms (%.1f %%), mean %.0f MHz, 2 s@4320 of work done in "
                "%.1f ms, %u writes\n", r == &so ? "old snap" : "new curve", r->firstTopMs, r->topMs, r->topPct, r->meanMhz,
                r->doneMs, r->writes);
  for (const CurveResult *r : {&wo, &wn})
    std::printf("  replay weather (%s): first ceiling at %.1f ms, 4320 for %.0f ms (%.2f %%), mean %.0f MHz, late frames %llu of "
                "%llu, %u writes\n", r == &wo ? "old snap" : "new curve", r->firstTopMs, r->topMs, r->topPct, r->meanMhz,
                (unsigned long long)r->late, (unsigned long long)r->frames, r->writes);
  // Sustained heavy: the ceiling within the curve's 32 ms (the old poll snap ~26-30 ms), the work done within 1 % of the old time.
  CHECK(sn.firstTopMs <= 33.0 && sn.topPct >= 98.0 && sn.doneMs <= so.doneMs * 1.01);
  // Weather: at most half the old time at 4320, no more late frames than the old (+1 %).
  CHECK(wn.topMs <= wo.topMs * 0.5 && wn.late <= wo.late + wo.frames / 100);
}

int main()
{
  setup();
  testProjection();
  testFloor();
  testEvents();
  testSaturationCurve();
  testCurveReplays();
  testInteractiveClasses();
  testDrain();
  std::printf("schedutil_host: %u checks passed\n", checks);
}
