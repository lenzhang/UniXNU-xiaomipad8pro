// SPDX-License-Identifier: GPL-2.0-or-later
// The thermal thread stands still in the middle of a pass. PianoThermal.cpp is compiled whole, as it ships, against the kernel names
// in thermal_stall_kernel.h; around it a virtual clock, the CPUCP (its mailbox and both FastChannels), eight cores with the
// scheduler's callbacks and a die that heats as the recorded ones did. For every place in a pass where the thread can stop (each
// kernel call, register access and mailbox step it makes) the process forks, and in the child the thread stops there.
// test_thermal_stall.py builds and runs it.
//
// The die, from the consoles under private/host-checks/20261217-display:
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
#include <cmath>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include "thermal_stall_kernel.h"
#include "PianoThermal.cpp"

#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {
constexpr uint64_t kUs = 1000, kMs = 1000 * kUs, kSec = 1000 * kMs;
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
enum class End { late, woken };                       // the stall lasts its time, or ends with the new wake-up

struct Result {                                       // shared with the parent, one per place
  double peak, blind, high;
  uint32_t places, faster;                             // of one pass: its places, its own FastChannel writes over the safe level
  char where[96], failed[200];
};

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
  unsigned mailboxSets = 0;
  // the interrupt path and the thread's wait
  uint32_t epoch = 0;
  bool pending = false;
  int band = 0;
  // the stall
  int places = -1, stopAt = -1;
  bool stalled = false, sensorsFree = true;            // the thread does not stand in the sensors' registers
  End end = End::late;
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
      pending = true;
      ++epoch;
#ifdef STALL_WATCH
      gStall.pull(now, stall::Pace::hot);         // as uplowHandler
#endif
    }
    band = b;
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
        reg[s] = unreadable ? 0 : kStatusValid | (uint32_t(int32_t(t * 10)) & 0xfff);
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
      case scmi::kDescribeFastchannel:                  // LEVEL_SET without a doorbell, 45 us; no channel for LEVEL_GET (run B, line 989)
        if (a1 == scmi::kLevelSet) reply(0, {0, 45, uint32_t(kFcPage + 0x100 + 16 * a0), 0, 4, 0, 0, 0, 0, 0, 0});
        else reply(-1, {});
        break;
      case scmi::kLevelGet: reply(0, {level[a0]}); break;
      case scmi::kLevelSet:
        level[a0] = a1;
        fcAt[a0] = 0;
        ++mailboxSets;
        reply(0, {});
        break;
      default: reply(-1, {}); break;
    }
    m[scmi::kChanStatus / 4] = scmi::kStatusFree;
  }
  void firmware()
  {
    auto *bell = reinterpret_cast<volatile uint32_t *>(hostPage(kMbox) + scmi::kDoorbell);
    if (*bell) {
      *bell = 0;
      replyAt = now + 150 * kUs;
    }
    if (replyAt && now >= replyAt) {
      replyAt = 0;
      serve();
    }
    for (unsigned d = 0; d < 2; ++d)
      if (fcAt[d] && now >= fcAt[d]) {
        fcAt[d] = 0;
        level[d] = fcNext[d];
      }
  }
  void fastWrite(const volatile uint32_t *word)        // the CPUCP reads the word 8 ms later at the most
  {
    for (unsigned d = 0; d < 2; ++d)
      if (uintptr_t(word) == hostPage(kFcPage + 0x100 + 16 * d)) {
#ifdef STALL_WATCH
        // The watch has the clusters: until the thread has read the sensors again nobody writes a faster level.
        if (backAt && readAt <= backAt && gStallActs && kMhz[d][*word] > (d ? 1689600u : 1785600u)) fail("a FastChannel write over the held level");
#endif
        fcNext[d] = *word;
        if (!fcAt[d]) fcAt[d] = now + 8 * kMs;
      }
  }

  // ---- time
  template <class F> void as(Ctx c, unsigned on, F f)
  {
    const Ctx was = ctx;
    const unsigned core = cpu;
    ctx = c;
    cpu = on;
    f();
    if (hostSpin) fail("a spin lock held at the end of a callback");
    ctx = was;
    cpu = core;
  }
  void events()
  {
    firmware();
    if (now - dieAt >= 250 * kUs) heat();
    for (unsigned c = 0; c < 8; ++c) {
      if (now < quantum[c]) continue;
      quantum[c] = now + 10 * kMs;
      if (runs(c) && !(threadOn && c == kThreadCpu)) {
        active[c] += 10 * kMs;
        if (hostSched) as(Ctx::callback, c, [&] { hostSched->state_update(QUANTUM_EXPIRY, c, now, 0, &data[c], nullptr); });
      } else if (!runs(c) && c == 7 && hostSched) {     // the idle cores' own little events
        as(Ctx::callback, c, [&] { hostSched->csw(CONTEXT_SWITCH, c, now, 0, &idle, &idle, nullptr, nullptr); });
      }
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
    if (gThermal && !hostSpin)
      for (unsigned d = 0; d < 2; ++d) {
        const auto &ds = gThermal->sched_.domains[d];
        if (ds.policy.enabled && ds.current != (fcAt[d] ? fcNext[d] : level[d])) fail("the callbacks do not know the level of their cluster");
      }
#endif
    // back, and fast again before anyone has read the sensors
    if (backAt && !stalled && readAt <= backAt && (kMhz[0][level[0]] > 1785600 || kMhz[1][level[1]] > 1689600)) staleNs += now - stepAt;
    stepAt = now;
    // how long nobody has read the sensors, and how long the clock has stood above the level that holds the die
    if (load != Load::none) {
      if (stalled) blindNs = std::max(blindNs, now - std::max(readAt, stoppedAt));
      const bool above = kMhz[0][level[0]] > 1785600 || kMhz[1][level[1]] > 1689600;
      if (stalled && !above) highFrom = 0;
      else if (stalled && !highFrom) highFrom = now;
      if (stalled && highFrom) highNs = std::max(highNs, now - highFrom);
    }
  }
  uint64_t callAt = 0;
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
  }

  // ---- the stall: ready, not dispatched; everything else goes on
  void stop(const char *what)
  {
    stopAt = -1;
    stalled = true;
    where = what;
#ifdef STALL_WATCH
    sensorsFree = stall::sensorsFree(gStallStages.now());
#endif
    stoppedAt = now;
    calledAt = 0;
    const uint64_t to = now + stallNs;
    if (threadOn) switchThread(false);
    while (now < to && !(end == End::woken && calledAt)) run(now + 50 * kUs);
    stalled = false;
    backAt = now;
    levelBack[0] = level[0], levelBack[1] = level[1];
    haltedBack = halted, parkedBack = parked;
    if (end == End::woken && !calledAt) fail("no new wake-up");
    switchThread(true);
  }
  void fail(const std::string &why);
};
World w;
Result *gResult;

void World::fail(const std::string &why)
{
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
void hostTouch(const char *what, uint64_t ns)
{
  if (!std::strcmp(what, "sensor")) w.readAt = w.now;
  if (!std::strcmp(what, "sensor") && w.stalled && !w.sensorsFree) w.fail("a second core reads the registers the thread stands in");
  if (w.ctx == Ctx::callback && std::strcmp(what, "sensor") && std::strcmp(what, "clock") && std::strcmp(what, "spin lock") && std::strcmp(what, "register"))
    w.fail(std::string("a callback uses ") + what);
  if (w.ctx != Ctx::thread) return;
  w.threadNs += ns;
  if (hostSpin) { w.now += ns; return; }              // interrupts are off: nothing stops the thread here
  w.run(w.now + ns);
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
}
bool hostBootArg(const char *name, uint32_t &value)
{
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
  w.fastWrite(word);
}

// ---- the other objects of the kext
namespace pianothermal::adc {
uint32_t hookLevel() { return 1; }
perf::Skin hookSkin(int32_t milliC[5], uint32_t &validMask)
{
  for (unsigned i = 0; i < 5; ++i) milliC[i] = 34000;
  validMask = perf::kSkinMask;
  return {true, 34000, perf::kSkinMask};
}
void hookStart(IOService *, uint32_t, uint32_t) {}
bool hookBoardTemps(void *) { return false; }
bool hookGpuTemps(void *) { return false; }
bool hookSkinTemps(void *, uint32_t) { return false; }
}  // namespace pianothermal::adc
namespace pianothermal::cpuBus {
void start() {}
void request(uint32_t) {}
void park() {}
void resume() {}
Status status() { return {}; }
}  // namespace pianothermal::cpuBus
namespace pianothermal::irq {
uint32_t hookLevel() { return 1; }
uint32_t hookRestMs() { return 1000; }
void hookStart(IOService *, const uintptr_t *, uint32_t, uint64_t) {}
void hookPolled(const Monitor &, const trips::Table &, uint64_t) { w.armed = true; w.pending = false; }
void hookTrips(const Monitor &, const trips::Table &) {}
void hookWoke() {}
View hookView() { return {w.armed, w.band > 0, w.band > 1, false}; }
bool hookPending() { return w.pending; }
uint32_t hookEpoch()
{
  if (w.passTop) w.passTop();
  if (w.until && w.now >= w.until) throw Over{};
  return w.epoch;
}
void hookSleep(uint32_t ms, bool coalesce, const volatile bool *, uint32_t epoch)
{
  const bool counting = w.places >= 0;
  if (counting) ++w.places;
  if (w.counting) {
    w.counting->places = uint32_t(w.places);
    _exit(0);
  }
  w.switchThread(false);
  const uint64_t to = w.now + ms * kMs + (coalesce ? ms * kMs / 8 : 0);
  while (w.now < to && w.epoch == epoch) w.run(w.now + 50 * kUs);
  if (counting && w.places - 1 == w.stopAt) w.stop("the wake-up, not dispatched");
  else w.switchThread(true);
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
  bool high = false;                                   // High Power: the 105 C trip
  unsigned stride = 1;                                 // every how many places
  bool faster = false;                                 // the first pass in which the thread itself asks for a level over the safe one
};

void child(const Scene &s, int place, Result *r)
{
  gResult = r;
  w.passTop = nullptr;
  w.places = 0;
  w.stopAt = place;
  w.end = s.end;
  w.stallNs = s.stallNs;
  w.peak = 0;
  if (s.atStop) s.atStop();
  loop(w.now + s.stallNs + 200 * kMs);
  if (!w.backAt) w.fail("the thread did not stop");
  std::snprintf(r->where, sizeof r->where, "%s", w.where.c_str());
  r->peak = w.peak;
  r->blind = double(w.blindNs) / 1e6;
  r->high = double(w.highNs) / 1e6;
  char text[200];
  const double act = s.limitMs + 10 + 8 + 2;           // the limit, the next quantum, the CPUCP's own time, the model's steps
  if (w.peak >= kCut && !s.mayPass) std::snprintf(text, sizeof text, "the die reached %.1f C", w.peak), w.fail(text);
  if (r->high > act) std::snprintf(text, sizeof text, "the clock stood above the safe level for %.0f ms", r->high), w.fail(text);
  if (r->blind > act && w.sensorsFree) std::snprintf(text, sizeof text, "nobody read the sensors for %.0f ms", r->blind), w.fail(text);
  if (w.staleNs > 10 * kMs) std::snprintf(text, sizeof text, "back, and fast for %.0f ms before a reading", double(w.staleNs) / 1e6), w.fail(text);
  if (s.check) s.check();
  // The thread has the clock again: one level, known to all, and the way up is open.
  if (w.halted) return;
  loop(w.now + 1500 * kMs);
  if (w.board > 100) {                                 // still over the critical point: the halt is the thread's now
    if (!w.halted) w.fail("back, and no halt over 125 C");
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

bool gVerbose;
int gOnly = -1;
// Forks at every place of the first pass `when` accepts. True when all hold.
bool everyPlace(const Scene &s)
{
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
    auto *shared = static_cast<Result *>(mmap(nullptr, 4096 * sizeof(Result), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0));
    std::fflush(stdout);
    if (!fork()) {                                     // one pass without a stop: how many places it has
      w.passTop = nullptr;
      w.counting = shared;
      w.places = 0;
      return;
    }
    int status = 0;
    ::wait(&status);
    const unsigned n = shared->places;
    if (s.faster && !shared->faster) {
      munmap(shared, 4096 * sizeof(Result));
      done = false;
      return;
    }
    unsigned failed = 0, running = 0;
    for (unsigned k = 0; k < n; ++k) {
      if ((gOnly >= 0 && k != unsigned(gOnly)) || (n - 1 - k) % s.stride) continue;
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
      if ((gOnly >= 0 && k != unsigned(gOnly)) || (n - 1 - k) % s.stride) continue;
      peak = std::max(peak, r.peak), blind = std::max(blind, r.blind), high = std::max(high, r.high);
      if (!r.where[0]) std::snprintf(shared[k].failed, sizeof r.failed, "no result");
      if (r.failed[0]) {
        ++failed;
        auto &e = why[std::string(r.failed).substr(0, 24)];
        if (!e.first++) e.second = k;
      }
    }
    if (s.high != (gT->junctionTrips_.hotDeci == 1050)) std::printf("%s: the trip is %d\n", s.name, gT->junctionTrips_.hotDeci), ok = false;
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

double hottest() { return std::max(w.die[0], w.die[1]); }
bool levelCheckDue() { return w.now - gT->fwAtNs_[0] >= kSec; }
bool atTrip() { return hottest() * 10 >= gT->junctionTrips_.hotDeci && gT->junctionTrips_.hotDeci && gT->reached_.any(); }
bool warmed() { return hottest() > 80; }

void recordCheck()
{
#ifdef STALL_WATCH
  const std::string text = sysctlText("piano_thermal_gap");
  if (text.find("acted=0 ") != std::string::npos) w.fail("the record has no action: " + text);
  // The newest late pass: as long as the thread was away, ended on its core, with the CPU time it used and not the time it stood.
  const auto &g = gStallRecord.all_.gaps[0];
  const double away = double(w.backAt - w.stoppedAt) / 1e6;
  if (!g.acted || double(g.ms) < away - 1 || double(g.ms) > away + 160 || g.to != World::kThreadCpu) w.fail("the record is wrong: " + text);
  if (g.ownUs > 60000 || gSelfNsTotal > w.threadNs) w.fail("time without the core is booked as the thread's own: " + text);
#else
  w.fail("no record");
#endif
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
    // the onset in steps of 20 ms: from the cold die through the trip
    names.reserve(64);
    for (unsigned ms = 0; ms <= 300; ms += 20) {
      names.push_back("eight loops, " + std::to_string(ms) + " ms after they started");
      list.push_back({.name = names.back().c_str(), .load = Load::eight, .when = [] { return true; }, .end = ms % 40 ? End::late : End::woken,
                      .warmNs = ms * kMs, .limitMs = 150, .stride = 9});
    }
    // the same with High Power: between 85 C and the 105 C trip only the 50 ms guard and the interrupt look
    for (unsigned ms = 100; ms <= 340; ms += 10) {
      names.push_back("105 C trip, eight loops, " + std::to_string(ms) + " ms after they started");
      list.push_back({.name = names.back().c_str(), .load = Load::eight, .when = [] { return true; }, .end = ms % 20 ? End::late : End::woken,
                      .warmNs = ms * kMs, .limitMs = 150, .high = true, .stride = 9});
    }
    list.push_back({.name = "a pass that raises the clock itself", .load = Load::eight, .when = [] { return true; }, .warmNs = 2 * kSec, .limitMs = 75, .faster = true});
    list.push_back({.name = "105 C trip, eight loops at the trip", .load = Load::eight, .when = atTrip, .check = recordCheck, .limitMs = 75, .high = true});
    list.push_back({.name = "105 C trip, one prime core at the trip", .load = Load::prime, .when = atTrip, .check = recordCheck, .limitMs = 75, .high = true});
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
    std::printf("no stall, eight loops\nno stall, one prime core\nno stall, eight loops, 105 C trip\nno stall, at rest\n");
    return 0;
  }
  for (int i = 1; i < argc; ++i) {
    if (!std::strcmp(argv[i], "-v")) gVerbose = true;
    else if (only < 0) only = std::atoi(argv[i]);
    else gOnly = std::atoi(argv[i]);
  }
  const auto &all = scenes();
  const int extra = 4, n = int(all.size()) + extra;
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
    if (i < int(all.size())) ok = everyPlace(all[unsigned(i)]);
    else if (i == int(all.size())) ok = quiet("no stall, eight loops", Load::eight, 600 * kSec);
    else if (i == int(all.size()) + 1) ok = quiet("no stall, one prime core", Load::prime, 600 * kSec);
    else if (i == int(all.size()) + 2) ok = quiet("no stall, eight loops, 105 C trip", Load::eight, 600 * kSec, true);
    else ok = quiet("no stall, at rest", Load::none, 1800 * kSec);
    std::fflush(stdout);
    _exit(ok ? 0 : 1);
  }
  std::printf("thermal_stall: %s\n", failed ? (std::to_string(failed) + " scenes FAILED").c_str() : "all scenes passed");
  return failed ? 1 : 0;
}
