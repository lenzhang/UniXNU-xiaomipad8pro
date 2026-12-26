// SPDX-License-Identifier: GPL-2.0-or-later
// The thermal thread stands still in the middle of a pass. PianoThermal.cpp is compiled whole, as it ships, against the kernel names
// in thermal_stall_kernel.h; around it a virtual clock, the CPUCP (its mailbox and both FastChannels), eight cores with the
// scheduler's callbacks and a die that heats as the recorded ones did. For every place in a pass where the thread can stop (each
// kernel call, register access and mailbox step it makes) the process forks, and in the child the thread stops there.
// test_thermal_stall.py builds and runs it.
//
// The die, from the consoles of the recorded tablet runs:
//   eight loops, 45 C -> 104 C  295 / 287 C/s  pad1-v6ab-s94bcand-93u4br-20261225-234317/S94/thload/samples.txt lines 11-12
//                               299 C/s        pad1-v6ab-s94busbl-93u4br-20261225-213341/S94/thload/samples.txt lines 11-12
//                               274 C/s        pad2-w233legB-20261226-062728/load-B-L/samples.txt lines 11-12
//   near the trip, controlled   62 C/s         s94bcand lines 130-131;  46 C/s load-B-L line 419;  highest reading 106.5 C
//   one prime core              ~210 C/s       34.5 -> 91 C in 0.26 s (docs/drivers/thermal.md, the Ubuntu reference); 1 Hz rows of
//                                              run-B-1/02c-cp-timing-score-cpu1-DL_inst.log line 497: 37.8 -> 101.5 C within 1 s
//   95 C held, board 46.5 C     2078 / 2092 MHz on all cores (s94bcand from 180 s): a rise of 48.5 C at the firmware's cost figures
//                               of those levels (run B's console lines 980 and 1012)
//   cooling                     94.2 -> 76.4 C in 212 ms (load-B-L lines 911-913)
// One pole of 0.66 s with the rise proportional to the cost gives all of them.
#include <array>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include "thermal_stall_kernel.h"
#include "PianoThermal.cpp"

namespace {
constexpr uint64_t kUs = 1000, kMs = 1000 * kUs, kSec = 1000 * kMs;
constexpr uint64_t kRxPage = 0x16430000;               // the level words the firmware describes for LEVEL_GET: slots 3 and 4 (pad2-gbdec-20261225-151829)
constexpr uint64_t kMbox = scmi::kMboxTx, kFcPage = scmi::kCpucpDcvsPage;

const std::vector<uint32_t> kMhz[2] = {
    {384000, 556800, 748800, 960000, 1152000, 1363200, 1555200, 1785600, 1996800, 2227200, 2400000, 2745600, 2918400, 3072000, 3321600, 3532800},
    {1017600, 1209600, 1401600, 1689600, 1958400, 2246400, 2438400, 2649600, 2841600, 3072000, 3283200, 3513600, 3801600, 4089600, 4204800, 4320000}};
// The firmware's cost per level; the ends the console cut off are continued with the last slope's growth.
const double kCost[2][16] = {
    {12000, 18000, 25500, 34500, 43500, 54000, 64000, 76840, 92332, 111641, 128000, 163633, 186777, 207000, 243000, 280000},
    {47848, 61614, 76137, 101311, 124609, 154876, 181596, 208135, 237538, 283670, 327177, 380207, 472520, 560000, 600000, 640000}};
constexpr double kHold[2] = {98700, 138000}, kRise = 48.5, kTau = 0.66;   // cost of 2078 and 2092 MHz
constexpr double kOwn = 0.7, kOther = 0.3, kOnePrime = 0.9;               // one core's own spot is nearly as hot as its cluster's

enum class Ctx { thread, callback, call, setup };
enum class Load { none, eight, prime };
enum class End { late, woken, paused };               // the stall lasts its time, or ends with the new wake-up, or when a callback stands still
enum class Stand { off, spin, dead };                 // the thread is on no core; on one that takes interrupts; on one that does not
enum class Pause { none, lock, write, sensors };      // where a callback stands still once

#if STALL_WATCH == 2
stall::Stage stageNow() { return stall::stageOf(gStallStages.now()); }
#elif defined(STALL_WATCH)
stall::Stage stageNow() { return gStallStages.now(); }
#endif

struct Result {                                       // shared with the parent, one per place
  double peak, blind, high;
  uint32_t places, faster;                             // of one pass: its places, its own FastChannel writes over the safe level
  char where[96], failed[200];
};

bool gMessages = false;                                // -m: a firmware without a FastChannel for LEVEL_GET
struct World {
  uint64_t now = 1000 * kSec, threadNs = 0, active[8] = {};
  Ctx ctx = Ctx::setup;
  unsigned cpu = 2;                                   // the core of whoever runs
  static constexpr unsigned kThreadCpu = 2;
  Load load = Load::none;
  double board = 45, die[2] = {47, 47}, peak = 0;
  bool unreadable = false;
  uint64_t quantum[8], dieAt = 0;
  schedutil::ThreadLoad work[8] = {}, own{};
  perfcontrol_thread_data data[8], ownData{7, &own}, idle{PERFCONTROL_CLASS_IDLE, nullptr};
  // the CPUCP
  unsigned level[2] = {3, 3};
  uint32_t fcNext[2] = {};
  uint64_t fcAt[2] = {}, replyAt = 0;
  uint64_t lateNs = 0;                                // how long it takes with a mailbox request (0: as measured)
  bool lowered = false;                                // the mailbox has been dead for long, the clocks went by FastChannel
  bool strict = false;                                // it looks at a FastChannel word for a change only
  uint32_t fcSeen[2] = {~0u, ~0u};
  unsigned mailboxSets = 0, mailboxGets = 0;
  int word[2] = {-1, -1};                              // the firmware's level word stands at this, whatever the level is (-1: it is the level)
  // the interrupt path and the thread's wait
  uint32_t epoch = 0;
  bool pending = false;
  int band = 0;
  // the stall
  int places = -1, stopAt = -1;
  bool stalled = false, sensorsFree = true;            // the thread does not stand in the sensors' registers
  bool readable = true;                                // ... in none of the stops
  End end = End::late;
  Stand stand = Stand::off;
  uint64_t firstBack = 0;
  uint64_t secondAt = 0;                               // when the console had the second stall
  int again = -1;                                      // stops once more, so many places after it is back
  bool fromTop = false;
  bool early = false;                                  // the first time before the pass began
  bool settled = false;                                // it stood after the pass had been settled
  bool nextPass = false;                               // or in the pass after
  uint64_t loadAfter = 0, gpuAfter = 0, loadAt = 0, gpuAt0 = 0;   // work begins so long after the stop
  uint64_t lateAtStop = 0;                             // the firmware takes a request in flight at the stop so much later
  int eventIn = -1;                                    // places until `event`, which comes that long before the stop
  std::function<void()> event;
  uint64_t stallNs = 3 * kSec, stoppedAt = 0, backAt = 0, calledAt = 0;
  std::string where;
  // measures
  uint64_t readAt = 0, blindNs = 0, highNs = 0, highFrom = 0;
  Result *counting = nullptr;                          // only count the places
  bool halted = false, parked = false, verbose = false, log = false;
  std::vector<std::string> lines;
  std::function<void()> passTop;
  uint64_t until = 0;

  World()
  {
    for (unsigned i = 0; i < 8; ++i) {
      data[i] = {7, &work[i]};
      quantum[i] = now + (i + 1) * 1100 * kUs;
    }
    readAt = dieAt = now;
  }
  // the GPU: its DCVS thread closes a window every 20 ms, and every 200 ms asks for the CPU's clock when it follows it
  bool gpu = false, follows = false;
  uint64_t gpuAt = 0, notedAt = 0, worksFrom = 0;      // worksFrom: since when anything heats the die
  // the cores' signals (ArmCpu's count)
  bool signalled[8] = {};
  // a callback that stands still, on a stack of its own
  Pause pause = Pause::none;
  bool paused = false;
  uint64_t heldWrite[2] = {};                          // when the watch last wrote
  bool holdRace = false;
  bool runs(unsigned c) const { return load == Load::eight || (load == Load::prime && c == 6); }

  // ---- the die
  double target(unsigned d) const
  {
    double share[2];
    for (unsigned k = 0; k < 2; ++k)
      share[k] = load == Load::none ? 0.01 : load == Load::prime ? (k ? kOnePrime * kCost[1][level[1]] / kHold[1] : 0.02) : kCost[k][level[k]] / kHold[k];
    return board + kRise * (kOwn * share[d] + (load == Load::prime ? 0.12 : kOther) * share[!d]);
  }
  void heat()
  {
    const double dt = double(now - dieAt) / 1e9;
    dieAt = now;
    for (unsigned d = 0; d < 2; ++d) die[d] += (target(d) - die[d]) * (1 - std::exp(-dt / kTau));
    const double hot = std::max(die[0], die[1]);
    peak = std::max(peak, hot);
    show();
    // the threshold interrupts at 85 C, the junction trip and the cut
    const int32_t trip = gThermal ? gThermal->junctionTrips_.hotDeci : 950;
    const int b = hot >= 115 ? 3 : hot * 10 >= (trip ? trip : 950) ? 2 : hot >= 85 ? 1 : 0;
    if (b > band && gThermal && armed) {
      upper();
    }
    band = b;
  }
  void upper()                                         // as uplowHandler
  {
    pending = true;
#ifdef STALL_WATCH
    gStall.pull(now, stall::Pace::hot);
#endif
    ++epoch;
  }
  bool armed = false;                                  // the windows are set
  PianoThermal *gThermal = nullptr;
  void show()
  {
    for (unsigned c = 0; c < kControllers; ++c) {
      auto *reg = reinterpret_cast<volatile uint32_t *>(hostPage(kMap[c].tm) + kTmStatus);
      for (unsigned s = 0; s < kMap[c].count; ++s) {
        const bool cpuZone = c < 2 && s >= kMap[c].cpuFirst && s <= kMap[c].cpuLast;
        const double t = cpuZone ? die[c] - (s & 1) : board + 8;
        const int32_t sample = pressureRecord ? (c == pressureController && s == pressureSensor ? pressureDeci : pressureBackground) : int32_t(t * 10);
        reg[s] = unreadable ? 0 : kStatusValid | (uint32_t(sample) & 0xfff);
      }
    }
  }

  // ---- the CPUCP
  uint32_t *shm() { return reinterpret_cast<uint32_t *>(hostPage(scmi::kShmemTx)); }
  void reply(int32_t status, std::vector<uint32_t> v)
  {
    uint32_t *m = shm();
    m[scmi::kPayload / 4] = uint32_t(status);
    for (unsigned i = 0; i < v.size(); ++i) m[scmi::kPayload / 4 + 1 + i] = v[i];
    m[scmi::kLength / 4] = uint32_t(8 + 4 * v.size());
  }
  void serve()
  {
    uint32_t *m = shm();
    const uint32_t *in = &m[scmi::kPayload / 4];
    const uint32_t a0 = in[0], a1 = in[1];
    const auto name = [](unsigned d) { return d ? 0x3143434eu : 0x3043434eu; };
    switch (scmi::decodeHeader(m[scmi::kHeader / 4]).message) {
      case scmi::kVersion: reply(0, {0x40000}); break;
      case scmi::kAttributes: reply(0, {2, 0, 0, 0}); break;
      case scmi::kMessageAttributes: reply(0, {scmi::kMsgFastChannel}); break;
      case scmi::kDomainAttributes:
        reply(0, {scmi::kDomSetLevel | scmi::kDomLevelIndexing | scmi::kDomFastChannel, 0, a0 ? 4089600u : 3532800u, a0 ? 13u : 15u, name(a0), 0, 0, 0});
        break;
      case scmi::kDescribeLevels: {
        std::vector<uint32_t> v{a1 >= 16 ? 0u : std::min(16 - a1, 8u) | (16 - a1 - std::min(16 - a1, 8u)) << 16};
        for (unsigned j = a1; j < std::min(a1 + 8, 16u); ++j) v.insert(v.end(), {100 + j, uint32_t(kCost[a0][j]), 30, kMhz[a0][j], j});
        reply(0, v);
        break;
      }
      case scmi::kDescribeFastchannel:                  // both without a doorbell; LEVEL_SET 45 us
        if (a1 == scmi::kLevelSet) reply(0, {0, 45, uint32_t(kFcPage + 0x100 + 16 * a0), 0, 4, 0, 0, 0, 0, 0, 0});
        else if (a1 == scmi::kLevelGet && !gMessages) reply(0, {0, 0, uint32_t(kRxPage + 0x118 + 8 * a0), 0, 4, 0, 0, 0, 0, 0, 0});
        else reply(-1, {});
        break;
      case scmi::kLevelGet: ++mailboxGets; reply(0, {level[a0]}); break;
      case scmi::kLevelSet:
        level[a0] = a1;
        asked[a0] = -1;
        fcAt[a0] = 0;
        ++mailboxSets;
        if (log) std::printf("%10.4f mailbox %u %u\n", double(now) / 1e9, a0, a1);
        reply(0, {});
        break;
      default: reply(-1, {}); break;
    }
    m[scmi::kChanStatus / 4] = scmi::kStatusFree;
  }
  int asked[2] = {-1, -1};                             // the level of a mailbox request it has not taken yet
  void firmware()
  {
    auto *bell = reinterpret_cast<volatile uint32_t *>(hostPage(kMbox) + scmi::kDoorbell);
    if (*bell) {
      *bell = 0;
      const uint32_t *m = shm();
      if (scmi::decodeHeader(m[scmi::kHeader / 4]).message == scmi::kLevelSet) asked[m[scmi::kPayload / 4] & 1] = int(m[scmi::kPayload / 4 + 1]);
      replyAt = now + (lateNs ? lateNs : 150 * kUs);
    }
    if (replyAt && now >= replyAt) {
      replyAt = 0;
      serve();
    }
    for (unsigned d = 0; d < 2; ++d)
      if (fcAt[d] && now >= fcAt[d]) {
        fcAt[d] = 0;
        if (!strict || fcSeen[d] != fcNext[d]) level[d] = fcNext[d];
        fcSeen[d] = fcNext[d];
      }
    for (unsigned d = 0; d < 2; ++d) *reinterpret_cast<volatile uint32_t *>(hostPage(kRxPage + 0x118 + 8 * d)) = word[d] >= 0 ? unsigned(word[d]) : level[d];
  }
  void fastWrite(const volatile uint32_t *word)        // the CPUCP reads the word 8 ms later at the most
  {
    for (unsigned d = 0; d < 2; ++d)
      if (uintptr_t(word) == hostPage(kFcPage + 0x100 + 16 * d)) {
#ifdef STALL_WATCH
        // The watch has the clusters: until the thread has read the sensors again nobody writes a faster level.
        if (backAt && readAt <= backAt && gStallActs && kMhz[d][*word] > (d ? 1689600u : 1785600u)) fail("a FastChannel write over the held level");
#endif
        if (ctx == Ctx::callback && stalled) heldWrite[d] = now;
        if (lowered && ctx == Ctx::callback && stalled && *word > std::max(gThermal->set_[d], 1u)) fail("the watch writes a faster level than the thread did without an answer");
        if (ctx == Ctx::callback && stalled && asked[d] >= 0 && int(*word) > std::max(asked[d], 1)) fail("the watch writes a faster level than the request in flight");
        if (gThermal && ctx != Ctx::callback && gThermal->retry_[d].uncertain() && *word > std::max(gThermal->set_[d], 1u)) fail("a rise over the FastChannel while a request has no answer");
        fcNext[d] = *word;
        if (!fcAt[d]) fcAt[d] = now + 8 * kMs;
      }
  }

  // ---- time
  template <class F> void as(Ctx c, unsigned on, F f)
  {
    const Ctx was = ctx;
    const unsigned core = cpu;
    const int spin = hostSpin;
    ctx = c;
    cpu = on;
    hostSpin = 0;
    if (c == Ctx::callback && pause != Pause::none && !paused && stalled) onOwnStack(f);
    else {
      f();
      if (hostSpin) fail("a spin lock held at the end of a callback");
    }
    hostSpin = spin;
    ctx = was;
    cpu = core;
  }
  // One of the two stacks runs at a time. The callback's ends, or stands still where `pause` says until resume().
  std::mutex baton;
  std::condition_variable turn;
  std::thread other;
  bool otherRuns = false, otherDone = false;
  Ctx keptCtx = Ctx::callback;
  unsigned keptCpu = 0;
  int keptSpin = 0;
  uint64_t pausedAt = 0;
  bool storm = false;                                  // device interrupt 778 again and again while the thread stands
  unsigned tries = 0;                                  // before the lock of the second cluster
  bool beforeLock = false, idleSoon = false;           // the work ends with it, so that the next pass finds a cool die
  unsigned passesBack = 0;                             // passes begun since the thread came back, and when the last one was
  uint64_t passAt = 0, topAt = 0;
  template <class F> void onOwnStack(F f)
  {
    otherRuns = true;
    otherDone = false;
    other = std::thread([this, f] {
      std::unique_lock lock(baton);
      f();
      if (hostSpin) fail("a spin lock held at the end of a callback");
      otherRuns = false, otherDone = true;
      turn.notify_all();
    });
    wait();
  }
  void wait()
  {
    std::unique_lock lock(baton);
    turn.wait(lock, [this] { return !otherRuns; });
    lock.unlock();
    if (otherDone) other.join(), other = {};
  }
  void standStill()                                    // on the callback's stack
  {
    pause = Pause::none;
    paused = true;
    pausedAt = now;
    if (log) std::printf("%10.4f a callback on cpu%u stands still\n", double(now) / 1e9, cpu);
    keptCtx = ctx, keptCpu = cpu, keptSpin = hostSpin;
    otherRuns = false;
    std::unique_lock lock(baton, std::adopt_lock);
    turn.notify_all();
    turn.wait(lock, [this] { return otherRuns; });
    lock.release();
    ctx = keptCtx, cpu = keptCpu, hostSpin = keptSpin;
  }
  void resume()
  {
    if (!paused) return;
    paused = false;
    if (log) std::printf("%10.4f the callback goes on\n", double(now) / 1e9);
    const Ctx c = ctx;
    const unsigned core = cpu;
    const int spin = hostSpin;
    {
      std::unique_lock lock(baton);
      otherRuns = true;
      turn.notify_all();
    }
    wait();
    ctx = c, cpu = core, hostSpin = spin;
    if (beforeLock) heldWrite[1] = now;
  }
  void events()
  {
    firmware();
    if (loadAt && now >= loadAt) loadAt = 0, setLoad(Load::eight);
    if (idleSoon) idleSoon = false, setLoad(Load::none);
    if (gpuAt0 && now >= gpuAt0) gpuAt0 = 0, gpu = true, gpuAt = now;
    if (now - dieAt >= 250 * kUs) heat();
    for (unsigned c = 0; c < 8; ++c) {
      if (now < quantum[c]) continue;
      quantum[c] = now + 10 * kMs;
      if (stalled && stand != Stand::off && c == kThreadCpu) {   // the thread's own quantum, on a core that still takes the timer
        if (stand == Stand::spin && hostSched) as(Ctx::callback, c, [&] { hostSched->state_update(QUANTUM_EXPIRY, c, now, 0, &ownData, nullptr); });
        continue;
      }
      if (runs(c) && !(threadOn && c == kThreadCpu)) {
        active[c] += 10 * kMs;
        if (hostSched) as(Ctx::callback, c, [&] { hostSched->state_update(QUANTUM_EXPIRY, c, now, 0, &data[c], nullptr); });
      } else if (!runs(c) && c == 7 && hostSched) {     // the idle cores' own little events
        as(Ctx::callback, c, [&] { hostSched->csw(CONTEXT_SWITCH, c, now, 0, &idle, &idle, nullptr, nullptr); });
      }
    }
    for (unsigned c = 0; c < 8; ++c)
      if (signalled[c] && !(stalled && stand == Stand::dead && c == kThreadCpu)) signalled[c] = false, armcpu_core_sgi[c] = armcpu_core_sgi[c] + 1;
    if (gpu && now - gpuAt >= 20 * kMs) gpuAt = now;
    if (gpu && follows && now - notedAt >= 200 * kMs) {
      notedAt = now;
      as(Ctx::call, 5, [&] { gpuWorkNotice(now / kMs); });
    }
    if (!hostCalls.empty() && !callAt) callAt = now + 60 * kUs;
    if (callAt && now >= callAt) {
      callAt = 0;
      auto calls = std::move(hostCalls);
      hostCalls.clear();
      for (auto *c : calls) {
        c->pending = false;
        as(Ctx::call, 1, [&] { c->func(c->arg, nullptr); });
        if (stalled) calledAt = now;
      }
    }
#ifdef STALL_WATCH
    // While the callbacks own a cluster they know the level it was last told.
    // A hold ends with a reading that was taken after the watch wrote it.
    if (gThermal)
      for (unsigned d = 0; d < 2; ++d) {
        const bool on = gThermal->sched_.domains[d].held.on;
        if (wasHeld[d] && !on && readAt <= heldWrite[d]) fail("a hold ends with a reading older than its write");
        wasHeld[d] = on;
      }
    if (gThermal && !hostSpin && !paused && !strict)
      for (unsigned d = 0; d < 2; ++d) {
        const auto &ds = gThermal->sched_.domains[d];
        if (ds.policy.enabled && ds.current != (fcAt[d] ? fcNext[d] : level[d])) fail("the callbacks do not know the level of their cluster");
      }
#endif
    // back, and fast again before anyone has read the sensors
    if (backAt && !stalled && readAt <= backAt && (kMhz[0][level[0]] > 1785600 || kMhz[1][level[1]] > 1689600)) staleNs += now - stepAt;
    stepAt = now;
    // how long nobody has read the sensors, and how long the clock has stood above the level that holds the die
    if (!worksFrom && (load != Load::none || gpu)) worksFrom = now;
    if (worksFrom) {
      if (stalled) blindNs = std::max(blindNs, now - std::max({readAt, stoppedAt, worksFrom}));
      const bool above = kMhz[0][level[0]] > 1785600 || kMhz[1][level[1]] > 1689600;
      if (stalled && !above) highFrom = 0;
      else if (stalled && !highFrom) highFrom = now;
      if (highFrom) highFrom = std::max(highFrom, worksFrom);
      if (stalled && highFrom) highNs = std::max(highNs, now - highFrom);
    }
  }
  uint64_t callAt = 0;
  bool wasHeld[2] = {};
  bool threadOn = false, charging = true;
  uint64_t staleNs = 0, stepAt = 0;
  unsigned levelBack[2] = {};                          // when the thread came back
  bool haltedBack = false, parkedBack = false;
  void run(uint64_t to)
  {
    while (now < to) {
      now = std::min(to, now + 50 * kUs);
      events();
    }
  }
  void switchThread(bool on)
  {
    threadOn = on;
    auto *other = runs(kThreadCpu) ? &data[kThreadCpu] : &idle;
    if (hostSched) as(Ctx::callback, kThreadCpu, [&] { hostSched->csw(CONTEXT_SWITCH, kThreadCpu, now, 0, on ? other : &ownData, on ? &ownData : other, nullptr, nullptr); });
  }
  void setLoad(Load l)
  {
    const Load was = load;
    for (unsigned c = 0; c < 8; ++c) {
      load = was;
      const bool before = runs(c);
      load = l;
      if (before == runs(c) || (threadOn && c == kThreadCpu) || !hostSched) continue;
      as(Ctx::callback, c, [&] { hostSched->csw(CONTEXT_SWITCH, c, now, 0, before ? &data[c] : &idle, before ? &idle : &data[c], nullptr, nullptr); });
    }
    load = l;
    if (l == Load::none && !gpu) worksFrom = 0;
  }

  // ---- the stall: ready and not dispatched, or on a core without progress; everything else goes on
  void stop(const char *what)
  {
    stopAt = -1;
    stalled = true;
    where += (where.empty() ? "" : ", again ") + std::string(what);
    if (log) std::printf("%10.4f the thread stands: %s\n", double(now) / 1e9, what);
    if (loadAfter) loadAt = now + loadAfter, loadAfter = 0;
    if (gpuAfter) gpuAt0 = now + gpuAfter, gpuAfter = 0;
    if (lateAtStop && replyAt) replyAt = now + lateAtStop;
    lateAtStop = 0;
#ifdef STALL_WATCH
    sensorsFree = stall::sensorsFree(stageNow());
    readable &= sensorsFree;
#endif
#if STALL_WATCH == 2
    // Whatever another thread or driver, or a register, can hold up has a stage of its own.
    const auto at = stageNow();
    for (const char *k : {"mutex", "registry", "log", "sensor", "processor", "register", "delay"})
      if (!std::strcmp(what, k) && (at == stall::Stage::work || at == stall::Stage::inputs || at == stall::Stage::plan || at == stall::Stage::report ||
                                    at == stall::Stage::pause || at == stall::Stage::resume || at == stall::Stage::settle))
        fail(std::string("a ") + what + " in stage " + stall::stageName(at));
#endif
    stoppedAt = now;
#if STALL_WATCH == 2
    if (!backAt) settled = gStall.passEnd() > topAt;
    if (!backAt) early = stageNow() == stall::Stage::park || stageNow() == stall::Stage::wait;
#endif
    calledAt = 0;
    highFrom = 0;
    if (stand != Stand::off && !threadOn) stand = Stand::off;   // not dispatched after its wait
    const uint64_t to = now + stallNs;
    if (threadOn && stand == Stand::off) switchThread(false);
    while (now < to && !(end == End::woken && calledAt) && !(end == End::paused && paused)) run(now + 50 * kUs);
    if (threadOn) threadNs += now - stoppedAt;
    if (atBack) atBack();
    stalled = false;
    if (!backAt) firstBack = now;
    backAt = now;
    levelBack[0] = level[0], levelBack[1] = level[1];
    haltedBack = halted, parkedBack = parked;
    if (end == End::woken && !calledAt) fail("no new wake-up");
    if (end == End::paused && !paused && sensorsFree) fail("no callback stood still");
    if (!threadOn) switchThread(true);
  }
  std::function<void()> atBack;                        // the end of the stall, before the thread does anything
  void fail(const std::string &why);
};
World w;
Result *gResult;

void World::fail(const std::string &why)
{
  if (log) std::printf("%10.4f FAILED %s\n", double(now) / 1e9, why.c_str());
  if (gResult && !gResult->failed[0]) std::snprintf(gResult->failed, sizeof gResult->failed, "%s", why.c_str());
  if (!gResult) std::printf("FAILED: %s\n", why.c_str());
}
struct Over {};
}  // namespace

int hostSpin;
uint64_t hostNow() { return w.now; }
unsigned hostCpu() { return w.cpu; }
uint64_t hostRuntime() { return w.threadNs; }
uint64_t hostActive(unsigned cpu) { return w.active[cpu]; }
bool hostIsThread() { return w.ctx == Ctx::thread; }
uint64_t hostGpuLoad() { return w.gpu ? PianoGpuLoad{900, 800}.pack(w.gpuAt) : 0; }
void hostSignal(unsigned cpu) { w.signalled[cpu] = true; }
void hostTry()
{
#ifdef STALL_WATCH
  if (w.ctx == Ctx::callback && w.pause == Pause::lock && w.stalled && gStall.due().at && w.now > gStall.due().at && w.tries++) w.beforeLock = w.idleSoon = true, w.standStill();
#endif
}
uint64_t armcpu_spi_count(uint32_t id)
{
  if (id == 297) return 0xfffffffeull;                 // a busy one from before, about to wrap in 32 bits
  if (id != 778 || !w.storm || !w.stoppedAt) return 0;
  return ((w.stalled ? w.now : w.backAt) - w.stoppedAt) / (20 * kUs);
}
void hostUnpause()
{
  if (!w.paused) return;
  w.run(w.now + 5 * kMs);                              // it spins that long: the hypervisor gave the core away in the write
  w.resume();
}
void hostHold(bool on)
{
#ifdef STALL_WATCH
  if (on || w.ctx != Ctx::thread || !w.holdRace || !gStall.holding()) return;
  w.holdRace = false;
  w.run(w.now + 80 * kMs);                             // another core's callback looks just now
#endif
}
void hostTouch(const char *what, uint64_t ns)
{
  if (!std::strcmp(what, "sensor")) w.readAt = w.now;
  if (!std::strcmp(what, "sensor") && w.stalled && !w.sensorsFree) w.fail("a second core reads the registers the thread stands in");
  if (w.ctx == Ctx::callback && std::strcmp(what, "sensor") && std::strcmp(what, "clock") && std::strcmp(what, "spin lock") && std::strcmp(what, "register"))
    w.fail(std::string("a callback uses ") + what);
  if (w.ctx == Ctx::callback && w.pause == Pause::sensors && w.stalled && w.heldWrite[1] > w.stoppedAt && !std::strcmp(what, "sensor")) w.standStill();
  if (w.ctx != Ctx::thread) return;
  // The callback goes on when the next pass has read the sensors, and before that pass uses the reading.
  if (w.paused && w.beforeLock && w.passesBack && w.readAt > w.passAt && !std::strcmp(what, "spin lock")) w.resume();
  w.threadNs += ns;
  if (hostSpin) { w.now += ns; return; }              // interrupts are off: nothing stops the thread here
  w.run(w.now + ns);
  if (w.places >= 0 && w.eventIn >= 0 && w.eventIn-- == 0) w.event();
  if (w.again >= 0 && w.backAt && w.again-- == 0) {
    w.end = End::late;
    w.stop(what);
  }
  if (w.places >= 0 && w.places++ == w.stopAt) w.stop(what);
}
void hostWait(uint64_t ns)
{
  if (w.ctx != Ctx::thread) std::abort();
  w.switchThread(false);
  w.run(w.now + ns);
  w.switchThread(true);
}
void hostLog(const char *line)
{
  if (w.ctx == Ctx::callback) w.fail("a callback logs");
  if (w.log) std::printf("%10.3f %s", double(w.now) / 1e9, line);
  w.lines.push_back(line);
  if (std::strstr(line, "] STALL 2") && !w.secondAt) w.secondAt = w.now;
}
bool gNoShutdown;
bool hostBootArg(const char *name, uint32_t &value)
{
  if (gNoShutdown && !std::strcmp(name, "piano-thermal-shutdown")) return value = 0, true;
  if (std::strcmp(name, "piano-cpufreq-boost")) return false;
  value = 0;                                          // no boot boost: the scenes start long after it
  return true;
}
void hostHalt(const char *) { w.halted = true; if (w.ctx == Ctx::callback) w.fail("the halt is called in a callback"); }
void hostPark() { w.parked = true; }
bool hostSensor(uintptr_t va)
{
  for (unsigned c = 0; c < kControllers; ++c)
    if (va - hostPage(kMap[c].tm) < kTmBytes) return true;
  return false;
}
void hostFcWrite(const volatile uint32_t *word)
{
  if (w.counting && w.ctx == Ctx::thread && kMhz[uintptr_t(word) == hostPage(kFcPage + 0x100) ? 0 : 1].at(*word) > 1785600) ++w.counting->faster;
  if (w.log) std::printf("%10.4f FC %d %u ctx %d\n", double(w.now) / 1e9, int(uintptr_t(word) != hostPage(kFcPage + 0x100)), *word, int(w.ctx));
  w.fastWrite(word);
#ifdef STALL_WATCH
  if (w.ctx == Ctx::callback && w.pause == Pause::write && w.stalled && gStall.late(w.now) && uintptr_t(word) == hostPage(kFcPage + 0x100 + 16)) {
    w.standStill();
    w.heldWrite[1] = w.now;
  }
#endif
}

// ---- the other objects of the kext
namespace pianothermal::adc {
uint32_t hookLevel() { return 1; }
perf::Skin hookSkin(int32_t milliC[5], uint32_t &validMask)
{
  hostTouch("registry", 200);
  for (unsigned i = 0; i < 5; ++i) milliC[i] = 34000;
  if (pressureRecord) milliC[perf::kSkinQuiet] = pressureQuiet;
  validMask = perf::kSkinMask;
  return {true, 34000, perf::kSkinMask};
}
void hookStart(IOService *, uint32_t, uint32_t) {}
bool hookBoardTemps(void *) { return false; }
bool hookGpuTemps(void *) { return false; }
bool hookSkinTemps(void *, uint32_t) { return false; }
}  // namespace pianothermal::adc
namespace pianothermal::cpuBus {
void start(Peak) {}
void need()
{
  if (hostSpin) { std::printf("the memory is told under a spin lock\n"); std::abort(); }
}
void allow(bool) {}
void park() {}
void resume() {}
Status status() { return {}; }
}  // namespace pianothermal::cpuBus
namespace pianothermal::irq {
uint32_t hookLevel() { return 1; }
uint32_t hookRestMs() { return 1000; }
void hookStart(IOService *, const uintptr_t *, uint32_t, uint64_t) {}
void hookPolled(const Monitor &, const trips::Table &, uint64_t) { hostTouch("register", 5000); w.armed = true; w.pending = false; }
void hookTrips(const Monitor &, const trips::Table &) { hostTouch("register", 5000); }
void hookWoke() {}
View hookView() { return {w.armed, w.band > 0, w.band > 1, false}; }
bool hookPending() { return w.pending; }
uint32_t hookEpoch()
{
  if (w.passTop) w.passTop();
  w.topAt = w.now;
  if (w.fromTop) w.fromTop = false, w.places = 0;
  if (w.backAt && !w.stalled) ++w.passesBack, w.passAt = w.now;
  if (w.until && w.now >= w.until) throw Over{};
  return w.epoch;
}
void hookSleep(uint32_t ms, bool coalesce, const volatile bool *, uint32_t epoch)
{
  if (w.paused && w.ctx == Ctx::thread && !w.beforeLock) w.resume();   // the pass has ended: only now that callback goes on
  const bool counting = w.places >= 0;
  if (counting) ++w.places;
  if (w.counting) {
    w.counting->places = uint32_t(w.places);
    _exit(0);
  }
  w.switchThread(false);
  const uint64_t to = w.now + ms * kMs + (coalesce ? ms * kMs / 8 : 0);
  while (w.now < to && w.epoch == epoch) w.run(w.now + 50 * kUs);
  if (counting && w.eventIn >= 0 && w.eventIn-- == 0) w.event();
  if (counting && w.places - 1 == w.stopAt) w.stop("the wake-up, not dispatched");
  else w.switchThread(true);
  if (w.nextPass && w.backAt && (!w.settled || w.passesBack)) w.nextPass = false, w.again = 40;
  w.places = -1;
}
void hookKick() { if (hostSpin) w.fail("a wake-up under a spin lock"); ++w.epoch; }
int hookSuspendPrepare() { return 0; }
bool hookSuspendFinish() { return true; }
}  // namespace pianothermal::irq

namespace {
struct Source : IOService {
  OSObject *property(const char *k) override
  {
    if (!std::strcmp(k, "ExternalConnected")) return new OSBoolean(true);
    if (!std::strcmp(k, "CurrentCapacity")) return new OSNumber(90);
    return nullptr;
  }
};
struct Power : IOService {
  OSObject *property(const char *k) override
  {
    if (std::strcmp(k, "PianoCharge")) return nullptr;
    auto *d = new OSDictionary;
    const std::pair<const char *, uint64_t> v[] = {{"UptimeMs", w.now / kMs}, {"BatteryTempValid", 1}, {"BatteryTempDeciC", 340}, {"Pack0Valid", 1},
                                                  {"Pack0MA", w.charging ? 200u : 0u}, {"PackAgeMs", 100}, {"ContractValid", 1}, {"ContractMV", 9000}, {"SourceMA", 3000},
                                                  {"VBUS", 9000}, {"AppliedICL", 3000}};
    for (const auto &[key, n] : v) d->items[key] = new OSNumber(n);
    return d;
  }
};

PianoThermal *gT;
void boot()
{
  IOService::all()["IOPMPowerSource"] = new Source;
  IOService::all()["PianoPower"] = new Power;
  gT = new PianoThermal;
  readArgs();
  gT->start(nullptr);
  w.gThermal = gT;
  w.show();
  *reinterpret_cast<uint32_t *>(hostPage(scmi::kShmemTx) + scmi::kChanStatus) = scmi::kStatusFree;
  w.ctx = Ctx::thread;
  w.cpu = World::kThreadCpu;
  w.threadOn = true;
  gT->preparePolling();
}
void loop(uint64_t until)
{
  w.until = until;
  try {
    gT->pollLoop();
  } catch (const Over &) {
  }
}

std::string sysctlText(const char *name)
{
  const auto i = hostSysctls.find(name);
  if (i == hostSysctls.end()) return {};
  std::vector<char> text(8192);
  sysctl_req r{text.data(), text.size(), 0, nullptr, 0};
  const Ctx was = w.ctx;
  w.ctx = Ctx::setup;
  const int e = i->second->oid_handler(i->second, nullptr, i->second->oid_arg2, &r);
  w.ctx = was;
  return e ? std::string() : std::string(text.data());
}

// What must hold whatever the thread stood in.
constexpr double kCut = 115.0;
struct Scene {
  const char *name;
  Load load;
  std::function<bool()> when;                          // the pass whose places are taken
  End end = End::late;
  uint64_t stallNs = 3 * kSec;
  uint64_t warmNs = 0;                                 // under load before the first pass is considered
  double board = 45;
  std::function<void()> atStop, check;
  bool mayPass = false;                                // the die may go over the cut here
  double limitMs = 150;
  bool high = false;                                   // High Power: cool recovery, 95 / 92 C
  unsigned stride = 1;                                 // every how many places; 0: about 60 of them
  bool faster = false;                                 // the first pass in which the thread itself asks for a level over the safe one
  std::function<void(int)> begin;                      // at the top of that pass, with the place of the stop (-1: only counted)
  bool blindOk = false, noShutdown = false;
};

void child(const Scene &s, int place, Result *r)
{
  gResult = r;
  w.passTop = nullptr;
  w.places = -1, w.fromTop = true;                     // counted from the top of the pass, as in the pass without a stop
  w.stopAt = place;
  w.end = s.end;
  w.stallNs = s.stallNs;
  w.peak = 0;
  if (s.atStop) s.atStop();
  if (s.begin) s.begin(place);
  loop(w.now + s.stallNs * (w.again >= 0 || w.nextPass ? 2 : 1) + 200 * kMs);
  if (!w.backAt) w.fail("the thread did not stop");
  std::snprintf(r->where, sizeof r->where, "%s", w.where.c_str());
  r->peak = w.peak;
  r->blind = double(w.blindNs) / 1e6;
  r->high = double(w.highNs) / 1e6;
  char text[200];
  const double act = s.limitMs + 10 + 8 + 2;           // the limit, the next quantum, the CPUCP's own time, the model's steps
  if (w.peak >= kCut && !s.mayPass) std::snprintf(text, sizeof text, "the die reached %.1f C", w.peak), w.fail(text);
  if (r->high > act) std::snprintf(text, sizeof text, "the clock stood above the safe level for %.0f ms", r->high), w.fail(text);
  if (r->blind > act && w.readable && !s.blindOk) std::snprintf(text, sizeof text, "nobody read the sensors for %.0f ms", r->blind), w.fail(text);
  if (w.staleNs > 10 * kMs) std::snprintf(text, sizeof text, "back, and fast for %.0f ms before a reading", double(w.staleNs) / 1e6), w.fail(text);
  if (s.check) s.check();
  // The thread has the clock again: one level, known to all, and the way up is open.
  if (w.halted) return;
  loop(w.now + 1500 * kMs);
  w.gpu = false;
  if (w.strict)                                        // a word written twice may have been missed (docs section 18.9)
    for (unsigned d = 0; d < 2; ++d) w.level[d] = gT->sched_.domains[d].current;
  w.strict = false;
  if (w.board > 100) {                                 // still over the critical point: the halt is the thread's now
    if (gNoShutdown ? w.halted : !w.halted) w.fail(gNoShutdown ? "a halt that was switched off" : "back, and no halt over 125 C");
    return;
  }
  w.setLoad(Load::none);
  loop(w.now + 1500 * kMs);
  w.setLoad(Load::eight);
  unsigned best = 0;
  const uint64_t to = w.now + 1 * kSec;
  while (w.now < to) {
    loop(w.now + 5 * kMs);
    best = std::max(best, w.level[1]);
  }
  if (kMhz[1][best] < 4000000 && w.board <= 45) w.fail("the top level does not come back: " + std::to_string(kMhz[1][best]));
  w.setLoad(Load::none);
  loop(w.now + 1500 * kMs);
  for (unsigned d = 0; d < 2; ++d) {
    const auto &ds = gT->sched_.domains[d];
    if (w.level[d] != ds.current || ds.accounted != ds.current || gPd[d].set != ds.current)
      std::snprintf(text, sizeof text, "cluster %u: the firmware is at %u, the callbacks think %u, the account %u", d, w.level[d], ds.current, gPd[d].set),
          w.fail(text);
    if (!ds.policy.enabled) w.fail("the callbacks did not get the clock back");
  }
  if (hostSpin) w.fail("a spin lock is held");
}

constexpr unsigned kPlaces = 1 << 17;
bool gVerbose;
int gOnly = -1;
// Forks at every place of the first pass `when` accepts. True when all hold.
bool everyPlace(const Scene &s)
{
  gNoShutdown = s.noShutdown;
  boot();
  w.board = s.board;
  if (s.high) gT->profile_ = uint32_t(Profile::performance);
  loop(w.now + 1500 * kMs);
  w.setLoad(s.load);
  const uint64_t from = w.now + s.warmNs;
  bool ok = true, done = false;
  w.passTop = [&] {
    if (done || w.now < from || !s.when()) return;
    done = true;
    auto *shared = static_cast<Result *>(mmap(nullptr, kPlaces * sizeof(Result), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0));
    std::fflush(stdout);
    if (!fork()) {                                     // one pass without a stop: how many places it has
      w.counting = shared;
      w.places = 0;
      if (s.begin) s.begin(-1);
      w.passTop = nullptr;                             // the end of this function's own names
      return;
    }
    int status = 0;
    ::wait(&status);
    if (!WIFEXITED(status) || !shared->places) std::printf("  the pass without a stop died: %d\n", status), ok = false;
    const unsigned n = std::min(shared->places, kPlaces), stride = s.stride ? s.stride : n / 60 + 1;
    if (s.faster && !shared->faster) {
      munmap(shared, kPlaces * sizeof(Result));
      done = false;
      return;
    }
    unsigned failed = 0, running = 0;
    for (unsigned k = 0; k < n; ++k) {
      if (gOnly >= 0 ? k != unsigned(gOnly) : (n - 1 - k) % stride) continue;
      if (running == 2) { ::wait(&status); --running; }
      if (!fork()) {
        w.log = gVerbose;
        try { child(s, int(k), &shared[k]); } catch (const Over &) {}
        std::fflush(stdout);
        _exit(0);
      }
      ++running;
    }
    while (running--) {
      ::wait(&status);
      if (!WIFEXITED(status)) std::printf("  a child died: signal %d\n", WTERMSIG(status)), ok = false;
    }
    double peak = 0, blind = 0, high = 0;
    std::map<std::string, std::pair<unsigned, unsigned>> why;
    for (unsigned k = 0; k < n; ++k) {
      const Result &r = shared[k];
      if (gOnly >= 0 ? k != unsigned(gOnly) : (n - 1 - k) % stride) continue;
      peak = std::max(peak, r.peak), blind = std::max(blind, r.blind), high = std::max(high, r.high);
      if (!r.where[0]) std::snprintf(shared[k].failed, sizeof r.failed, "no result");
      if (r.failed[0]) {
        ++failed;
        auto &e = why[std::string(r.failed).substr(0, 24)];
        if (!e.first++) e.second = k;
      }
    }
    if (gT->junctionTrips_.hotDeci != 950) std::printf("%s: the trip is %d\n", s.name, gT->junctionTrips_.hotDeci), ok = false;
    std::printf("%s: %u places; die at the stop %.1f C; the highest die %.1f C, sensors unread %.0f ms, above the safe level %.0f ms: %s\n", s.name, n,
                std::max(w.die[0], w.die[1]), peak, blind, high, failed ? "FAILED" : "ok");
    for (const auto &[text, e] : why)
      std::printf("  %u x \"%s\", e.g. place %u (%s)\n", e.first, shared[e.second].failed, e.second, shared[e.second].where);
    ok = ok && !failed && n;
    throw Over{};
  };
  loop(w.now + 60 * kSec);
  if (!done) std::printf("%s: the pass never came\n", s.name);
  return ok && done;
}



// A long run without a stall: the watch must have nothing to do.
bool quiet(const char *name, Load load, uint64_t ns, bool high = false)
{
  boot();
  if (high) gT->profile_ = uint32_t(Profile::performance);
  w.charging = load != Load::none;
  loop(w.now + 1500 * kMs);
  w.setLoad(load);
  w.log = gVerbose;
  loop(w.now + ns);
  std::printf("%s: %llu s, the highest die %.1f C%s", name, (unsigned long long)(ns / kSec), w.peak, w.peak < kCut ? "" : ": FAILED");
  const bool cool = w.peak < kCut;
#ifdef STALL_WATCH
  const std::string text = sysctlText("piano_thermal_gap");
  const bool still = text.find("over=0 acted=0 ") != std::string::npos;
  std::printf("; %s%s\n", text.c_str(), still ? "" : ": FAILED");
  return cool && still;
#else
  std::printf("\n");
  return cool;
#endif
}

// The thread runs, but from `dead` on the firmware answers no mailbox request; FastChannel words it takes, a change only. The ladder and
// the cut hold all the same, nothing is raised, and once the mailbox answers the clocks come back.
struct Dead {
  const char *name;
  Load load = Load::eight;
  std::function<bool()> dead = [] { return true; };
  bool high = false;
  double board = 0;                                    // afterwards
  bool cut = false;                                    // ... which is over 115 C: the slowest levels, and no more
  uint64_t lateNs = 1000000 * kSec;                    // or an answer to each request, so late
  bool before = false;                                 // 3 s before the load: a level check is the first to be lost
  double hottest = 0;                                  // the die stays below: 112.1 C (112.3 with -m) on the merged tree
};
bool unanswered(const Dead &s)
{
  boot();
  if (s.high) gT->profile_ = uint32_t(Profile::performance);
  w.charging = true;
  w.strict = true;
  loop(w.now + 1500 * kMs);
  if (s.before) {
    w.lateNs = s.lateNs;
    loop(w.now + 3 * kSec);
  }
  w.setLoad(s.load);
  w.log = gVerbose;
  for (const uint64_t end = w.now + 60 * kSec; !s.dead();)
    if (w.now >= end) {
      std::printf("%s: FAILED: the scene does not begin\n", s.name);
      return false;
    } else loop(w.now + 1 * kMs);
  w.lateNs = s.lateNs;
  if (w.replyAt) w.replyAt = w.now + s.lateNs;
  if (s.board) w.board = s.board;
  w.peak = 0;
  bool above = false;
  w.passTop = [&, first = std::array{true, true}]() mutable {   // the pass that lost the request has gone slower itself
    for (unsigned d = 0; d < 2; ++d)
      if (gT->retry_[d].uncertain() && first[d]) first[d] = false, above |= gT->set_[d] > gT->governor_[d].ceiling(gT->power_);
  };
  loop(w.now + 2 * kSec);                               // time for the ladder's first steps
  unsigned most[2] = {}, booked[2] = {gT->set_[0], gT->set_[1]};
  // With late answers the levels swing between the slowest and the fastest: the least of the last 5 s, not one instant's.
  unsigned slow[2] = {~0u, ~0u};
  bool rose = false, lost = false;
  for (unsigned ms = 0; ms < 120000; ms += 5) {
    loop(w.now + 5 * kMs);
    for (unsigned d = 0; d < 2; ++d) {
      most[d] = std::max(most[d], w.level[d]);
      if (ms >= 115000) slow[d] = std::min(slow[d], std::max(w.level[d], 1u));   // 1 and 0 are the same request, written anew
      if (gT->retry_[d].uncertain()) lost = true, rose |= gT->set_[d] > booked[d] + 1;   // a word written again is one level off at the most
      booked[d] = gT->retry_[d].uncertain() ? std::min(booked[d], gT->set_[d]) : gT->set_[d];
    }
    if (ms == 60000 && !s.cut) w.board = 45, w.setLoad(Load::none);   // cool again: still no rise
    if (ms == 65000 && !s.cut) w.setLoad(s.load);
  }
  w.passTop = nullptr;
  const double peak = w.peak;
  w.lateNs = 0;
  if (w.replyAt) w.replyAt = w.now;
  loop(w.now + 60 * kMs);
  const bool tried = !s.cut || (!gT->retry_[0].uncertain() && !gT->retry_[1].uncertain());   // over the limit: in each pass
  w.board = 45;
  loop(w.now + 10 * kSec);
  const bool back = !gT->retry_[0].uncertain() && !gT->retry_[1].uncertain() && (w.level[0] > slow[0] || w.level[1] > slow[1]);
  const char *bad = !lost ? "no request was lost" : !s.cut && peak >= kCut ? "over 115 C" : s.hottest && peak >= s.hottest ? "the clusters went slower too late" : s.cut && (most[0] > 1 || most[1] > 1) ? "over 115 C the clusters are not at their slowest levels" :
                    rose ? "a rise without an answer" : above ? "the pass that lost the request left the level" : !tried ? "the mailbox is not tried again in each pass" : !back ? "the clocks do not come back with the mailbox" : nullptr;
  std::printf("%s: the highest die %.1f C, levels %u and %u, back %u and %u%s%s\n", s.name, peak, slow[0], slow[1], w.level[0], w.level[1], bad ? ": FAILED: " : "", bad ? bad : "");
  return !bad;
}
double hottest();
bool atTrip();
const Dead kDead[] = {
    {.name = "no answer from the mailbox, eight loops start"},
    {.name = "no answer from the mailbox since 3 s, eight loops start", .before = true},
    {.name = "no answer from the mailbox, eight loops at the trip", .dead = [] { return atTrip(); }},
    {.name = "no answer from the mailbox, High Power, eight loops start", .high = true},
    {.name = "no answer from the mailbox, High Power, eight loops at the trip", .dead = [] { return atTrip(); }, .high = true},
    {.name = "no answer from the mailbox, High Power, one prime core at the trip", .load = Load::prime, .dead = [] { return atTrip(); }, .high = true},
    {.name = "no answer from the mailbox, eight loops at the trip, a hot board", .dead = [] { return atTrip(); }, .board = 80},
    {.name = "no answer from the mailbox, over 115 C", .dead = [] { return atTrip(); }, .board = 118, .cut = true},
    {.name = "each answer from the mailbox 400 ms late, eight loops at the trip", .dead = [] { return atTrip(); }, .lateNs = 400 * kMs},
    {.name = "each answer from the mailbox 90 ms late, High Power, eight loops at the trip", .dead = [] { return atTrip(); }, .high = true, .lateNs = 90 * kMs, .hottest = 112.5},
    {.name = "each answer from the mailbox 55 ms late, High Power, eight loops at the trip", .dead = [] { return atTrip(); }, .high = true, .lateNs = 55 * kMs},
    {.name = "each answer from the mailbox 65 ms late, eight loops at the trip", .dead = [] { return atTrip(); }, .high = false, .lateNs = 65 * kMs},
    {.name = "each answer from the mailbox 75 ms late, High Power, eight loops at the trip", .dead = [] { return atTrip(); }, .high = true, .lateNs = 75 * kMs},
    {.name = "each answer from the mailbox 110 ms late, eight loops at the trip", .dead = [] { return atTrip(); }, .high = false, .lateNs = 110 * kMs},
    {.name = "each answer from the mailbox 150 ms late, High Power, eight loops at the trip", .dead = [] { return atTrip(); }, .high = true, .lateNs = 150 * kMs},
    {.name = "each answer from the mailbox 220 ms late, eight loops at the trip", .dead = [] { return atTrip(); }, .high = false, .lateNs = 220 * kMs},
    {.name = "each answer from the mailbox 300 ms late, High Power, eight loops at the trip", .dead = [] { return atTrip(); }, .high = true, .lateNs = 300 * kMs},
};

// The firmware's level word (LEVEL_GET's FastChannel): what it saves, and that a wrong one does no harm.
unsigned checks(unsigned d) { return gPd[d].fw.checks; }
bool verdict(const char *name, const char *bad)
{
  std::printf("%s: the highest die %.1f C, %u level messages, checks %u and %u, levels %u and %u%s%s\n", name, w.peak, w.mailboxGets, checks(0), checks(1), w.level[0], w.level[1],
              bad ? ": FAILED: " : "", bad ? bad : "");
  return !bad;
}
bool saves(const char *name)                           // at rest, nothing limited: one check in 16 is a message
{
  boot();
  loop(w.now + 5 * kSec);
  w.mailboxGets = 0;
  const unsigned from = checks(0) + checks(1);
  loop(w.now + 160 * kSec);
  const unsigned done = checks(0) + checks(1) - from;
  return verdict(name, done < 250 ? "the level is not checked" : gMessages ? (w.mailboxGets < done ? "no message for a check" : nullptr) : w.mailboxGets > done / 8 ? "the word saves nothing" : !w.mailboxGets ? "no check by message at all" : nullptr);
}
// The word stands still at `at`; the clusters go as with a good one, never above the ceiling for longer than a check takes.
bool wrongWord(const char *name, Load load, int at)
{
  boot();
  w.charging = true;
  loop(w.now + 1500 * kMs);
  w.word[0] = w.word[1] = at;
  w.setLoad(load);
  w.log = gVerbose;
  unsigned over[2] = {}, longest = 0;
  for (unsigned ms = 0; ms < 120000; ms += 5) {
    loop(w.now + 5 * kMs);
    for (unsigned d = 0; d < 2; ++d) {
      over[d] = w.level[d] > gT->governor_[d].ceiling(gT->power_) ? over[d] + 5 : 0;
      longest = std::max(longest, over[d]);
    }
  }
  return verdict(name, w.peak >= kCut ? "over 115 C" : longest > 100 ? "a level over the ceiling" : nullptr);
}
unsigned wordChecks() { return gPd[0].fcChecks + gPd[1].fcChecks; }
bool hidden(const char *name)                          // Power Saver's ceiling; the firmware goes to the top by itself, and the word does not say so
{
  boot();
  gT->profile_ = uint32_t(Profile::saver);
  w.strict = true;                                     // it takes a level when it is told a new one, and not again
  loop(w.now + 1500 * kMs);
  w.board = -10;                                       // so cold that the ladder has no part in it, which else corrects it too
  w.setLoad(Load::prime);
  loop(w.now + 20 * kSec);
  uint64_t worst = 0;
  bool lowered = true;
  const unsigned alone = wordChecks();
  for (unsigned i = 0; i < 20; ++i) {
    loop(w.now + 1370 * kMs);
    const unsigned d = 1, seen = gPd[d].fw.over;
    lowered &= gT->governor_[d].ceiling(gT->power_) < 13 && gT->retry_[d].uncertain() == false;
    w.word[d] = int(w.level[d]);
    w.level[d] = 15;
    const uint64_t from = w.now;
    while (gPd[d].fw.over == seen && w.level[d] == 15 && w.now < from + 20 * kSec) loop(w.now + 5 * kMs);
    worst = std::max(worst, w.now - from);
    w.word[d] = -1;
  }
  std::printf("seen or gone after %.0f ms at the most; ", double(worst) / 1e6);
  return verdict(name, !lowered ? "no ceiling is lowered" : wordChecks() != alone ? "a check by the word alone under a lowered ceiling" : worst > 1300 * kMs ? "a level over a lowered ceiling is seen later than by message" : nullptr);
}
bool oneLost(const char *name)                         // one check has no answer; the ones after it are made all the same
{
  boot();
  loop(w.now + 5 * kSec);
  w.lateNs = 1000000 * kSec;
  for (const unsigned was = gT->channel_.unanswered; gT->channel_.unanswered == was && w.now < 1200 * kSec;) loop(w.now + 1 * kMs);
  w.lateNs = 0;
  if (w.replyAt) w.replyAt = w.now;
  const unsigned from = checks(0);
  loop(w.now + 30 * kSec);
  return verdict(name, !gT->channel_.unanswered ? "nothing was lost" : checks(0) - from < 25 ? "a lost check ends the checks" : nullptr);
}
bool neverBelieved(const char *name)                   // no ceiling is lowered, the word is over the request: no clock goes up for it
{
  boot();
  w.charging = true;
  loop(w.now + 5 * kSec);
  w.word[0] = w.word[1] = 15;
  bool up = false;
  const unsigned over = gPd[0].fw.over + gPd[1].fw.over;
  for (const uint64_t end = w.now + 60 * kSec; w.now < end;) {
    loop(w.now + 5 * kMs);
    up |= gT->set_[0] == 15 || gT->set_[1] == 15;
  }
  return verdict(name, up || gPd[0].fw.over + gPd[1].fw.over != over ? "the driver took the word for the level" : !gMessages && (!gPd[0].fcDiffers || !gPd[1].fcDiffers) ? "nobody counts that they differ" : nullptr);
}
bool notAnAnswer(const char *name)                     // a request was lost: the mailbox answers, or nobody does
{
  boot();
  w.charging = true;
  loop(w.now + 1500 * kMs);
  w.setLoad(Load::eight);
  while (!atTrip()) loop(w.now + 1 * kMs);
  w.lateNs = 1000000 * kSec;
  while (!gT->retry_[1].uncertain()) loop(w.now + 1 * kMs);
  loop(w.now + 2 * kSec);
  w.setLoad(Load::none);                               // the ladder opens, no ceiling is lowered any more
  bool ended = false, open = false;
  for (const uint64_t end = w.now + 30 * kSec; w.now < end;) {
    loop(w.now + 5 * kMs);
    open |= gT->governor_[1].ceiling(gT->power_) == 15;
    ended |= !gT->retry_[0].uncertain() || !gT->retry_[1].uncertain();
  }
  return verdict(name, !open ? "the ladder did not open" : ended ? "the word ended a lost request" : nullptr);
}
bool limitWords(const char *name)                      // slots 5 and 6 as they stand, whoever stands still, and nothing follows from them
{
  boot();
  w.charging = true;
  loop(w.now + 5 * kSec);
  auto *slot = reinterpret_cast<volatile uint64_t *>(hostPage(kRxPage + 0x128));
  const unsigned sets = w.mailboxSets;
  const uint64_t moves = gFcChanges;
  std::string bad;
  for (const uint64_t v : {uint64_t(0), uint64_t(384000), uint64_t(0x8000000000000001)}) {
    slot[0] = v, slot[1] = v + 1;
    const std::string text = sysctlText("piano_cpufreq_state");   // no pass in between
    char want[2][40];
    for (unsigned d = 0; d < 2; ++d) {
      std::snprintf(want[d], sizeof want[d], " fw_limit=%#llx fc_", (unsigned long long)(v + d));
      const size_t first = text.find(" fw_limit="), at = d ? text.find(" fw_limit=", first + 1) : first;
      if (at == std::string::npos || text.compare(at, std::strlen(want[d]), want[d])) bad = std::string("not in the state line:") + want[d];
    }
    loop(w.now + 20 * kSec);
  }
  if (w.mailboxSets != sets || gFcChanges != moves) bad = "a clock moved";
  return verdict(name, bad.empty() ? nullptr : bad.c_str());
}
struct Word { const char *name; std::function<bool(const char *)> run; };
const Word kWords[] = {
    {"the firmware's level word, at rest", saves},
    {"the level word stands at the slowest level, eight loops", [](const char *n) { return wrongWord(n, Load::eight, 0); }},
    {"the level word stands at the top, eight loops", [](const char *n) { return wrongWord(n, Load::eight, 15); }},
    {"the level word stands at the top, one prime core", [](const char *n) { return wrongWord(n, Load::prime, 15); }},
    {"the level word is no level, eight loops", [](const char *n) { return wrongWord(n, Load::eight, 0x7fffffff); }},
    {"the level word hides a level over a lowered ceiling", hidden},
    {"one level check has no answer", oneLost},
    {"the level word is never believed when it differs", neverBelieved},
    {"the level word says nothing of a lost request", notAnAnswer},
    {"the firmware's limit words", limitWords},
};

// How much of its limit the pass in progress has left.
uint64_t gStallLeft()
{
#ifdef STALL_WATCH
  const auto due = gStall.due();
  if (due.at > w.now) return due.at - w.now;
#endif
  return 1000 * kMs;
}
double hottest() { return std::max(w.die[0], w.die[1]); }
bool levelCheckDue() { return w.now - gT->fwAtNs_[0] >= kSec; }
bool atTrip() { return hottest() * 10 >= gT->junctionTrips_.hotDeci && gT->junctionTrips_.hotDeci && gT->reached_.any(); }
bool warmed() { return hottest() > 80; }

// A field of machdep.piano_thermal_gap: of its first line, or of the newest pass in it.
std::string field(const std::string &text, const char *name, bool newest = false)
{
  const size_t line = newest ? text.find('\n') : 0;
  if (line == std::string::npos) return {};
  std::string part = text.substr(line, text.find('\n', line + 1) - line);
  part[0] = part[0] == '\n' ? ' ' : part[0];
  const size_t at = (" " + part).find(" " + std::string(name) + "=");
  if (at == std::string::npos) return {};
  part = part.substr(at + std::strlen(name) + 1);
  return part.substr(0, part.find(' '));
}
double away() { return double(w.backAt - w.stoppedAt) / 1e6; }

// The newest late pass: as long as the thread was away, ended on its core, with the CPU time it used and not the time it stood.
void recordCheck()
{
  const std::string text = sysctlText("piano_thermal_gap");
  const auto n = [&](const char *name) { return std::atof(field(text, name, true).c_str()); };
  if (field(text, "acted") != "1" || field(text, "watch", true) != "1") w.fail("the record has no action: " + text);
  if (n("len_ms") < away() - 1 || n("len_ms") > away() + 160 || !field(text, "cpu", true).ends_with(">2")) w.fail("the record is wrong: " + text);
  if (n("own_us") > 60000 || gSelfNsTotal > w.threadNs) w.fail("time without the core is booked as the thread's own: " + text);
}
void lengthCheck()                                     // whatever the pace became meanwhile
{
  const std::string text = sysctlText("piano_thermal_gap");
  if (std::atof(field(text, "len_ms", true).c_str()) < away() - 1) w.fail("the record is shorter than the stall: " + text);
  if (field(text, "acted") == "0") w.fail("the record has no action: " + text);
}

// While the thread stands: the console has its place and what its core answers, and goes on saying so.
std::string gCore, gSignal, gPlace;
void consoleCheck()
{
  gCore = w.stand == Stand::off ? "-1" : "2";
  gSignal = w.stand == Stand::off ? "-" : w.stand == Stand::spin ? "yes" : "NO";
#if STALL_WATCH == 2
  gPlace = stall::PlaceText(gStallStages.now()).s;
#endif
  unsigned lines = 0, named = 0, answered = 0, sources = 0;
  for (const auto &line : w.lines) {
    if (line.find("STALL ") == std::string::npos) continue;
    if (line.find(" goes on") != std::string::npos) {
      sources += line.find(w.storm ? "device interrupt 778 x " : "device interrupt 0 x 0,") != std::string::npos;
      continue;
    }
    ++lines;
    named += line.find("at " + gPlace + " for ") != std::string::npos;
    answered += line.find(gCore == "-1" ? "on no core" : "on cpu2 (takes a signal: " + gSignal + ")") != std::string::npos;
    if (line.size() > 240) w.fail("a long line: " + line);
  }
  const double s = double(w.now - w.stoppedAt) / 1e9;
  const unsigned least = (s >= 24 ? 8 : 3) - (w.load == Load::none);
  if (lines < least || lines > least + 3 || named != lines || answered + 1 < lines || !answered)
    w.fail("the console: " + std::to_string(lines) + " lines, " + std::to_string(named) + " name the place, " + std::to_string(answered) + " the core's answer");
  if (sources < least - 1 - (w.load != Load::none)) w.fail("the console names the interrupt " + std::to_string(sources) + " times");
}
void standCheck()
{
  const std::string text = sysctlText("piano_thermal_gap");
  if (field(text, "core", true) != gCore || field(text, "signal", true) != gSignal || field(text, "stage", true) != gPlace)
    w.fail("the record does not name the place: " + gPlace + " " + gCore + " " + gSignal + ": " + text);
  const double own = std::atof(field(text, "own_us", true).c_str()) / 1000;
  // In the settling it may stand between the reading of its CPU time and that of the clock: then the next pass has it.
  if (gPlace == "settle") {}
  else if (gCore == "-1" ? own > 60 : own < away() - 1) w.fail("the thread's own CPU time is wrong: " + text);
  if (std::atof(field(text, "len_ms", true).c_str()) < away() - 1) w.fail("the record is shorter than the stall: " + text);
  const std::string irq = field(text, "irq", true);
  const double late = std::atof(field(text, "late_ms", true).c_str()), over = std::atof(field(text, "irq_ms", true).c_str());
  if (over < late - 30 || over > late) w.fail("the interrupts are not counted from the limit on: " + text);
  if (w.storm ? irq.rfind("778:", 0) != 0 || std::abs(std::atof(irq.c_str() + 4) - over * 50) > 100 : irq != "0:0") w.fail("the interrupts: " + text);
}

const std::vector<Scene> &scenes()
{
  static std::vector<std::string> names;
  static const std::vector<Scene> all = [] {
    std::vector<Scene> list = {
      {.name = "eight loops, the die cold, the thread away for 3 s", .load = Load::eight, .when = [] { return true; }, .warmNs = 30 * kMs, .check = recordCheck},
      {.name = "eight loops, the die at 80 C and rising", .load = Load::eight, .when = warmed, .check = recordCheck},
      {.name = "eight loops at the trip (the ladder steps, LEVEL_SET by mailbox)", .load = Load::eight, .when = atTrip, .check = recordCheck, .limitMs = 75},
      {.name = "eight loops, 5 s in, the pass with LEVEL_GET", .load = Load::eight, .when = levelCheckDue, .warmNs = 5 * kSec, .check = recordCheck, .limitMs = 75},
      {.name = "eight loops at the trip, back with the new wake-up", .load = Load::eight, .when = atTrip, .end = End::woken, .check = recordCheck, .limitMs = 75},
      {.name = "one prime core, the die cold", .load = Load::prime, .when = [] { return true; }, .warmNs = 60 * kMs, .check = recordCheck},
      {.name = "one prime core at the trip", .load = Load::prime, .when = atTrip, .check = recordCheck, .limitMs = 75},
      {.name = "one prime core, 5 s in, 25 s away", .load = Load::prime, .when = levelCheckDue, .stallNs = 25 * kSec, .warmNs = 5 * kSec, .check = recordCheck, .limitMs = 75},
      {.name = "the 115 C cut and the 125 C halt while the thread is away", .load = Load::eight, .when = atTrip, .stallNs = 4 * kSec,
       .atStop = [] { w.board = 126; },
       .check = [] {
         if (!w.sensorsFree) return;                   // the safe level is what is left there
         if (w.levelBack[0] || w.levelBack[1]) w.fail("over 115 C the clusters are not at their slowest level");
         if (!w.haltedBack) w.fail("no halt over 125 C");
         if (!w.parkedBack) w.fail("the GPU was not parked");
       },
       .mayPass = true, .limitMs = 75},
      {.name = "no sensor gives a reading while the thread is away", .load = Load::eight, .when = atTrip,
       .atStop = [] { w.unreadable = true; },
       .check = [] { if (w.sensorsFree && (w.levelBack[0] || w.levelBack[1])) w.fail("without a reading the clusters are not at their slowest level"); w.unreadable = false; },
       .limitMs = 75},
    };
    // Work that begins while the thread is away, or just before it stops, in a pass at rest.
    const auto always = [] { return true; };
    list.push_back({.name = "at rest, eight loops start 2.5 s into the stall (the rest limit is over)", .load = Load::none, .when = always, .stallNs = 5 * kSec,
                    .atStop = [] { w.loadAfter = 2500 * kMs; }, .check = lengthCheck, .limitMs = 180});
    list.push_back({.name = "at rest, eight loops start 100 ms before the rest limit", .load = Load::none, .when = always, .stallNs = 5 * kSec,
                    .atStop = [] { w.loadAfter = gStallLeft() - 100 * kMs; }, .check = lengthCheck, .limitMs = 180});
    list.push_back({.name = "at rest, the GPU starts and asks for the CPU's clock", .load = Load::none, .when = always, .stallNs = 5 * kSec,
                    .atStop = [] { w.gpuAfter = 500 * kMs, w.follows = true; }, .check = lengthCheck, .limitMs = 180});
    list.push_back({.name = "at rest, the GPU starts and says nothing", .load = Load::none, .when = always, .stallNs = 5 * kSec,
                    .atStop = [] { w.gpuAfter = 500 * kMs; }, .check = lengthCheck, .limitMs = 1500});
    static const std::string kHeat[] = {"at rest, a threshold interrupt 1 place before the stop", "at rest, a threshold interrupt 2 places before the stop",
                                        "at rest, a threshold interrupt 4 places before the stop", "at rest, a threshold interrupt 8 places before the stop"};
    for (int i = 0; i < 4; ++i)
      list.push_back({.name = kHeat[i].c_str(), .load = Load::none, .when = always, .check = lengthCheck, .limitMs = 75, .begin = [i](int place) {
                        w.event = [] { w.board = 90; w.worksFrom = w.now; w.upper(); };
                        if (place >= 0) w.eventIn = std::max(0, place - (1 << i));
                      }});
    // The firmware takes a request late; it looks at the FastChannel words for a change only.
    list.push_back({.name = "a mailbox request is taken 400 ms after the stop", .load = Load::eight, .when = atTrip, .check = recordCheck, .limitMs = 75,
                    .begin = [](int) { w.strict = true, w.lateAtStop = 400 * kMs; }});
    list.push_back({.name = "over 115 C, a mailbox request is taken 400 ms after the stop", .load = Load::eight, .when = atTrip, .atStop = [] { w.board = 118; },
                    .check = [] { if (w.sensorsFree && (w.levelBack[0] > 1 || w.levelBack[1] > 1)) w.fail("over 115 C the clusters are not at their slowest levels"); },
                    .mayPass = true, .limitMs = 75, .begin = [](int) { w.strict = true, w.lateAtStop = 400 * kMs; }});
    static const std::string kAgain[] = {"... after the thread is back, which stops again 1 place on", "... after the thread is back, which stops again 2 places on",
                                         "... after the thread is back, which stops again 3 places on", "... after the thread is back, which stops again 5 places on"};
    const int on[] = {1, 2, 3, 5};
    for (int i = 0; i < 4; ++i)
      list.push_back({.name = kAgain[i].c_str(), .load = Load::eight, .when = atTrip, .check = lengthCheck, .limitMs = 75,
                      .begin = [n = on[i]](int) { w.strict = true, w.lateAtStop = w.stallNs + 20 * kUs, w.again = n; }});
    list.push_back({.name = "a pass in which no request is answered within 400 ms", .load = Load::eight, .when = atTrip, .check = lengthCheck, .limitMs = 75,
                    .stride = 0, .begin = [](int) { w.strict = true, w.lateNs = 400 * kMs, w.atBack = [] { w.lateNs = 0; }; }});
    // The mailbox has given no answer for 20 s when the thread stops: the ladder is open again, the clocks wait for an answer.
    list.push_back({.name = "no answer from the mailbox for 20 s, then the thread stops", .load = Load::eight, .when = [] {
                      static uint64_t since;
                      if (!since && atTrip()) since = w.now, w.strict = true, w.lateNs = 1000000 * kSec;
                      return since && w.now - since > 20 * kSec && gT->retry_[0].uncertain() && gT->retry_[1].uncertain();
                    },
                    .check = lengthCheck, .begin = [](int) { w.lowered = true, w.atBack = [] { w.lateNs = 0; w.replyAt = w.now + 150 * kMs; }; }});
    // The callback itself stands still.
    list.push_back({.name = "the thread is back while a callback stands in its write", .load = Load::eight, .when = atTrip, .end = End::paused, .limitMs = 75,
                    .begin = [](int) { w.pause = Pause::write; }});
    list.push_back({.name = "a callback takes the clusters after the next pass has read the sensors", .load = Load::prime, .when = [] { return true; }, .end = End::paused,
                    // The clusters stand at the top when the thread stops: 106.3 ms from rest since the timed rungs are gone (32 ms before).
                    // KNOWN GAP, not covered here: a stop inside that ramp lets a cluster that is not held yet rise until the next reading
                    // (thread and callback both frozen; the die at most 88.2 C at 60 and 90 ms). Job thermal-stall-scene27-1227 has the fix.
                    .warmNs = 110 * kMs, .check = [] { if (w.sensorsFree && w.paused) w.fail("the callback did not go on"); },
                    .begin = [](int) { w.pause = Pause::lock; }});
    list.push_back({.name = "a callback ends its look after the pass, and the next pass stops", .load = Load::eight, .when = atTrip, .end = End::paused,
                    .check = [] {
                      const std::string text = sysctlText("piano_thermal_gap");
                      if (field(text, "over") != "2" || field(text, "acted") != "2") w.fail("two stalls, but: " + text);
                      if (w.secondAt < w.stoppedAt) w.fail("the second stall was counted before it began");
                      if (w.pausedAt && !w.settled && !w.early && w.secondAt > w.firstBack + 40 * kMs) w.fail("the second stall was seen late");
                    },
                    .limitMs = 75, .begin = [](int) { w.pause = Pause::sensors, w.nextPass = true; }, .blindOk = true});
    list.push_back({.name = "a callback ends its look after the pass, and the next pass stops, over 115 C", .load = Load::eight, .when = atTrip, .atStop = [] { w.board = 118; }, .end = End::paused,
                    .check = [] {
                      const std::string text = sysctlText("piano_thermal_gap");
                      if (field(text, "over") != "2" || field(text, "acted") != "2") w.fail("two stalls, but: " + text);
                      if (w.secondAt < w.stoppedAt) w.fail("the second stall was counted before it began");
                      if (w.pausedAt && !w.settled && !w.early && w.secondAt > w.firstBack + 40 * kMs) w.fail("the second stall was seen late");
                    },
                    .mayPass = true, .limitMs = 75, .begin = [](int) { w.pause = Pause::sensors, w.nextPass = true; }, .blindOk = true});
    list.push_back({.name = "a callback ends its look after the pass, over 115 C, and nothing stops again", .load = Load::eight, .when = atTrip, .atStop = [] { w.board = 118; },
                    .end = End::paused,
                    .check = [] {
                      const std::string text = sysctlText("piano_thermal_gap");
                      if (field(text, "over") != "1" || field(text, "acted") != "1") w.fail("one stall, but: " + text);
                    },
                    .mayPass = true, .limitMs = 75, .begin = [](int) { w.pause = Pause::sensors; }, .blindOk = true});
    list.push_back({.name = "a hot board, the ladder under the safe level, a mailbox request is taken 400 ms after the stop", .load = Load::eight,
                    .when = [] { return atTrip() && w.level[0] < 6 && w.level[1] < 2; }, .board = 80, .check = lengthCheck, .limitMs = 75,
                    .begin = [](int) { w.strict = true, w.lateAtStop = 400 * kMs; }});
    list.push_back({.name = "another callback takes the clusters as the thread takes them back", .load = Load::eight, .when = atTrip, .limitMs = 75,
                    .begin = [](int) { w.holdRace = true; }});
    list.push_back({.name = "over 125 C with the halt switched off", .load = Load::eight, .when = atTrip, .stallNs = 4 * kSec, .atStop = [] { w.board = 126; },
                    .check = [] {
                      if (!w.sensorsFree) return;
                      if (w.levelBack[0] || w.levelBack[1]) w.fail("over 115 C the clusters are not at their slowest level");
                      if (w.haltedBack) w.fail("a halt that was switched off");
                      if (!w.parkedBack) w.fail("the GPU was not parked");
                    },
                    .mayPass = true, .limitMs = 75, .noShutdown = true});
    // What the record and the console say of the place, before the thread is back.
    const auto stands = [&](const char *name, Load load, Stand how, uint64_t ns, double limit, bool storm = false) {
      list.push_back({.name = name, .load = load, .when = load == Load::none ? std::function<bool()>(always) : atTrip, .stallNs = ns, .check = standCheck, .limitMs = limit,
                      .begin = [how, storm](int) { w.stand = how, w.storm = storm, w.atBack = consoleCheck; }});
    };
    stands("eight loops, the thread stands on a core that takes signals", Load::eight, Stand::spin, 5 * kSec, 75);
    stands("eight loops, the thread stands on a core that takes none, 25 s", Load::eight, Stand::dead, 25 * kSec, 75);
    stands("eight loops, a device interrupt that comes 50000 times a second", Load::eight, Stand::spin, 5 * kSec, 75, true);
    stands("at rest, a device interrupt that comes 50000 times a second", Load::none, Stand::spin, 5 * kSec, 2000, true);
    stands("at rest, the thread stands on a core that takes signals", Load::none, Stand::spin, 5 * kSec, 2000);
    stands("at rest, the thread stands on a core that takes none, 25 s", Load::none, Stand::dead, 25 * kSec, 2000);
    stands("at rest, the thread is on no core", Load::none, Stand::off, 5 * kSec, 2000);
    // the onset in steps of 20 ms: from the cold die through the trip
    names.reserve(64);
    for (unsigned ms = 0; ms <= 300; ms += 20) {
      names.push_back("eight loops, " + std::to_string(ms) + " ms after they started");
      list.push_back({.name = names.back().c_str(), .load = Load::eight, .when = [] { return true; }, .end = ms % 40 ? End::late : End::woken,
                      .warmNs = ms * kMs, .limitMs = 150, .stride = 9});
    }
    // the same with High Power
    for (unsigned ms = 100; ms <= 340; ms += 10) {
      names.push_back("High Power, eight loops, " + std::to_string(ms) + " ms after they started");
      list.push_back({.name = names.back().c_str(), .load = Load::eight, .when = [] { return true; }, .end = ms % 20 ? End::late : End::woken,
                      .warmNs = ms * kMs, .limitMs = 150, .high = true, .stride = 9});
    }
    list.push_back({.name = "a pass that raises the clock itself", .load = Load::eight, .when = [] { return true; }, .warmNs = 2 * kSec, .limitMs = 75, .faster = true});
    list.push_back({.name = "High Power, eight loops at the trip", .load = Load::eight, .when = atTrip, .check = recordCheck, .limitMs = 75, .high = true});
    list.push_back({.name = "High Power, one prime core at the trip", .load = Load::prime, .when = atTrip, .check = recordCheck, .limitMs = 75, .high = true});
    return list;
  }();
  return all;
}
}  // namespace

int main(int argc, char **argv)
{
  std::setvbuf(stdout, nullptr, _IOLBF, 1 << 16);
  int only = -1;
  if (argc == 2 && !std::strcmp(argv[1], "--names")) {
    for (const Scene &s : scenes()) std::printf("%s\n", s.name);
    for (const Dead &s : kDead) std::printf("%s\n", s.name);
    for (const Word &s : kWords) std::printf("%s\n", s.name);
    std::printf("no stall, eight loops\nno stall, one prime core\nno stall, eight loops, High Power\nno stall, at rest\n");
    return 0;
  }
  for (int i = 1; i < argc; ++i) {
    if (!std::strcmp(argv[i], "-v")) gVerbose = true;
    else if (!std::strcmp(argv[i], "-m")) gMessages = true;
    else if (only < 0) only = std::atoi(argv[i]);
    else gOnly = std::atoi(argv[i]);
  }
  const auto &all = scenes();
  const int stops = int(all.size()), wordsAt = stops + int(std::size(kDead)), quietAt = wordsAt + int(std::size(kWords)), n = quietAt + 4;
  int failed = 0;
  for (int i = 0; i < n; ++i) {
    if (only >= 0 && i != only) continue;
    std::fflush(stdout);
    if (const pid_t p = fork()) {
      int status = 0;
      while (waitpid(p, &status, 0) != p) {}
      if (!WIFEXITED(status)) std::printf("scene %d died: signal %d\n", i, WTERMSIG(status));
      failed += !WIFEXITED(status) || WEXITSTATUS(status);
      continue;
    }
    bool ok = false;
    if (i < stops) ok = everyPlace(all[unsigned(i)]);
    else if (i < wordsAt) ok = unanswered(kDead[i - stops]);
    else if (i < quietAt) ok = kWords[i - wordsAt].run(kWords[i - wordsAt].name);
    else if (i == quietAt) ok = quiet("no stall, eight loops", Load::eight, 600 * kSec);
    else if (i == quietAt + 1) ok = quiet("no stall, one prime core", Load::prime, 600 * kSec);
    else if (i == quietAt + 2) ok = quiet("no stall, eight loops, High Power", Load::eight, 600 * kSec, true);
    else ok = quiet("no stall, at rest", Load::none, 1800 * kSec);
    std::fflush(stdout);
    _exit(ok ? 0 : 1);
  }
  std::printf("thermal_stall: %s\n", failed ? (std::to_string(failed) + " scenes FAILED").c_str() : "all scenes passed");
  return failed ? 1 : 0;
}
