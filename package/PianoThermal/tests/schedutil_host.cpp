// SPDX-License-Identifier: BSD-2-Clause-Patent
// Drive the actual callback entry points with a deterministic clock and
// memory-backed FastChannels. No scheduler or physical MMIO is needed.
#include "Governor.h"
#include "Schedutil.h"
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

// schedutil-snap (Schedutil.h kSaturatedPermille, pollTarget): the PELT snap at 85 % wall utilisation, and the poll's 1-tick snap
// of a saturated core to the cluster ceiling on the SM8750 tables (Prime c1 16 OPPs to 4320 MHz, Perf c0 to 3532.8 MHz). Without
// the poll's snap a fresh thread climbs the Prime table from its 2841.6 MHz seed one OPP per convergence; with it the first load
// tick that sees the core saturated sets the ceiling, with no OPP between. A thermal step or a cut keeps the climb; a power cap is
// the ceiling it snaps to; an idle core drops at once.
void testSaturatedSnap()
{
  using namespace schedutil;
  static constexpr uint32_t primeKhz[] = {1017600, 1209600, 1401600, 1689600, 1958400, 2246400, 2438400, 2649600,
                                          2841600, 3072000, 3283200, 3513600, 3801600, 4089600, 4204800, 4320000};
  static constexpr uint32_t perfKhz[] = {384000, 556800, 748800, 960000, 1152000, 1363200, 1555200, 1785600,
                                         1996800, 2227200, 2400000, 2745600, 2918400, 3072000, 3321600, 3532800};
  static_assert(kSaturatedPermille == 850 && kTargetPermille == 800);
  // The threshold itself: 86 % wall busy is the top at any clock; 84 % is load-proportional (here 2.88 GHz from 2841.6 MHz).
  for (const uint32_t maxKhz : {4320000u, 3532800u}) {
    schedutil::CoreLoad core;
    core.running = true;
    core.stamp = 1000;
    core.fi = kUtilOne / 2;
    core.wall = kUtilOne * 86 / 100;
    CHECK(core.demandKhz(1000, halfLife, 2841600, maxKhz) == maxKhz);
    core.wall = kUtilOne * 84 / 100;
    const uint32_t below = core.demandKhz(1000, halfLife, 2841600, maxKhz);
    CHECK(below < maxKhz && below >= 2841600u * 84 / 80 - 1000);
  }
  CHECK(saturatedSnap(true, 850, true) && saturatedSnap(true, 1000, true));
  CHECK(!saturatedSnap(true, 849, true) && !saturatedSnap(false, 1000, true) && !saturatedSnap(true, 1000, false) &&
        !saturatedSnap(true, -1, true));
  bool snapped = true;
  CHECK(pollTarget(8, 15, true, 849, true, snapped) == 8 && !snapped);
  CHECK(pollTarget(8, 15, true, 900, true, snapped) == 15 && snapped);
  CHECK(pollTarget(15, 15, true, 900, true, snapped) == 15 && !snapped);   // already there: no snap counted
  CHECK(pollTarget(8, 11, true, 900, true, snapped) == 11 && snapped);     // a power/perf cap is the ceiling
  CHECK(pollTarget(8, 15, true, 900, false, snapped) == 8 && !snapped);    // a thermal step or cut: no snap

  // A fresh thread on one core of a cluster, a 5 ms poll (piano-thermal-fast-ms) plus the callbacks between: the level after each
  // decision, with the poll's snap (snap) or as schedutil decided alone. busiest: the poll's window busy of that core.
  struct Run {
    unsigned topAtUs = 0, intermediate = 0, writes = 0;
  };
  // The table and the scheduler live on the heap: the host build keeps the kext's 384-byte frame limit.
  auto run = [&](const uint32_t (&khz)[16], bool snap, bool headroom, unsigned ceiling) {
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
    const Policy policy{0, ceiling, true};
    auto &core = sched.cores[6];
    ThreadLoad thread{};
    const uint64_t t0 = 1000;
    core.contextSwitch(t0, halfLife, nullptr, &thread, uint32_t(uint64_t(khz[0]) * kUtilOne / khz[15]));
    ds.idleSinceUpdate = false;
    Run r;
    unsigned seed = ~0u;
    for (uint64_t t = t0; t <= t0 + 200000 && !r.topAtUs; t += 1000) {
      const bool pollTick = (t - t0) % 5000 == 0 && t > t0;
      unsigned level = schedTarget(sched, ds, policy, t);
      if (pollTick && snap) {
        bool snapped = false;
        level = pollTarget(level, ceiling, true, 1000, headroom, snapped);   // the core ran the whole 5 ms window
      }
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
  // Prime: schedutil alone climbs through several OPPs for tens of ms; the snap reaches 4320 MHz at the first 5 ms poll.
  const Run climb = run(primeKhz, false, true, 15), snapRun = run(primeKhz, true, true, 15);
  CHECK(climb.topAtUs >= 30000 && climb.intermediate >= 5);
  CHECK(snapRun.topAtUs == 5000 && snapRun.intermediate == 0 && snapRun.writes == 2);
  std::printf("  schedutil-snap Prime 4320 MHz: climb %u ms over %u intermediate OPPs; snap %u ms, %u intermediate\n",
              climb.topAtUs / 1000, climb.intermediate, snapRun.topAtUs / 1000, snapRun.intermediate);
  // Perf: 3532.8 MHz at the first poll too (its 2227.2 MHz seed starts climbing before it: the callbacks between polls).
  const Run perfClimb = run(perfKhz, false, true, 15), perfSnap = run(perfKhz, true, true, 15);
  CHECK(perfSnap.topAtUs == 5000 && perfSnap.intermediate < perfClimb.intermediate && perfClimb.topAtUs >= 30000);
  std::printf("  schedutil-snap Perf 3532.8 MHz: climb %u ms over %u intermediate OPPs; snap %u ms, %u intermediate\n",
              perfClimb.topAtUs / 1000, perfClimb.intermediate, perfSnap.topAtUs / 1000, perfSnap.intermediate);
  // A thermal step in force: no snap, schedutil's climb (no faster than alone).
  const Run hot = run(primeKhz, true, false, 15);
  CHECK(hot.topAtUs == climb.topAtUs && hot.intermediate == climb.intermediate);
  // A power cap at 3513.6 MHz (level 11): the snap goes there, never above.
  const Run capped = run(primeKhz, true, true, 11);
  CHECK(capped.topAtUs == 5000 && capped.intermediate == 0);
  // Fast ramp-down: the snapped domain whose core goes idle drops to the floor at the next decision (no hold), and a poll whose
  // busiest core is under 85 % does not snap it back.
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
    CHECK(schedTarget(sched, ds, policy, 3000) == 15);                     // active: held
    sched.cores[6].contextSwitch(4000, halfLife, &thread, nullptr, kUtilOne);
    ds.idleSinceUpdate = true;
    const unsigned idleLevel = schedTarget(sched, ds, policy, 4000);
    CHECK(idleLevel == 0);
    bool snapped = true;
    CHECK(pollTarget(idleLevel, 15, true, 120, true, snapped) == 0 && !snapped);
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

int main()
{
  setup();
  testProjection();
  testFloor();
  testEvents();
  testSaturatedSnap();
  testDrain();
  std::printf("schedutil_host: %u checks passed\n", checks);
}
