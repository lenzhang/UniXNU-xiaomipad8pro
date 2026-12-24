// SPDX-License-Identifier: GPL-2.0-or-later
#include "DpuBandwidth.h"
#include "DpuDpScanout.h"
#include "DpuMdpClock.h"
#include "DpuModes.h"
#include "PianoDpuFlipClient.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <map>
#include <span>
#include <string_view>

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "%d: %s\n", __LINE__, #expr); std::exit(1); } } while (0)

using namespace pianodpu;
using namespace pianodpu::dp;
using namespace pianodpd;

using IOReturn = int;
enum { kIOReturnSuccess, kIOReturnBusy, kIOReturnUnsupported, kIOReturnBadArgument, kIOReturnNotPermitted };
enum { kIOMapAnywhere = 1, kIOMapInhibitCache = 2 };
struct IOLock { bool held = false; };
IOLock requestLock, flipLock;
using IOSimpleLock = IOLock;
IOSimpleLock headWatchLock;
IOLock *IOLockAlloc() { return &requestLock; }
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
IOLock *flipTransactionLock() { return &flipLock; }
bool flipPanelPaused() { return false; }
bool flipYieldDirectAndCursor(IOLock *, uint32_t);
void flipRouteChanged();
}

#include "DpuDpKernelApi.inc"
#include "DpuDpKernel.inc"

namespace {
constexpr uint32_t mm0 = 0x1234, pipes = (1u << 8) | (1u << 9);
constexpr uint32_t savedVote = 0x20000000 | (400u << 14) | 500u;
constexpr uint32_t thirdVote = 0x20000000 | (100u << 14) | 120u;
constexpr uint32_t dpCtl = kMdp + kCtlBase + kCtlStride;
constexpr uint32_t dpIntf = kMdp + kIntfBase;
constexpr auto inheritedHz = mdpclock::kInheritedMdpHz, highHz = mdpclock::kHighMdpHz;
constexpr Connection uhd{{0x4c2d, 0x1234, 527, 296, 12345},
                         {{4400, 3840, 88, 296, 176, true}, {2250, 2160, 10, 72, 8, true}, 594000000, 60u << 16},
                         {pianodp::kDpHbr2Khz, 4}};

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
    {kMdp + kCtlBase + kCtlIntfActive, 6}, {kMdp + kCtlBase + kCtlIntfMaster, 2},
    {kMdp + kCtlBase + kCtlLayerActive, 3},
    {dpIntf + kIntfMux, 0x40f}, {dpIntf + kIntfStride + kIntfEn, 1}, {dpIntf + 2 * kIntfStride + kIntfEn, 1},
    {dpIntf + kIntfStride + kIntfStatus, 1}, {dpIntf + 2 * kIntfStride + kIntfStatus, 1},
    {dpIntf + 2 * kIntfStride + kIntfMux, 1},
    {kDispCc + kCcMdssGdsc, 1u << 31}, {kDispCc + kCcMdpRcg + 4, 0x105},
    {mdpclock::kMode, mdpclock::kLockDet | 1u}, {kDispCc + 4, 1},
  };
  Fault fault = Fault::none;
  uint64_t ns = 0;
  uint32_t actualVote = savedVote;
  const char *stepResult = nullptr;
  unsigned reads = 0, writes = 0, steps = 0, retired = 0, unconfigured = 0, vbifReleased = 0;
  unsigned routeStores = 0, routeChanges = 0;
  bool early = false, current = true, configured = false, video = false, enteredRelease = false;
  bool observeUnlock = false;
  unsigned vbifReleaseReads = 0;
  uint32_t pipesAtLock = 0, pipesAtUnlock = 0;

  void clock(mdpclock::Words words)
  {
    regs[mdpclock::kL] = words.l;
    regs[mdpclock::kAlpha] = words.alpha;
  }

  void tick(unsigned us)
  {
    ns += uint64_t(us) * 1000;
    regs[dpIntf + kIntfStatus] = regs[dpIntf + kIntfEn];
    if (regs[dpIntf + kIntfStatus]) ++regs[dpIntf + kIntfFrameCount];
    regs[dpCtl + kCtlSwReset] = regs[dpCtl + kCtlFlush] = 0;
  }

  void inject()
  {
    enteredRelease = true;
    observeUnlock = true;
    if (fault == Fault::thirdValue) actualVote = thirdVote;
  }
} hw;

OSObject owner;
uint32_t pixels[kSlotCount];   // The desktop fixture never supplies a producer.
} // namespace

void IOLockLock(IOLock *lock)
{
  CHECK(!lock->held);
  if (lock == &flipLock && hw.observeUnlock) hw.pipesAtLock = gHeldPipes;
  lock->held = true;
}
void IOLockUnlock(IOLock *lock)
{
  CHECK(lock->held);
  if (lock == &flipLock && hw.observeUnlock && hw.pipesAtLock) {
    CHECK(gScanout.ownsLease());
    hw.pipesAtUnlock = gHeldPipes;
    hw.observeUnlock = false;
  }
  lock->held = false;
}
void IOLog(const char *, unsigned long long, const char *why) { ++hw.steps; hw.stepResult = why; }
void IOSleep(unsigned ms) { hw.tick(ms * 1000); }
void IODelay(unsigned us) { hw.tick(us); }
uint64_t mach_absolute_time() { return hw.ns; }

uint32_t pianoirq::rd32(uintptr_t addr)
{
  if (hw.enteredRelease && addr == kDispCc + kCcMdssGdsc && hw.fault == Fault::gate) return UINT32_MAX;
  if (hw.enteredRelease && addr == kDispCc + kCcMdpRcg && hw.fault == Fault::step) return 1; // RCG update still busy.
  const uint32_t value = hw.regs[addr];
  if ((addr == kVbif + kVbifHaltStatus || addr == kVbif + kVbifHaltRequest) &&
      hw.vbifReleaseReads && !--hw.vbifReleaseReads) {
    CHECK(!value && !hw.configured && !hw.video && !gLive.dmaPinned);
    hw.inject();
  }
  return value;
}

void pianoirq::wr32(uintptr_t addr, uint32_t value)
{
  if (addr == mdpclock::kMode) {
    CHECK(flipLock.held);
    value = (value & ~mdpclock::kAckLatch) | ((value & mdpclock::kLatchInput) ? mdpclock::kAckLatch : 0);
  }
  if (addr == kVbif + kVbifHaltRequest) {
    hw.regs[kVbif + kVbifHaltStatus] = value;
    if (!value) {
      CHECK(hw.retired == 1 && hw.unconfigured == 1);
      ++hw.vbifReleased;
      hw.vbifReleaseReads = 2;
    }
  }
  hw.regs[addr] = value;
  const uint64_t ctl = addr - kMdp - kCtlBase, lm = addr - kMdp - kLmBase;
  CHECK(hw.routeStores == hw.routeChanges);
  if ((ctl < kCtlCount * kCtlStride && ctl % kCtlStride != kCtlFlush) || lm < kLmCount * kLmStride) ++hw.routeStores;
}

// Each store to a controller or a mixer is told to the flip engine, after it went out; a frame's flush is not.
void pianodpu::flipRouteChanged()
{
  CHECK(++hw.routeChanges == hw.routeStores);
}

bool pianodpu::flipYieldDirectAndCursor(IOLock *lock, uint32_t mask)
{
  CHECK(lock == &flipLock && lock->held && requestLock.held);
  CHECK(mask == pipes && dpScanoutBlocksDirect() && dpScanoutHoldsPipe(overlay::kCursorPipe));
  if (hw.early) {
    // Inject an outstanding shared lease at the yield boundary, then lose the
    // generation before this acquisition can touch VBIF or configure a stream.
    gLive.mdpLease = {inheritedHz, uint32_t(highHz)};
    gLive.bandwidth.pending = true;
    gLive.bandwidth.saved = savedVote;
    gLive.bandwidth.target = gLive.bandwidth.attempted = thirdVote + 1;
    hw.actualVote = gLive.bandwidth.target;
    hw.clock(mdpclock::kHigh);
    hw.current = false;
    hw.inject();
  }
  return true;
}

bool pianodpu::dp::dpMmcxAtNomL1() { return true; }
IOReturn pianodpu::dp::dpDmaHealth(bool) { return kIOReturnSuccess; }
bool pianodpu::dp::mapDpDma(unsigned slot, uint32_t, void *&address)
{
  CHECK(hw.configured && slot < kSlotCount);
  address = &pixels[slot];
  return true;
}
void pianodpu::dp::cleanDpDma(const void *, size_t) {}
bool pianodpu::dp::retireDpDma(bool quiescent)
{
  CHECK(quiescent && !hw.video && !hw.regs[dpIntf + kIntfEn] && gLive.haltAcknowledged);
  ++hw.retired;
  return true;
}

int Sm8750CmdDbCopy(const Sm8750RpmhIo *, Sm8750CmdDb *) { return Sm8750RpmhNotFound; }
int Sm8750CmdDbBcm(const Sm8750CmdDb *, const char *, uint32_t *, uint32_t *, uint16_t *, uint8_t *) { return Sm8750RpmhNotFound; }
uint32_t Sm8750BcmCommand(int commit, int valid, uint32_t x, uint32_t y)
{
  return (uint32_t(commit) << 30) | (uint32_t(valid) << 29) | (x << 14) | y;
}
int Sm8750RpmhReadActive(const Sm8750RpmhIo *, uint32_t addr, uint32_t *value, Sm8750RpmhResult *)
{
  CHECK(flipLock.held && addr == mm0);
  if (rpmhScript) {
    const auto op = rpmhScript->next(false);
    if (!op.rc) *value = op.value;
    return op.rc;
  }
  ++hw.reads;
  if (hw.enteredRelease && hw.fault == Fault::rpmhRead) return Sm8750RpmhBusy;
  *value = hw.actualVote;
  return Sm8750RpmhOk;
}
int Sm8750RpmhWriteActive(const Sm8750RpmhIo *, const Sm8750RpmhCmd *cmd, unsigned count, uint32_t wait, Sm8750RpmhResult *)
{
  CHECK(flipLock.held && count == 1 && wait == 1 && cmd->addr == mm0 && (cmd->data & (1u << 30)));
  if (rpmhScript) {
    const auto op = rpmhScript->next(true);
    CHECK(cmd->data == op.value);
    return op.rc;
  }
  ++hw.writes;
  hw.actualVote = cmd->data;
  return Sm8750RpmhOk;
}

namespace {
constexpr Vote dpVote{.addedAverageBps = 1200000000, .aggregatePeakBps = 2000000000};
constexpr uint32_t panelFloor = modes::mm0Field(modes::scanoutAvgKBps(kModes[1]), 1000000, 16, 2);
constexpr uint32_t bcm(uint32_t average, uint32_t peak) { return (1u << 29) | (average << 14) | peak; }
static_assert(panelFloor > 400);
constexpr uint32_t combined(uint32_t average, uint32_t peak) { return (1u << 30) | bcm(average, peak); }
constexpr uint32_t raised = combined(panelFloor + 300, 1000);

void checkBandwidth(std::string_view operation)
{
  Bandwidth vote{.addr = mm0, .unit = 1000000, .width = 16, .drv = 1};
  const auto raise = [&] { return vote.raise(dpVote); };
  const auto restore = [&] { return vote.restore(); };
  IOLockLock(&flipLock);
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
  IOLockUnlock(&flipLock);
}

const Source source{
  &hw,
  [](void *, uint64_t generation) { return generation == 1 && hw.current; },
  [](void *, uint32_t, const pianodp::DpMsaTu &) { hw.configured = true; return true; },
  [](void *) { CHECK(hw.configured); hw.video = true; return true; },
  [](void *) { CHECK(gLive.haltAcknowledged && hw.video); hw.video = false; return true; },
  [](void *) { CHECK(hw.configured && !hw.video && hw.retired == 1); hw.configured = false; ++hw.unconfigured; return true; },
};

Request request(Action action)
{
  Request r{.action = action, .generation = 1};
  CHECK(dpScanoutRequest(&r, &uhd, &source, &owner) == kIOReturnSuccess);
  return r;
}

void checkRelease(bool early, Fault fault)
{
  CHECK(startDpScanout(true));
  IOInterruptEventSource watch, other;
  CHECK(dpHeadWatch(&watch, true) == kIOReturnSuccess);
  CHECK(dpHeadWatch(&other, true) == kIOReturnBusy);
  dpPanelReady();
  gStream = Stream::desktop;
  gLive.gcc = kGcc + kGccDispAhb;
  gLive.disp = kDispCc;
  gLive.mdp = kMdp;
  gLive.vbif = kVbif;
  gLive.bandwidth.addr = mm0;
  gLive.bandwidth.unit = 1000000;
  gLive.bandwidth.width = 16;
  gLive.bandwidth.drv = 1;
  hw.clock(mdpclock::kInherited);
  hw.early = early;
  hw.fault = fault;

  const auto connection = request(Action::connect);
  if (early) {
    CHECK(connection.result == Result::held);
    CHECK(watch.triggers == 0);
  } else {
    CHECK(watch.triggers == 1 && other.triggers == 0);
    CHECK(connection.result == Result::ok && gScanout.head().generation == 1 && gLive.width == 3840 && gLive.height == 2160);
    CHECK(gHeldPipes == pipes && gScanout.heldPipes() == pipes && gLive.coreClock().mdpHz == highHz);
    CHECK(hw.configured && hw.video && gLive.dmaPinned && gLive.bandwidth.pending);
    CHECK(request(Action::disconnect).result == Result::held);
    CHECK(watch.triggers == 2);
  }
  CHECK(hw.routeStores == hw.routeChanges && (hw.routeStores > 0) == !early);
  CHECK(dpHeadWatch(&watch, false) == kIOReturnSuccess && gHeadWatch == nullptr);
  CHECK(hw.enteredRelease && !hw.observeUnlock && hw.pipesAtLock == pipes);
  CHECK(hw.retired == unsigned(!early) && hw.unconfigured == unsigned(!early) && hw.vbifReleased == unsigned(!early));
  CHECK(!gLive.dmaPinned && !gLive.streamAttempted && !gLive.haltRequested && !gLive.haltAcknowledged);
  for (auto *frame : gLive.frames) CHECK(!frame);
  CHECK(!hw.configured && !hw.video);
  CHECK(!gScanout.head().generation && gScanout.ownsLease() && gScanout.heldPipes() == pipes && owner.refs == 2);
  CHECK(gLive.mdpLease.panelHz == inheritedHz && gLive.mdpLease.minimumHz == highHz);
  CHECK(gLive.bandwidth.pending && gLive.bandwidth.saved == savedVote);
  const bool triedClock = fault != Fault::gate;
  CHECK(hw.steps == unsigned(!early) + unsigned(triedClock));
  if (fault == Fault::step)
    CHECK(std::string_view(hw.stepResult) == mdpclock::text(mdpclock::Fail::rcgBusy, false));
  CHECK(hw.pipesAtUnlock == 0); // Observe the store while the flip lock is still held.
  IOLockLock(&flipLock);
  CHECK(gHeldPipes == 0 && !dpScanoutBlocksDirect() && !dpScanoutHoldsPipe(overlay::kCursorPipe) && !dpScanoutHoldsPipe(9));
  IOLockUnlock(&flipLock);

  const auto target = gLive.bandwidth.target;
  const auto attempts = hw.reads;
  const auto writes = hw.writes;
  CHECK(request(Action::disconnect).result == Result::held);
  CHECK(gScanout.ownsLease() && gHeldPipes == 0 && gLive.bandwidth.pending && hw.writes == writes);
  CHECK(gLive.mdpLease.panelHz == inheritedHz && gLive.mdpLease.minimumHz == highHz && gLive.bandwidth.target == target);
  CHECK(hw.reads - attempts == unsigned(fault == Fault::rpmhRead || fault == Fault::thirdValue));
  hw.fault = Fault::none;
  hw.actualVote = target;
  CHECK(request(Action::disconnect).result == Result::ok);
  CHECK(!gScanout.ownsLease() && !gScanout.heldPipes() && owner.refs == 1);
  CHECK(!gLive.bandwidth.pending && !gLive.mdpLease.panelHz && !gLive.mdpLease.minimumHz);
  CHECK(gLive.coreClock().mdpHz == inheritedHz && (hw.actualVote & 0x3fffffffu) == savedVote && hw.writes == writes + 1);
  CHECK(hw.retired == unsigned(!early) && hw.unconfigured == unsigned(!early) && hw.vbifReleased == unsigned(!early));
}
} // namespace

int main(int argc, char **argv)
{
  CHECK(argc == 3);
  const std::string_view phase = argv[1], scenario = argv[2];
  if (phase == "bandwidth") {
    CHECK(scenario == "raise" || scenario == "panel-vote" || scenario == "restore");
    std::fprintf(stderr, "PianoDpu Bandwidth: %s\n", argv[2]);
    checkBandwidth(scenario);
    return 0;
  }
  CHECK(phase == "after-yield" || phase == "online");
  Fault fault = Fault::none;
  if (scenario == "gate") fault = Fault::gate;
  if (scenario == "step") fault = Fault::step;
  if (scenario == "rpmh-read") fault = Fault::rpmhRead;
  if (scenario == "third-vote") fault = Fault::thirdValue;
  CHECK(fault != Fault::none);
  std::fprintf(stderr, "PianoDpu provider release: %s / %s\n", argv[1], argv[2]);
  checkRelease(phase == "after-yield", fault);
}
