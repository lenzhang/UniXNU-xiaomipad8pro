// SPDX-License-Identifier: BSD-2-Clause-Patent
// Drive the actual callback entry points with a deterministic clock and
// memory-backed FastChannels. No scheduler or physical MMIO is needed.
#include "Governor.h"
#include "Schedutil.h"
#include "Perf.h"
#include "StallWatch.h"
#include "pad1_weather_s83.inc"
#include <atomic>
#include <cmath>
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
  uint64_t scheduling_latency_at_same_basepri = 0;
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
uint64_t nowUs, gInputNs;
struct { unsigned inputMs = 200; } gArgs;
uint64_t scmiNowUs(void *) { return nowUs; }
// What PianoThermal.cpp has above the include: the domains' accounting, the cores, the clock, the limits thread's wake-up.
struct {
  unsigned set;
  uint64_t totalNs[scmi::kMaxLevels];
} gPd[kDomains];
struct {
  unsigned id, domain;
  int32_t busy;
} gCpus[kMaxCpus];
unsigned gCpuCount;
uint64_t mach_absolute_time() { return nowUs; }
void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t * 1000; }
unsigned limitKicks;
bool anyLockHeld();
namespace irq {
void hookKick()
{
  CHECK(!anyLockHeld());   // the wake-up takes the scheduler's locks: never under a domain's
  ++limitKicks;
}
}
uint64_t memoryNeeds;
unsigned memoryLevel[kDomains];   // what the memory's voter reads when it is told
namespace cpuBus {
void need()
{
  CHECK(!anyLockHeld());   // it may wake a thread
  ++memoryNeeds;
  for (unsigned d = 0; d < kDomains; ++d) memoryLevel[d] = gPd[d].set;
}
}
stall::Watch gStall;
#include "SchedulerCallbacks.inc"
unsigned stallLooks;
void stallLook(uint64_t, uint32_t)
{
  CHECK(!anyLockHeld());   // it takes the domains' locks itself
  ++stallLooks;
}

constexpr uint64_t halfLife = 32000;
Scheduler scheduler;
scmi::Domain tables[2]{};
scmi::FastChannel channels[2]{};
volatile uint32_t words[2]{};
IOSimpleLock locks[2]{};
bool anyLockHeld() { return locks[0].held || locks[1].held; }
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
    CHECK(schedutil::upRateLimitUs(t, 100) == 500);
    CHECK(schedutil::downRateLimitUs(t, 100) == 5000);
    CHECK(schedutil::upRateLimitUs(t, 800) == 800);
    CHECK(schedutil::downRateLimitUs(t, 8000) == 8000);
    t.rateLimitUs = 0;
    CHECK(schedutil::rateLimitUs(t) == 120);
    CHECK(schedutil::upRateLimitUs(t) == 500 && schedutil::downRateLimitUs(t) == 5000);
    channels[d].chan = &words[d];
    channels[d].rateLimitUs = 100;
    auto &ds = scheduler.domains[d];
    ds.index = d;
    ds.mask = d ? 0xc0 : 0x3f;
    ds.lock.raw = &locks[d];
    ds.table = &t;
    ds.set = &channels[d];
    ds.policy = {0, 3, true};
  }
  for (unsigned i = 0; i < kMaxCpus; ++i) gCpus[i] = {i, i >= 6, -1};
  gCpuCount = kMaxCpus;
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
  CHECK(a.fiEst == 3 * kUtilOne / 8 && core.fi >= core.rqFiUtil);  // wait still unknown at switch-out
  for (unsigned i = 0; i < 128; ++i) {
    ThreadLoad fresh{};
    core.contextSwitch(97100 + i * 1000, halfLife, &b, &fresh, kUtilOne / 8);
    b = fresh;
  }
  CHECK(core.wall > kUtilOne * 99 / 100 && core.wall > b.util);
  CHECK(core.demandKhz(core.stamp, halfLife, 384000, 3532800) == 3532800);
  core.contextSwitch(core.stamp + 1000, halfLife, &b, &a, kUtilOne, 0);
  CHECK(a.fiEst == 5 * kUtilOne / 16);  // one update on return from sleep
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
  CHECK(memoryNeeds == 2 && memoryLevel[0] == 3 && !memoryLevel[1]);   // the memory hears of every move, and of nothing else
  auto &ds = scheduler.domains[0];
  ds.policy.ceiling = 1;
  quantum(0, 91000, task);
  CHECK(words[0] == 40 && lock.blocks == calls && !lock.held);  // RiseOnly
  switchAt(0, 92000, task, worker);
  CHECK(words[0] == 40);  // the 5 ms down limit holds the fall from 90001
  switchAt(0, 96000, worker, idle);
  CHECK(words[0] == 20);  // ceiling beats demand once the down limit expires
  switchAt(0, 96001, idle, task);
  switchAt(0, 96100, task, idle);
  CHECK(words[0] == 20);  // a fall is rate limited for 5 ms
  switchAt(1, 96200, idle, task);
  CHECK(words[0] == 20);
  switchAt(1, 97000, task, idle);
  CHECK(words[0] == 20);  // just left a long run, raw demand still at the ceiling

  int idx = -1;
  CHECK(scmi::fastLevelGet(channels[0], tables[0], idx) && idx == 1);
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
  CHECK(words[1] == 40);  // the runqueue is still busy
  switchAt(6, 206000 + 10 * halfLife, idle, idle);
  CHECK(words[1] == 20);
  // A poll can release an expired floor even before the next idle.
  auto &prime = scheduler.domains[1];
  const schedutil::Policy normal{0, 3, true};
  CHECK(schedTarget(scheduler, prime, normal, nowUs) == 0);
  prime.current = 3;
  auto &core = scheduler.cores[6];
  core.running = true;
  core.wall = core.fi = core.burst = 0;
  CHECK(schedTarget(scheduler, prime, normal, nowUs) == 0);
  CHECK(schedTarget(scheduler, prime, {2, 1, true}, nowUs) == 1);
  core.running = false;
  CHECK(ds.policy.target(0) == 0);
}

// The core's load for the limits thread, against the utilisation in floating point and the length of the run; and against what it
// replaces: a saturated core reads 1000 no later than the 50 ms window did, an idle one falls under 200 within 80 ms.
[[gnu::noinline]] void testBusy()
{
  schedutil::CoreLoad core;
  ThreadLoad t{};
  CHECK(core.busyPermille(1000, halfLife) == 0);
  core.contextSwitch(1000, halfLife, nullptr, &t, schedutil::kUtilOne);
  unsigned at200 = 0, at500 = 0, at900 = 0, at1000 = 0;
  uint32_t last = 0;
  for (uint64_t us = 0; us <= 60000; us += 100) {
    const uint32_t busy = core.busyPermille(1000 + us, halfLife);
    double want = 1000 * (1 - std::exp2(-double(us) / double(halfLife)));
    const double run = double(us) / 50;
    if (run > want) want = run < want * 1.6 ? run : want * 1.6;
    if (want > 1000) want = 1000;
    CHECK(std::fabs(busy - want) < 3 && busy >= last);
    last = busy;
    const unsigned ms10 = unsigned(us / 100);
    if (busy >= 200 && !at200) at200 = ms10;
    if (busy >= 500 && !at500) at500 = ms10;
    if (busy >= 900 && !at900) at900 = ms10;
    if (busy >= 1000 && !at1000) at1000 = ms10;
  }
  CHECK(at200 && at200 <= 100 && at500 <= 250 && at900 <= 450 && at1000 && at1000 <= 500);
  std::printf("  a new run on an idle core: 200 / 500 / 900 / 1000 per mille after %.1f / %.1f / %.1f / %.1f ms\n", at200 / 10.0,
              at500 / 10.0, at900 / 10.0, at1000 / 10.0);
  core.contextSwitch(1000000, halfLife, &t, nullptr, schedutil::kUtilOne);
  CHECK(core.busyPermille(1000000, halfLife) == 999 || core.busyPermille(1000000, halfLife) == 1000);
  CHECK(core.busyPermille(1000000 + 32000, halfLife) >= 495 && core.busyPermille(1000000 + 32000, halfLife) <= 500);
  CHECK(core.busyPermille(1000000 + 75000, halfLife) < 200 && core.busyPermille(2000000, halfLife) == 0);
  // A core that is 3 % busy in pieces less than 1 ms apart never ends its "run": it is not a busy core.
  schedutil::CoreLoad busyless;
  ThreadLoad u{};
  uint32_t worst = 0;
  for (uint64_t us = 1000; us < 400000; us += 700) {
    busyless.contextSwitch(us, halfLife, nullptr, &u, schedutil::kUtilOne);
    busyless.contextSwitch(us + 21, halfLife, &u, nullptr, schedutil::kUtilOne);
    const uint32_t busy = busyless.busyPermille(us + 21, halfLife);
    if (busy > worst) worst = busy;
  }
  CHECK(worst >= 25 && worst <= 50);
}

// The load as an event: the armed level wakes the thread once, from the switch or the quantum that finds it reached on a running
// core, after the domain's lock is gone; frequency decisions go on whatever is armed.
[[gnu::noinline]] void testLoadArm()
{
  using schedutil::LoadArm;
  LoadArm arm;
  CHECK(!arm.armed() && !arm.fire(1000));
  CHECK(arm.arm(0) == 200 && arm.arm(199) == 200 && arm.arm(200) == 500 && arm.arm(499) == 500 && arm.arm(500) == 900 &&
        arm.arm(899) == 900 && arm.arm(900) == 0 && arm.arm(1000) == 0 && !arm.armed());
  arm.arm(0);
  CHECK(!arm.fire(199) && arm.fire(200) && !arm.fire(1000) && !arm.armed());
  arm.arm(300);
  CHECK(arm.disarm() == 0 && !arm.fire(1000));
  // eight cores at once: one of them
  std::atomic<unsigned> fired{0};
  std::atomic<unsigned> ready{0};
  for (unsigned round = 0; round < 50; ++round) {
    arm.arm(0);
    fired = 0;
    ready = 0;
    static std::thread cores[8];
    for (auto &c : cores) c = std::thread([&] {
      ++ready;
      while (ready.load() < 8) std::this_thread::yield();
      if (arm.fire(700)) ++fired;
    });
    for (auto &c : cores) c.join();
    CHECK(fired == 1);
  }

  ThreadLoad a{};
  perfcontrol_thread_data task{7, &a};
  const unsigned before = limitKicks;
  int32_t busy[kDomains];
  uint64_t us = 1000000;
  nowUs = us;
  switchAt(2, us, idle, task);
  CHECK(schedBusy(scheduler, busy) < 200 && limitKicks == before);   // nothing armed: nobody is woken
  gLoadArm.arm(schedBusy(scheduler, busy));
  CHECK(gLoadArm.armed() == 200);
  unsigned quanta = 0;
  while (limitKicks == before && quanta < 100) quantum(2, us += 1000, task), ++quanta;
  CHECK(quanta >= 8 && quanta <= 11 && limitKicks == before + 1 && gLoadKicks == 1);
  CHECK(schedBusy(scheduler, busy) >= 200 && busy[0] >= 200 && busy[1] < 200 && gCpus[2].busy == busy[0] && gCpus[3].busy == 0);
  for (unsigned i = 0; i < 20; ++i) quantum(2, us += 1000, task);
  CHECK(limitKicks == before + 1);                          // once per arming
  gLoadArm.arm(500);
  CHECK(gLoadArm.armed() == 900);
  switchAt(2, us += 60000, task, idle);
  CHECK(limitKicks == before + 1);                          // a core that goes idle is no new load, however long it ran
  switchAt(2, us += 100, idle, task);
  CHECK(limitKicks == before + 1 || limitKicks == before + 2);
  gLoadArm.disarm();
  switchAt(2, us += 100, task, idle);
  // the frequency writes went on through all of it, and the domain's level is what the statistics see
  CHECK(gPd[0].set == scheduler.domains[0].current && scheduler.domains[0].accounted == gPd[0].set);
  CHECK(limitKicks == gLoadKicks + before);
}

// The stall watch (StallWatch.h) hangs on these callbacks: a look at every switch and quantum past the limit, none before it, and a
// core that goes to work brings the limit forward.
[[gnu::noinline]] void testStallWatch()
{
  ThreadLoad a{};
  perfcontrol_thread_data task{7, &a};
  uint64_t us = nowUs + 1000000;
  CHECK(!stallLooks);                                  // no pass has ended yet: nothing is late
  gStall.configure(1000);
  gStall.settle(us, stall::Pace::rest);
  switchAt(2, us += 100, idle, task);
  int32_t busy[kDomains];
  gLoadArm.arm(schedBusy(scheduler, busy));
  const unsigned before = limitKicks;
  while (limitKicks == before) quantum(2, us += 1000, task);
  CHECK(gStall.due().pace == stall::Pace::load && !stallLooks);
  const uint64_t due = us + stall::kLimitMs[unsigned(stall::Pace::load)] * 1000;
  while (us + 1000 < due) quantum(2, us += 1000, task);
  CHECK(!stallLooks);
  quantum(2, us += 1300, task);
  switchAt(2, us += 100, task, idle);
  quantum(7, us += 100, task);                         // the other cluster's core as well
  CHECK(stallLooks == 3);
  gStall.settle(us, stall::Pace::none);
  switchAt(2, us += 5000000, idle, task);
  switchAt(2, us += 100, task, idle);
  CHECK(stallLooks == 3);                              // parked
}

// The time at each level while the callbacks move it: exact at every reading, whatever the worker does.
[[gnu::noinline]] void testResidency()
{
  auto &ds = scheduler.domains[1];
  auto ns = std::make_unique<uint64_t[]>(scmi::kMaxLevels);
  ds.policy = {0, 3, true};
  ds.since = 0;
  CHECK(!schedResidency(1, ns.get()));
  for (auto &v : ds.levelTime) v = 0;
  uint64_t us = nowUs + 1000000;
  nowUs = us;
  ds.since = us;
  ds.accounted = ds.current;
  gPd[1].totalNs[0] = 5000;                                 // what the worker had accounted before
  ThreadLoad a{};
  perfcontrol_thread_data task{7, &a};
  uint64_t at[4] = {}, last = us;
  unsigned level = ds.current;
  for (unsigned i = 0; i < 400; ++i) {
    ds.policy = i & 1 ? schedutil::Policy{0, 1, true} : schedutil::Policy{3, 3, true};
    const uint64_t t = us + 1000 + i * 1700;
    i & 1 ? switchAt(7, t, task, idle) : switchAt(7, t, idle, task);
    if (ds.current != level) {
      at[level] += t - last;
      last = t;
      level = ds.current;
    }
  }
  nowUs += 777;
  at[level] += nowUs - last;
  CHECK(schedResidency(1, ns.get()));
  uint64_t sum = 0;
  for (unsigned i = 0; i < 4; ++i) {
    CHECK(ns[i] == at[i] * 1000 + (i == 0 ? 5000 : 0));
    sum += ns[i];
  }
  CHECK(sum == (nowUs - us) * 1000 + 5000 && at[level] && ds.moves > 10);
  ds.since = 0;
}

// The dispatch's measured work and the estimate have different lifetimes.
void testSaturation()
{
  using namespace schedutil;
  for (const uint32_t maxKhz : {4320000u, 3532800u}) {
    schedutil::CoreLoad core;
    core.running = true;
    core.stamp = 1000;
    core.wall = kUtilOne * kBoostPermille / 1000;
    const uint32_t low = maxKhz / 4;
    CHECK(core.demandKhz(1000, halfLife, low, maxKhz) < maxKhz);
    ++core.wall;
    CHECK(core.demandKhz(1000, halfLife, low, maxKhz) == maxKhz);
    core.running = false;
    core.fi = kUtilOne / 2;
    CHECK(core.demandKhz(1000 + halfLife, halfLife, low, maxKhz) == maxKhz * 5ull / 16);
    CHECK(!core.demandKhz(1000 + 40 * halfLife, halfLife, low, maxKhz));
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

// Replays: schedutil against the 12-13 snap (old, modelled here: the event rule "PELT wall busy >= 85 % -> the ceiling" and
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
  }
  unsigned level() const { return sched.domains[1].current; }
  void decide(uint64_t t)
  {
    auto &ds = sched.domains[1];
    auto &core = sched.cores[6];
    const schedutil::Policy policy{0, 15, true};
    unsigned target;
    if (old) {
      target = schedTarget(sched, ds, policy, t);
      const uint32_t busy = core.running ? schedutil::grow(core.wall, schedutil::kUtilOne,
                                                           schedutil::remains(t > core.stamp ? t - core.stamp : 0, halfLife))
                                         : 0;
      if (uint64_t(busy) * 1000u >= 850ull * schedutil::kUtilOne) target = 15;
    } else {
      target = schedTarget(sched, ds, policy, t);
    }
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
  sim->decide(t);
  uint64_t finished = 0;
  for (; !finished && t < 10000000; t += 100) {
    if (t % 1000 == 0) {
      // A quantum projects the run and never makes a handoff.
      sim->decide(t);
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
          core.contextSwitch(t, halfLife, nullptr, &sim->threads[0], scale(), 0);  // wakes at frame start
          sim->decide(t);
        }
      }
      if (t % 1000 == 0) {
        sim->busyMs[(t / 1000) % 64] = 0;
        sim->decide(t);
      }
      if (old && t % 5000 == 0) sim->pollSnap(t);
      sim->account(t, 100, cur >= 0);
      if (cur < 0) continue;
      const uint64_t did = uint64_t(CurveSim::kPrime[sim->level()]) * 100;
      backlog = backlog > did ? backlog - did : 0;
      segWork[seg] = segWork[seg] > did ? segWork[seg] - did : 0;
      if (!segWork[seg] || !backlog) {
        if (seg + 1 < 3 && backlog) {   // handoff to the next thread of the frame
          core.contextSwitch(t + 100, halfLife, &sim->threads[seg], &sim->threads[seg + 1], scale(), 0);  // wakes at handoff
          ++seg;
          cur = int(seg);
          sim->decide(t + 100);
        } else if (backlog) {           // still behind: the next frame's threads, no idle
          seg = 0;
          for (auto &v : segWork) v = backlog / 3 + 1;
          sim->threads[2] = ThreadLoad{};
          core.contextSwitch(t + 100, halfLife, &sim->threads[cur], &sim->threads[0], scale(), 0);
          cur = 0;
          sim->decide(t + 100);
        } else {                        // the frame is done: idle until the next one
          core.contextSwitch(t + 100, halfLife, &sim->threads[cur], nullptr, scale());
          cur = -1;
          sim->decide(t + 100);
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
                "%.1f ms, %u writes\n", r == &so ? "85% snap" : "schedutil", r->firstTopMs, r->topMs, r->topPct, r->meanMhz,
                r->doneMs, r->writes);
  for (const CurveResult *r : {&wo, &wn})
    std::printf("  replay weather (%s): first ceiling at %.1f ms, 4320 for %.0f ms (%.2f %%), mean %.0f MHz, late frames %llu of "
                "%llu, %u writes\n", r == &wo ? "85% snap" : "schedutil", r->firstTopMs, r->topMs, r->topPct, r->meanMhz,
                (unsigned long long)r->late, (unsigned long long)r->frames, r->writes);
  // 50% initial load reaches 90% after log2(5) half-lives. The clock
  // can get there earlier through frequency-invariant demand + headroom.
  CHECK(sn.firstTopMs > 0 && sn.firstTopMs <= std::ceil(std::log2(5.0) * halfLife / 1000));
  CHECK(sn.doneMs <= so.doneMs * 1.01);
  // Compare the first saturation, write count and frame budget under identical work.
  CHECK(wn.firstTopMs > wo.firstTopMs && wn.writes < wo.writes);
  CHECK(wn.frames == wo.frames && wn.late <= wo.late + wo.frames / 100);
}

// The input boost's immediate fastchannel ramp and window (Schedutil.h, boostInputNow): an HID event pushes both
// domains straight to their OPP-13 floor under the policy ceilings, the windows keep the floor in schedTarget, the
// 500 us up limit serialises the writes, and the window stays under the thermal cap.
void testInputBoost()
{
  CHECK(schedutil::kInputBoostFloorPerfKhz == 3072000 && schedutil::kInputBoostFloorPrimeKhz == 3801600);
  CHECK(schedutil::kMinUpRateLimitUs == 500 && schedutil::kDownRateLimitUs == 5000);
  scheduler.inputBoostDurationAbs = 200000;   // fixture mach ticks are us: 200 ms
  scheduler.domains[0].inputBoostFloorKhz = schedutil::kInputBoostFloorPerfKhz;
  scheduler.domains[1].inputBoostFloorKhz = schedutil::kInputBoostFloorPrimeKhz;
  for (unsigned d = 0; d < 2; ++d) {
    auto &ds = scheduler.domains[d];
    ds.policy = {0, 3, true};
    ds.current = 0;
    ds.inputBoostUntilAbs = 0;
    channels[d].wrote = false;
    channels[d].lastWriteUs = 0;
    channels[d].last = 0;
    words[d] = 0;
  }
  gSchedutil = 1;
  nowUs = 300000;
  boostInputNow();
  CHECK(words[0] == 40 && words[1] == 40);   // 3532.8 MHz Perf and 4320 MHz Prime reach the OPP-13 floors
  CHECK(scheduler.domains[0].current == 3 && scheduler.domains[1].current == 3);
  CHECK(scheduler.domains[0].inputBoostUntilAbs == 300000 + 200000);
  CHECK(schedTarget(scheduler, scheduler.domains[0], scheduler.domains[0].policy, nowUs + 1000) == 3);
  CHECK(schedTarget(scheduler, scheduler.domains[0], scheduler.domains[0].policy, nowUs + 200001) == 0);
  CHECK(schedTarget(scheduler, scheduler.domains[0], {0, 1, true}, nowUs + 1000) == 1);   // the thermal/policy cap wins
  // The 500 us up limit serialises the fastchannel: a second event within it does not write, one after it does.
  scheduler.domains[0].current = 0;
  words[0] = 0;
  channels[0].lastWriteUs = nowUs;   // just wrote at 300000
  channels[0].wrote = true;
  nowUs = 300200;
  boostInputNow();
  CHECK(words[0] == 0 && scheduler.domains[0].current == 0);
  nowUs = 300600;
  boostInputNow();
  CHECK(words[0] == 40 && scheduler.domains[0].current == 3);
  // clearInputBoost (the thermal side's gate) drops the window at once.
  scheduler.domains[0].current = 0;
  clearInputBoost();
  CHECK(scheduler.domains[0].inputBoostUntilAbs == 0);
  CHECK(schedTarget(scheduler, scheduler.domains[0], scheduler.domains[0].policy, nowUs + 1000) == 0);
  // A zero window disables the ramp.
  scheduler.inputBoostDurationAbs = 0;
  scheduler.domains[0].inputBoostFloorKhz = schedutil::kInputBoostFloorPerfKhz;
  channels[0].wrote = false;
  words[0] = 0;
  boostInputNow();
  CHECK(words[0] == 0 && scheduler.domains[0].inputBoostUntilAbs == 0);
  scheduler.domains[0].inputBoostFloorKhz = 0;
  scheduler.domains[1].inputBoostFloorKhz = 0;
  scheduler.domains[0].policy = {0, 3, true};
  scheduler.domains[1].policy = {0, 3, true};
}

int main()
{
  setup();
  testProjection();
  testFloor();
  testEvents();
  testBusy();
  testLoadArm();
  testStallWatch();
  testResidency();
  testSaturation();
  testCurveReplays();
  testInputBoost();
  testDrain();
  std::printf("schedutil_host: %u checks passed\n", checks);
}
