// SPDX-License-Identifier: GPL-2.0-or-later
#include "DpuBandwidth.h"
#include "DpuDpSession.h"
#include "DpuMdpClock.h"
#include "DpuModes.h"
#include "../PianoDp/DpObserve.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <map>
#include <span>
#include <string>
#include <string_view>

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "%d: %s\n", __LINE__, #expr); std::exit(1); } } while (0)

using namespace pianodpu;
using namespace pianodpu::dp;
using namespace pianodpd;

using IOReturn = int;
enum { kIOReturnSuccess, kIOReturnBusy, kIOReturnUnsupported, kIOReturnBadArgument, kIOReturnNotPermitted };
enum { kIOMapAnywhere = 1, kIOMapInhibitCache = 2 };
struct IOLock { bool held = false; };
IOLock resourceLock, requestLock;   // in the order the provider makes them
unsigned lockCount;
using IOSimpleLock = IOLock;
IOSimpleLock headWatchLock;
IOLock *IOLockAlloc() { return lockCount++ ? &requestLock : &resourceLock; }
void IOLockLock(IOLock *);
void IOLockUnlock(IOLock *);
bool IOLockTryLock(IOLock *lock) { IOLockLock(lock); return true; }
IOSimpleLock *IOSimpleLockAlloc() { return &headWatchLock; }
void IOSimpleLockLock(IOSimpleLock *lock) { IOLockLock(lock); }
void IOSimpleLockUnlock(IOSimpleLock *lock) { IOLockUnlock(lock); }
class IOInterruptEventSource {
 public:
  unsigned triggers = 0;
  void interruptOccurred(void *, void *, int)
  {
    CHECK(!requestLock.held && headWatchLock.held);
    ++triggers;
  }
};

class OSObject {
 public:
  unsigned refs = 1;
  void retain() { ++refs; }
  void release() { --refs; }
};
#define OSSafeReleaseNULL(p) do { if (p) { (p)->release(); (p) = nullptr; } } while (0)

class IOMemoryMap {
 public:
  explicit IOMemoryMap(uint64_t address) : base(address) {}
  uint64_t base;
  uintptr_t getVirtualAddress() const { return base; }
  void release() { delete this; }
};
struct IODeviceMemory : IOMemoryMap {
  using IOMemoryMap::IOMemoryMap;
  static IODeviceMemory *withRange(uint64_t base, uint32_t) { return new IODeviceMemory(base); }
  IOMemoryMap *map(unsigned) const
  {
    // The fixture supplies the display windows up front and seeds MM0 discovery.
    CHECK(false);
    return nullptr;
  }
  void release() { delete this; }
};
void *IOMallocData(size_t n) { return std::malloc(n); }
void IOFreeData(void *p, size_t) { std::free(p); }
void IOLog(const char *, unsigned long long, const char *);
void IOLog(const char *);
void IOSleep(unsigned);
void IODelay(unsigned);
uint64_t mach_absolute_time();
void absolutetime_to_nanoseconds(uint64_t time, uint64_t *ns) { *ns = time; }
namespace pianoirq {
uint32_t rd32(uintptr_t);
void wr32(uintptr_t, uint32_t);
void dsb() {}
uint32_t bootArg(const char *, uint32_t fallback) { return fallback; }
}
namespace pianodpu {
bool externalReady();
bool externalStart(uint64_t, const external::Timing &);
bool externalStop();
uint32_t externalFrames();
void externalIntfWords(pianodp::IntfWords &);
}

#include "DpuDpKernelApi.inc"
#include "DpuDpKernel.inc"

namespace {
constexpr uint32_t mm0 = 0x1234;
constexpr uint32_t savedVote = 0x20000000 | (400u << 14) | 500u;
constexpr uint32_t thirdVote = 0x20000000 | (100u << 14) | 120u;
constexpr auto inheritedHz = mdpclock::kInheritedMdpHz, highHz = mdpclock::kHighMdpHz;
constexpr Connection uhd{{0x4c2d, 0x1234, 527, 296, 12345},
                         {{4400, 3840, 88, 296, 176, true}, {2250, 2160, 10, 72, 8, true}, 594000000, 60u << 16},
                         {pianodp::kDpHbr2Khz, 4}};

// 1440p60 stays under the low core clock with one mixer.
constexpr Connection qhd{{0x4c2d, 0x1234, 527, 296, 12345},
                         {{2720, 2560, 32, 80, 48, true}, {1481, 1440, 5, 33, 3, false}, 241500000, 3928919},
                         {pianodp::kDpHbr2Khz, 4}};
static_assert(minimumMdpHz(external::timing(uhd.mode)) == kMdpLowHz && external::mixers(external::timing(uhd.mode)) == 2);
enum class Fault { none, gate, step, rpmhRead, thirdValue };

struct RpmhOp {
  bool write;
  uint32_t value;
  int rc;
};
struct RpmhScript {
  std::span<const RpmhOp> remaining;

  RpmhOp next(bool write)
  {
    CHECK(!remaining.empty() && remaining.front().write == write);
    const auto op = remaining.front();
    remaining = remaining.subspan(1);
    return op;
  }
};
RpmhScript *rpmhScript;

RpmhOp readVote(uint32_t value, int rc = Sm8750RpmhOk) { return {false, value, rc}; }
RpmhOp writeVote(uint32_t value, int rc = Sm8750RpmhOk) { return {true, value | (1u << 30), rc}; }

template <typename Operation>
void transact(std::initializer_list<RpmhOp> operations, Operation operation, bool expected)
{
  RpmhScript script{std::span(operations.begin(), operations.size())};
  rpmhScript = &script;
  CHECK(operation() == expected);
  CHECK(script.remaining.empty());
  rpmhScript = nullptr;
}

struct Hardware {
  std::map<uintptr_t, uint32_t> regs{
    {kDispCc + kCcMdssGdsc, 1u << 31}, {kDispCc + kCcMdpRcg + 4, 0x105}, {mdpclock::kMode, mdpclock::kLockDet | 1u}, {kDispCc + 4, 1},
  };
  Fault fault = Fault::none;
  uint64_t ns = 0;
  uint32_t actualVote = savedVote, frames = 0;
  unsigned steps = 0;
  bool ready = true, current = true, nomL1 = true, engineStops = true;
  std::string fail;            // the callback that fails, by its name below
  std::string calls;           // the source's and the engine's calls, one letter each
  external::Timing timing{};

  bool call(char name)
  {
    CHECK(!resourceLock.held && requestLock.held);   // the panel may vote and step meanwhile
    calls += name;
    return fail.find(name) == std::string::npos;
  }
  void clock(mdpclock::Words words)
  {
    regs[mdpclock::kL] = words.l;
    regs[mdpclock::kAlpha] = words.alpha;
  }
} hw;

OSObject owner;
} // namespace

void IOLockLock(IOLock *lock)
{
  CHECK(!lock->held);
  lock->held = true;
}
void IOLockUnlock(IOLock *lock)
{
  CHECK(lock->held);
  lock->held = false;
}
void IOLog(const char *, unsigned long long, const char *) { ++hw.steps; }
void IOLog(const char *) {}
void IOSleep(unsigned ms) { hw.ns += uint64_t(ms) * 1000000; }
void IODelay(unsigned us) { hw.ns += uint64_t(us) * 1000; }
uint64_t mach_absolute_time() { return hw.ns; }

uint32_t pianoirq::rd32(uintptr_t addr)
{
  if (addr == kDispCc + kCcMdssGdsc && hw.fault == Fault::gate) return UINT32_MAX;
  if (addr == kDispCc + kCcMdpRcg && hw.fault == Fault::step) return 1;   // RCG update still busy
  return hw.regs[addr];
}
void pianoirq::wr32(uintptr_t addr, uint32_t value)
{
  CHECK(resourceLock.held);
  if (addr == mdpclock::kMode)
    value = (value & ~mdpclock::kAckLatch) | ((value & mdpclock::kLatchInput) ? mdpclock::kAckLatch : 0);
  hw.regs[addr] = value;
}

// The engine: B its start (black), E its stop.
bool pianodpu::externalReady() { return hw.ready; }
bool pianodpu::externalStart(uint64_t generation, const external::Timing &t)
{
  CHECK(generation && gLive.bandwidth.pending && gLive.coreClock().mdpHz >= minimumMdpHz(t));
  hw.timing = t;
  return hw.call('B');
}
bool pianodpu::externalStop() { return hw.call('E') && hw.engineStops; }
uint32_t pianodpu::externalFrames() { return ++hw.frames; }
void pianodpu::externalIntfWords(pianodp::IntfWords &w) { w = {}; w.en = 1; }
bool pianodpu::dp::dpMmcxAtNomL1() { return hw.nomL1; }

int Sm8750CmdDbCopy(const Sm8750RpmhIo *, Sm8750CmdDb *) { return Sm8750RpmhNotFound; }
int Sm8750CmdDbBcm(const Sm8750CmdDb *, const char *, uint32_t *, uint32_t *, uint16_t *, uint8_t *) { return Sm8750RpmhNotFound; }
uint32_t Sm8750BcmCommand(int commit, int valid, uint32_t x, uint32_t y)
{
  return (uint32_t(commit) << 30) | (uint32_t(valid) << 29) | (x << 14) | y;
}
int Sm8750RpmhReadActive(const Sm8750RpmhIo *, uint32_t addr, uint32_t *value, Sm8750RpmhResult *)
{
  CHECK(resourceLock.held && addr == mm0);
  if (rpmhScript) {
    const auto op = rpmhScript->next(false);
    if (!op.rc) *value = op.value;
    return op.rc;
  }
  if (hw.fault == Fault::rpmhRead) return Sm8750RpmhBusy;
  *value = hw.actualVote;
  return Sm8750RpmhOk;
}
int Sm8750RpmhWriteActive(const Sm8750RpmhIo *, const Sm8750RpmhCmd *cmd, unsigned count, uint32_t wait, Sm8750RpmhResult *)
{
  CHECK(resourceLock.held && count == 1 && wait == 1 && cmd->addr == mm0 && (cmd->data & (1u << 30)));
  if (rpmhScript) {
    const auto op = rpmhScript->next(true);
    CHECK(cmd->data == op.value);
    return op.rc;
  }
  hw.actualVote = cmd->data;
  return Sm8750RpmhOk;
}

namespace {
constexpr uint32_t panelFloor = modes::mm0Field(modes::scanoutAvgKBps(kModes[1]), 1000000, 16, 2);
constexpr uint32_t bcm(uint32_t average, uint32_t peak) { return (1u << 29) | (average << 14) | peak; }
static_assert(panelFloor > 400);
constexpr uint32_t combined(uint32_t average, uint32_t peak) { return (1u << 30) | bcm(average, peak); }
constexpr uint32_t raised = combined(panelFloor + 300, 1000);

void checkBandwidth(std::string_view operation)
{
  Bandwidth vote{.addr = mm0, .unit = 1000000, .width = 16, .drv = 1};
  const auto raise = [&] { return vote.raise(1200000, 2000000); };
  const auto restore = [&] { return vote.restore(); };
  IOLockLock(&resourceLock);
  for (int rc : {Sm8750RpmhTimeout, Sm8750RpmhIoError, Sm8750RpmhTimeout, Sm8750RpmhIoError}) {
    if (operation == "raise") {
      transact({readVote(0, rc)}, raise, false);
      CHECK(!vote.pending);
      transact({readVote(savedVote), writeVote(raised), readVote(raised)}, raise, true);
      transact({readVote(raised), writeVote(savedVote), readVote(savedVote)}, restore, true);
      transact({readVote(UINT32_MAX)}, raise, false);
      CHECK(!vote.pending);
      transact({readVote(savedVote), writeVote(raised), readVote(thirdVote)}, raise, false);
      CHECK(vote.pending && vote.saved == savedVote && vote.target == raised);
      transact({readVote(savedVote)}, restore, true);
      transact({readVote(savedVote), writeVote(raised, rc)}, raise, false);
      CHECK(vote.pending && vote.saved == savedVote && vote.attempted == raised);
      transact({readVote(raised), writeVote(savedVote), readVote(savedVote)}, restore, true);
    }
    transact({readVote(savedVote), writeVote(raised), readVote(raised)}, raise, true);
    CHECK(vote.pending && vote.saved == savedVote && vote.added == 300 && vote.peak == 1000);

    if (operation == "panel-vote") {
      constexpr uint32_t lowPanel = bcm(10, 1200), lowCombined = combined(panelFloor + 300, 1200);
      constexpr uint32_t highPanel = bcm(panelFloor + 200, 1100), highCombined = combined(panelFloor + 500, 1100);
      const auto panel = [&](uint32_t value) { return vote.panelVote(mm0, value); };
      CHECK(!vote.panelVote(mm0 + 4, lowPanel));
      transact({writeVote(lowCombined, rc)}, [&] { return panel(lowPanel); }, false);
      CHECK(vote.pending && vote.target == raised && vote.saved == savedVote && vote.attempted == lowCombined);
      transact({writeVote(lowCombined), readVote(lowCombined)}, [&] { return panel(lowPanel); }, true);
      CHECK(vote.saved == lowPanel && vote.target == lowCombined && clkread::bcmX(lowCombined) == vote.floor + vote.added);
      transact({writeVote(highCombined), readVote(0, rc)}, [&] { return panel(highPanel); }, false);
      CHECK(vote.pending && vote.target == lowCombined && vote.saved == lowPanel && vote.attempted == highCombined);
      transact({writeVote(highCombined), readVote(highCombined)}, [&] { return panel(highPanel); }, true);
      CHECK(vote.saved == highPanel && vote.target == highCombined && vote.attempted == highCombined);
      transact({readVote(highCombined), writeVote(highPanel), readVote(highPanel)}, restore, true);
    } else if (operation == "restore") {
      transact({readVote(0, rc)}, restore, false);
      CHECK(vote.pending);
      transact({readVote(savedVote)}, restore, true);  // Already saved: zero writes.
      CHECK(!vote.pending);
      transact({readVote(savedVote), writeVote(raised), readVote(raised)}, raise, true);
      transact({readVote(UINT32_MAX)}, restore, false);
      CHECK(vote.pending);
      transact({readVote(thirdVote)}, restore, false);  // Unknown vote: zero writes.
      CHECK(vote.pending && vote.saved == savedVote && vote.target == raised);
      transact({readVote(raised), writeVote(savedVote, rc)}, restore, false);
      CHECK(vote.pending);
      transact({readVote(raised), writeVote(savedVote), readVote(0, rc)}, restore, false);
      CHECK(vote.pending);
      transact({readVote(raised), writeVote(savedVote), readVote(thirdVote)}, restore, false);
      CHECK(vote.pending);

      constexpr uint32_t otherPanel = bcm(20, 1300), attempted = combined(panelFloor + 300, 1300);
      transact({writeVote(attempted, rc)}, [&] { return vote.panelVote(mm0, otherPanel); }, false);
      CHECK(vote.pending && vote.attempted == attempted && vote.target == raised && vote.saved == savedVote);
      const bool useAttempted = rc == Sm8750RpmhTimeout;
      transact({readVote(useAttempted ? attempted : raised), writeVote(savedVote), readVote(savedVote)}, restore, true);
    } else {
      transact({readVote(raised), writeVote(savedVote), readVote(savedVote)}, restore, true);
    }
    CHECK(!vote.pending);
  }
  IOLockUnlock(&resourceLock);
}

// Letters: C the pixel clock and the stream's words, V the controller sends, I it idles, U the clocks down.
const Source source{
  &hw,
  [](void *, uint64_t generation) { return generation == 1 && hw.current; },
  [](void *) { return hw.call('C'); },
  [](void *) { return hw.call('V'); },
  [](void *) { return hw.call('I'); },
  [](void *) { return hw.call('U'); },
};

Request request(Action action, const Connection &connection = uhd, uint64_t generation = 1, OSObject *who = &owner)
{
  Request r{.action = action, .generation = generation};
  CHECK(dpScanoutRequest(&r, action == Action::query ? nullptr : static_cast<const void *>(&connection), &source, who) == kIOReturnSuccess);
  return r;
}
bool restored()
{
  return !gSession.owned() && !gOwner && owner.refs == 1 && !gLive.bandwidth.pending && !gLive.mdpLease.minimumHz &&
         gLive.coreClock().mdpHz == inheritedHz && (hw.actualVote & 0x3fffffffu) == savedVote;
}

void setup()
{
  CHECK(startDpScanout(true));
  gLive.gcc = kGcc + kGccDispAhb;
  gLive.disp = kDispCc;
  gLive.bandwidth.addr = mm0;
  gLive.bandwidth.unit = 1000000;
  gLive.bandwidth.width = 16;
  gLive.bandwidth.drv = 1;
  hw.clock(mdpclock::kInherited);
}

void checkSession()
{
  setup();
  IOInterruptEventSource watch, other;
  CHECK(dpHeadWatch(&watch, true) == kIOReturnSuccess && dpHeadWatch(&other, true) == kIOReturnBusy);
  hw.ready = false;
  CHECK(request(Action::connect).result == Result::busy && hw.calls.empty() && restored());   // the display is not translated yet
  hw.ready = true;

  Connection c = uhd;
  HeadMode list[2] = {{uhd.mode, 7}, {qhd.mode, 8}};
  c.timingId = 7;
  c.headModes = {list, 2, 1, 2560, 1440};
  const Request up = request(Action::connect, c);
  CHECK(up.result == Result::ok && hw.calls == "CVB" && watch.triggers == 1);
  CHECK(hw.timing == external::timing(uhd.mode) && up.head.generation == 1 && up.head.timingId == 7 && up.head.frame && owner.refs == 2);
  CHECK(gLive.bandwidth.pending && gLive.coreClock().mdpHz == inheritedHz);
  HeadMode out[pianodp::kMaxExternalTimingModes]{};
  Request q{.action = Action::query};
  CHECK(dpScanoutRequest(&q, out, nullptr, nullptr) == kIOReturnSuccess && q.head.generation == 1 && q.modes.count == 2 && out[1] == list[1]);
  pianodp::IntfWords words;
  CHECK(dpScanoutIntfWords(1, words) && words.en == 1 && !dpScanoutIntfWords(2, words));
  CHECK(request(Action::connect).result == Result::busy);
  CHECK(request(Action::disconnect, uhd, 2).result == Result::stale && gSession.owned());
  Request foreign{.action = Action::disconnect, .generation = 1};
  CHECK(dpScanoutRequest(&foreign, nullptr, nullptr, nullptr) == kIOReturnNotPermitted);

  // The panel goes to 144 Hz and back while the output runs: its own clock and vote, the output's on top.
  {
    const DisplayResources hold;
    CHECK(dpOwnsDisplayResources() && dpPanelMdpTarget(highHz) == highHz && dpPanelMdpTarget(inheritedHz) == inheritedHz);
    CHECK(dpUpdatePanelVote(mm0, savedVote));
  }
  // The link's session ends: the display goes dark at once, the hardware with the port's disconnect, in the reverse order. It stays
  // announced with its modes until it is withdrawn: its sleep and a link that trains again are no unplug.
  const auto dark = [&] {
    HeadMode modes[pianodp::kMaxExternalTimingModes]{};
    Request r{.action = Action::query};
    CHECK(dpScanoutRequest(&r, modes, nullptr, nullptr) == kIOReturnSuccess);
    return r.head.dark && r.head.generation == 1 && r.head.sink == c.sink && r.head.mode == c.mode && r.head.timingId == 7 &&
           r.modes.count == 2 && modes[1] == list[1];
  };
  CHECK(!up.head.dark && !q.head.dark);
  hw.current = false;
  hw.calls.clear();
  CHECK(dark() && hw.calls.empty() && gSession.owned());
  CHECK(request(Action::withdraw).result == Result::busy && watch.triggers == 1 && dark());   // the hardware first
  CHECK(request(Action::disconnect).result == Result::ok && hw.calls == "IEU" && watch.triggers == 2 && restored() && dark());
  CHECK(request(Action::disconnect).result == Result::ok && hw.calls == "IEU" && dark());   // nothing left
  hw.current = true;
  // It lights again from there, and a try that fails leaves it dark.
  hw.fail = "V";
  CHECK(request(Action::connect, c).result == Result::backend && restored() && dark());
  hw.fail = "";
  const Request lit = request(Action::connect, c);
  CHECK(lit.result == Result::ok && !lit.head.dark && lit.head.timingId == 7);
  CHECK(request(Action::disconnect).result == Result::ok && dark());
  const unsigned before = watch.triggers;
  CHECK(request(Action::withdraw).result == Result::ok && watch.triggers == before + 1);
  CHECK(!request(Action::query).head.generation && request(Action::query).result == Result::offline);

  // A timing engine that does not stop holds nothing up.
  CHECK(request(Action::connect, qhd).result == Result::ok);
  hw.engineStops = false;
  hw.calls.clear();
  CHECK(request(Action::disconnect).result == Result::ok && hw.calls == "IEU" && restored());
  hw.engineStops = true;
  // Too much for two mixers; a generation that is gone.
  Connection big = uhd;
  big.mode.horizontal = {7840, 7680, 32, 80, 48, true};
  CHECK(request(Action::connect, big).result == Result::mode && restored());
  CHECK(request(Action::connect, uhd, 2).result == Result::stale && restored());
  CHECK(dpHeadWatch(&watch, false) == kIOReturnSuccess && !gHeadWatch);
}

// The panel at 144 Hz when the output comes, and the clock the output needs when the panel is slower.
void checkClock()
{
  setup();
  Connection c = uhd;
  c.mode.horizontal = {2640, 2560, 32, 40, 8, true};
  c.mode.vertical = {1543, 1440, 8, 6, 89, false};
  c.mode.pixelHz = 540000000;   // 550 MHz of core clock for one mixer
  CHECK(minimumMdpHz(external::timing(c.mode)) == kMdpHighHz);
  hw.nomL1 = false;
  CHECK(request(Action::connect, c).result == Result::backend && hw.calls.empty() && restored());
  hw.nomL1 = true;
  CHECK(request(Action::connect, c).result == Result::ok && gLive.coreClock().mdpHz == highHz && hw.steps == 1);
  {
    const DisplayResources hold;
    CHECK(dpPanelMdpTarget(inheritedHz) == highHz);
    dpPanelMdpApplied(inheritedHz);
  }
  CHECK(request(Action::disconnect).result == Result::ok && restored());
}

// Each step of the way up fails: what went before goes down again.
void checkFailures()
{
  setup();
  const struct { const char *fail, *calls; } cases[] = {{"C", "CU"}, {"V", "CVIU"}, {"B", "CVBIU"}};
  for (const auto &c : cases) {
    hw.fail = c.fail;
    hw.calls.clear();
    CHECK(request(Action::connect).result == Result::backend && hw.calls == c.calls && restored());
  }
  // The same failures of a fast mode that raised the MDP core clock before it never started: the clock returns to the
  // inherited 532 MHz and the DP bandwidth vote goes back with it.
  Connection fast = uhd;
  fast.mode.horizontal = {2640, 2560, 32, 40, 8, true};
  fast.mode.vertical = {1543, 1440, 8, 6, 89, false};
  fast.mode.pixelHz = 540000000;
  CHECK(minimumMdpHz(external::timing(fast.mode)) == kMdpHighHz);
  for (const auto &c : cases) {
    hw.fail = c.fail;
    hw.calls.clear();
    CHECK(request(Action::connect, fast).result == Result::backend && hw.calls == c.calls && restored());
    CHECK(gLive.coreClock().mdpHz == inheritedHz && (hw.actualVote & 0x3fffffffu) == savedVote);
  }
  // The link's clocks do not go down: held, and the next try finishes.
  hw.fail = "";
  CHECK(request(Action::connect).result == Result::ok);
  hw.fail = "U";
  hw.calls.clear();
  CHECK(request(Action::disconnect).result == Result::held && hw.calls == "IEU" && gSession.owned() && owner.refs == 2);
  CHECK(request(Action::connect).result == Result::busy);
  hw.fail = "";
  CHECK(request(Action::disconnect).result == Result::ok && hw.calls == "IEUU" && restored());
}

void checkRelease(Fault fault)
{
  setup();
  Connection c = uhd;
  c.mode.horizontal = {2640, 2560, 32, 40, 8, true};
  c.mode.vertical = {1543, 1440, 8, 6, 89, false};
  c.mode.pixelHz = 540000000;
  CHECK(request(Action::connect, c).result == Result::ok);
  const uint32_t target = gLive.bandwidth.target;
  hw.fault = fault;
  if (fault == Fault::thirdValue) hw.actualVote = thirdVote;
  hw.calls.clear();
  for (unsigned i = 0; i < 2; ++i) {
    CHECK(request(Action::disconnect).result == Result::held && hw.calls == "IEU" && owner.refs == 2 && gLive.bandwidth.pending);
    if (fault == Fault::thirdValue) CHECK(hw.actualVote == thirdVote);   // somebody else's vote stays
  }
  hw.fault = Fault::none;
  hw.actualVote = target;
  CHECK(request(Action::disconnect).result == Result::ok && hw.calls == "IEU" && restored());
}
} // namespace

int main(int argc, char **argv)
{
  CHECK(argc == 3);
  const std::string_view phase = argv[1], scenario = argv[2];
  std::fprintf(stderr, "PianoDpu DP provider: %s / %s\n", argv[1], argv[2]);
  if (phase == "bandwidth") {
    CHECK(scenario == "raise" || scenario == "panel-vote" || scenario == "restore");
    checkBandwidth(scenario);
  } else if (phase == "session") {
    CHECK(scenario == "life" || scenario == "clock" || scenario == "failures");
    scenario == "life" ? checkSession() : scenario == "clock" ? checkClock() : checkFailures();
  } else {
    CHECK(phase == "release");
    Fault fault = Fault::none;
    if (scenario == "gate") fault = Fault::gate;
    if (scenario == "step") fault = Fault::step;
    if (scenario == "rpmh-read") fault = Fault::rpmhRead;
    if (scenario == "third-vote") fault = Fault::thirdValue;
    CHECK(fault != Fault::none);
    checkRelease(fault);
  }
}
