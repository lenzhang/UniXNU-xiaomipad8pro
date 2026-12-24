// SPDX-License-Identifier: GPL-2.0-or-later
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <libkern/c++/OSObject.h>
#include "../common/PianoIrq.h"
#include "DpuBandwidth.h"
#include "DpuClockRead.h"
#include "DpuDpKernel.h"
#include "DpuFlipKernel.h"
#include "DpuMdpClock.h"
#include "DpuModes.h"
#include "PianoDpuFlipClient.h"

namespace pianodpu::dp {

namespace {

using namespace pianodpd;
using pianoirq::dsb;
using pianoirq::rd32;
using pianoirq::wr32;
constexpr uint32_t kVbifHaltRequest = 0x200, kVbifHaltStatus = 0x204;
constexpr unsigned kFirstDpXin = 14;

IOLock *gLock;
IOSimpleLock *gHeadWatchLock;
IOInterruptEventSource *gHeadWatch;
Scanout gScanout;
OSObject *gOwner;
bool gPanelReady;
Stream gStream;
// DP request lock -> flip lock. The flip lock protects the reservation,
// shared clock and bandwidth, including while acquisition sleeps for a flip.
uint32_t gHeldPipes;

IOMemoryMap *mapRange(uint64_t base, uint32_t bytes)
{
  auto *memory = IODeviceMemory::withRange(base, bytes);
  auto *mapping = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  OSSafeReleaseNULL(memory);
  return mapping;
}

uintptr_t map(uint64_t base, uint32_t bytes)
{
  auto *mapping = mapRange(base, bytes);
  return mapping ? mapping->getVirtualAddress() : 0; // shared MMIO, held for this boot profile
}

void delay(void *, unsigned us)
{
  if (us >= 1000) IOSleep(us / 1000);
  if (us % 1000) IODelay(us % 1000);
}

uint32_t rpmhRead(void *base, uint32_t off) { return rd32(uintptr_t(base) + off); }
void rpmhWrite(void *base, uint32_t off, uint32_t value) { wr32(uintptr_t(base) + off, value); }

struct Bandwidth {
  uint32_t addr = 0, unit = 0, saved = 0, target = 0, attempted = 0;
  uint32_t added = 0, peak = 0, floor = 0;
  uint16_t width = 0;
  uintptr_t drv = 0;
  bool pending = false;

  bool discover()
  {
    if (drv) return true;
    auto *mapping = mapRange(0x81c60000, Sm8750CmdDbBytes);
    if (!mapping) return false;
    const uintptr_t base = mapping->getVirtualAddress();
    auto *db = static_cast<Sm8750CmdDb *>(IOMallocData(sizeof(Sm8750CmdDb)));
    const Sm8750RpmhIo io{reinterpret_cast<void *>(base), rpmhRead, nullptr, nullptr};
    uint8_t vcd;
    const bool ok = base && db && !Sm8750CmdDbCopy(&io, db) &&
                    !Sm8750CmdDbBcm(db, "MM0", &addr, &unit, &width, &vcd) && unit && width;
    if (db) IOFreeData(db, sizeof(*db));
    mapping->release();
    if (ok) drv = map(0x16520000, 0x10000);
    return drv;
  }

  Sm8750RpmhIo io() const { return {reinterpret_cast<void *>(drv), rpmhRead, rpmhWrite, delay}; }

  bool read(uint32_t &value)
  {
    const auto bus = io();
    Sm8750RpmhResult result{};
    const int rc = Sm8750RpmhReadActive(&bus, addr, &value, &result);
    return !rc && value != UINT32_MAX;
  }

  bool set(uint32_t value)
  {
    const auto bus = io();
    const Sm8750RpmhCmd cmd{addr, value | (1u << 30)};
    Sm8750RpmhResult result{};
    const int rc = Sm8750RpmhWriteActive(&bus, &cmd, 1, 1, &result);
    uint32_t actual;
    return !rc && read(actual) && !((actual ^ value) & 0x3fffffffu);
  }

  uint32_t combinedVote(uint32_t base) const
  {
    const modes::Mm0Vote panel = clkread::bcmValid(base) ? modes::Mm0Vote{clkread::bcmX(base), clkread::bcmY(base)} : modes::Mm0Vote{};
    const auto vote = modes::mergeDpMm0(panel, {added, peak}, floor);
    return vote.average ? Sm8750BcmCommand(1, 1, vote.average, vote.peak) : 0;
  }

  bool raise(const Vote &vote)
  {
    if (!discover() || !read(saved)) return false;
    peak = modes::mm0Field(uint32_t(vote.aggregatePeakBps / 1000), unit, width, 1);
    added = modes::mm0Field(uint32_t(vote.addedAverageBps / 1000), unit, width, 2);
    floor = modes::mm0Field(modes::scanoutAvgKBps(kModes[1]), unit, width, 2);
    target = attempted = combinedVote(saved);
    if (!target) return false;
    pending = true;
    return set(target);
  }

  bool panelVote(uint32_t address, uint32_t value)
  {
    if (address != addr) return false;
    const uint32_t combined = combinedVote(value);
    if (!combined) return false;
    attempted = combined;
    if (!set(combined)) return false;
    target = combined;
    saved = value;
    return true;
  }

  bool restore()
  {
    if (!pending) return true;
    uint32_t actual;
    if (!read(actual)) return false;
    if ((actual ^ saved) & 0x3fffffffu) {
      if ((((actual ^ target) & 0x3fffffffu) && ((actual ^ attempted) & 0x3fffffffu)) || !set(saved & 0x3fffffffu)) return false;
    }
    pending = false;
    return true;
  }
};

struct Live {
  Source source{};
  const Pixels *producer = nullptr;
  uintptr_t mdp = 0, vbif = 0, disp = 0, gcc = 0;
  void *frames[kSlotCount]{};
  uint32_t stride = 0, width = 0, height = 0, haltMask = 0;
  MdpLease mdpLease;
  bool querying = false, queryBusy = false;
  bool dmaPinned = false, streamAttempted = false, haltRequested = false, haltAcknowledged = false;
  Bandwidth bandwidth;

  bool dispBusOn() const
  {
    const uint32_t ahb = gcc ? rd32(gcc) : UINT32_MAX;
    return branchOn(ahb) || branchHwGated(ahb);
  }

  uint32_t clocks(uint64_t reg) const
  {
    if (reg == kGcc + kGccDispAhb) return gcc ? rd32(gcc) : UINT32_MAX;
    if (reg == kGcc + kGccDispHfAxi) return gcc ? rd32(gcc + kGccDispHfAxi - kGccDispAhb) : UINT32_MAX;
    if (disp && reg >= kDispCc && reg < kDispCc + 0xa000 && dispBusOn()) return rd32(disp + reg - kDispCc);
    return UINT32_MAX;
  }

  ClockGate gate() const
  {
    ClockGate g;
    g.gccDispAhb = clocks(kGcc + kGccDispAhb);
    if (!branchOn(g.gccDispAhb) && !branchHwGated(g.gccDispAhb)) return g;
    g.gdsc = clocks(kDispCc + kCcMdssGdsc);
    g.ahb = clocks(kDispCc + kCcAhb);
    g.mdp = clocks(kDispCc + kCcMdp);
    g.nonGdscAhb = clocks(kDispCc + kCcNonGdscAhb);
    g.readable = gdscOn(g.gdsc) && branchOn(g.ahb) && branchOn(g.mdp);
    return g;
  }

  auto coreClock() const
  {
    return clkread::capture(gate(), [this](uint64_t reg) { return clocks(reg); });
  }

  bool inspect(const Connection &connection, Budget &budget)
  {
    if (!gcc) {
      const auto base = map(kGcc + (kGccDispAhb & ~4095u), 4096);
      if (base) gcc = base + (kGccDispAhb & 4095u);
    }
    if (!disp) disp = map(kDispCc, 0xa000);
    if (!mdp) mdp = map(kMdp, kMdpBytes);
    if (!vbif) vbif = map(kVbif, 4096);
    if (!mdp || !vbif || !disp || !gcc || dpDmaHealth(true) != kIOReturnSuccess) return false;
    auto *lock = flipTransactionLock();
    if (!lock) return false;
    IOLockLock(lock);
    const auto clock = coreClock();
    IOLockUnlock(lock);
    const auto rate = clock.mdpHz;
    if (!rate || rate > 575001000) return false;
    budget = {uint64_t(modes::scanoutAvgKBps(*modes::modeByHz(modes::kHighModeHz))) * 1000, kSplashPeakKBps * 1000,
              uint32_t(rate > 575000000 ? 575000000 : rate), 18900000000ull, 28500000000ull, 575000000};
    budget.canRaiseMdp = rate == mdpclock::kInheritedMdpHz && clkread::source(clock.words.cfg) == 1 &&
                         clkread::dividerX2(clock.words.cfg) == mdpclock::kDividerX2;
    const bool wantsCursorPipe = connection.mode.horizontal.active > kMaxMixerWidth ||
                                 pianoirq::bootArg(kPianoDpuCursorSwitch, 1) != 1;
    if (wantsCursorPipe) budget.yieldablePanelFetch = overlay::kCursorFetch;
    else budget.reservedFetch = overlay::kCursorFetch;
    return true;
  }

  mdpclock::Step stepCore(uint64_t rate)
  {
    struct Hal {
      Live &live;
      uint32_t rd(uint64_t pa) { return live.clocks(pa); }
      bool wr(uint64_t pa, uint32_t value)
      {
        if (!live.gate().readable || !mdpclock::storeAllowed(pa, value, rd(mdpclock::kMode), rd(mdpclock::kL))) return false;
        wr32(live.disp + pa - kDispCc, value);
        dsb();
        return true;
      }
      void delayUs(uint32_t us) { IODelay(us); }
      uint64_t nowUs()
      {
        uint64_t ns;
        absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
        return ns / 1000;
      }
    } hal{*this};
    const auto step = mdpclock::step(hal, rate);
    IOLog("PianoDpu: DP MDP clock %llu MHz: %s\n", (unsigned long long)(rate / 1000000), step.why);
    return step;
  }

  bool acquireDisplayResources(const Vote &vote)
  {
    const auto rate = coreClock().mdpHz;
    const bool raiseClock = rate < vote.minimumMdpHz;
    if (!rate || (raiseClock && (rate != mdpclock::kInheritedMdpHz || !dpMmcxAtNomL1())) || !bandwidth.raise(vote))
      return false;
    mdpLease = {rate, vote.minimumMdpHz};
    return !raiseClock || stepCore(vote.minimumMdpHz).ok;
  }

  bool releaseDisplayResources()
  {
    auto *lock = flipTransactionLock();
    if (!lock) return false;
    IOLockLock(lock);
    const bool clockRestored = !mdpLease.panelHz || coreClock().mdpHz == mdpLease.panelHz ||
                               (gate().readable && stepCore(mdpLease.panelHz).ok);
    const bool restored = clockRestored && bandwidth.restore();
    if (restored) mdpLease = {};
    gHeldPipes = 0;
    IOLockUnlock(lock);
    return restored;
  }

  Result acquire(uint64_t generation, const Plan &plan)
  {
    stride = (plan.width * 4 + 63u) & ~63u;
    width = plan.width;
    height = plan.height;
    haltMask = 0;
    for (unsigned i = 0; i < plan.path.count; ++i)
      haltMask |= 1u << (kFirstDpXin + kPipes[plan.path.pipe[i]].id - 4);
    auto *lock = flipTransactionLock();
    if (!lock) return Result::backend;
    IOLockLock(lock);
    if (flipPanelPaused()) {
      IOLockUnlock(lock);
      return Result::busy;
    }
    gHeldPipes = plan.path.pipeMask();
    if (!flipYieldDirectAndCursor(lock, gHeldPipes)) {
      IOLockUnlock(lock);
      return Result::busy;
    }
    if (!source.current(source.context, generation)) {
      IOLockUnlock(lock);
      return Result::stale;
    }
    const auto halt = readVbif(kVbifHaltRequest), status = readVbif(kVbifHaltStatus);
    const bool resources = halt != UINT32_MAX && status != UINT32_MAX && !((halt | status) & haltMask) && acquireDisplayResources(plan.vote);
    IOLockUnlock(lock);
    if (!resources) return Result::backend;
    streamAttempted = true;
    if (!source.configure(source.context, plan.vote.dpPixelHz, plan.stream)) return Result::backend;
    dmaPinned = true;
    for (unsigned i = 0; i < kSlotCount; ++i)
      if (!mapDpDma(i, stride * height, frames[i])) return Result::backend;
    if (gStream == Stream::pattern) {
      constexpr uint32_t bars[] = {0xffffff, 0xffff00, 0x00ffff, 0x00ff00, 0xff00ff, 0xff0000, 0x0000ff, 0};
      auto *pixels = static_cast<uint32_t *>(frames[0]);
      for (unsigned y = 0; y < height; ++y)
        for (unsigned x = 0; x < width; ++x)
          pixels[y * (stride / 4) + x] = bars[x * 8 / width];
    }
    return Result::ok;
  }

  bool prepare(unsigned slot, Frame &frame)
  {
    if (slot >= kSlotCount || !frames[slot]) return false;
    if (producer) {
      const auto &p = *producer;
      if (!p.address || p.stride < width * 4 || uint64_t(p.stride) * height != p.bytes) return false;
      const auto *src = static_cast<const uint8_t *>(p.address);
      auto *dst = static_cast<uint8_t *>(frames[slot]);
      for (unsigned y = 0; y < height; ++y)
        memcpy(dst + y * stride, src + y * p.stride, width * 4);
    }
    cleanDpDma(frames[slot], stride * height);
    frame = {stride, stride * height};
    return true;
  }

  bool vbifReady() const
  {
    if (!vbif || !gcc) return false;
    const uint32_t branch = clocks(kGcc + kGccDispHfAxi);
    return (branchOn(branch) || branchHwGated(branch)) && gate().readable;
  }

  uint32_t readVbif(uint32_t offset) const
  {
    return vbifReady() ? rd32(vbif + offset) : UINT32_MAX;
  }

  bool writeVbif(uint32_t offset, uint32_t value) const
  {
    if (!vbifReady()) return false;
    wr32(vbif + offset, value);
    dsb();
    return true;
  }

  bool retire()
  {
    const auto before = readVbif(kVbifHaltRequest);
    if (before == UINT32_MAX) return false;
    haltRequested = true;
    if (!writeVbif(kVbifHaltRequest, before | haltMask)) return false;
    const uint32_t requested = readVbif(kVbifHaltRequest);
    if (requested == UINT32_MAX || (requested & haltMask) != haltMask) return false;
    for (unsigned i = 0; i < 100; ++i) {
      const auto status = readVbif(kVbifHaltStatus);
      if (status == UINT32_MAX) return false;
      if ((status & haltMask) == haltMask) {
        haltAcknowledged = true;
        return true;
      }
      delay(nullptr, 1000);
    }
    return false;
  }

  bool release(bool wasStaged)
  {
    if (dmaPinned) {
      bool quiescent = !wasStaged;
      if (wasStaged && haltAcknowledged) {
        const auto request = readVbif(kVbifHaltRequest), status = readVbif(kVbifHaltStatus);
        quiescent = request != UINT32_MAX && status != UINT32_MAX && (request & status & haltMask) == haltMask;
      }
      if (!retireDpDma(quiescent)) return false;
    }
    dmaPinned = false;
    for (auto &p : frames) p = nullptr;
    if (streamAttempted && !source.unconfigure(source.context)) return false;
    streamAttempted = false;
    if (haltRequested) {
      const auto before = readVbif(kVbifHaltRequest);
      if (before == UINT32_MAX) return false;
      if (!writeVbif(kVbifHaltRequest, before & ~haltMask) ||
          ((readVbif(kVbifHaltRequest) | readVbif(kVbifHaltStatus)) & haltMask)) return false;
      haltRequested = false;
      haltAcknowledged = false;
    }
    return releaseDisplayResources();
  }
};

Live gLive;

const Backend kBackend{
  &gLive,
  [](void *p, uint64_t gen) {
    auto &s = *static_cast<Live *>(p);
    if (!s.source.current(s.source.context, gen)) return false;
    const auto health = dpDmaHealth(!s.querying);
    s.queryBusy = health == kIOReturnBusy;
    return health == kIOReturnSuccess;
  },
  [](void *p, const Connection &c, Occupancy &, Budget &budget) { return static_cast<Live *>(p)->inspect(c, budget); },
  [](void *p, uint32_t reg, uint32_t &value) {
    auto &s = *static_cast<Live *>(p);
    if (reg >= kMdpBytes || (reg & 3) || !s.gate().readable) return false;
    value = rd32(s.mdp + reg);
    return true;
  },
  [](void *p, uint32_t reg, uint32_t value) {
    auto &s = *static_cast<Live *>(p);
    if (reg >= kMdpBytes || (reg & 3) || !s.gate().readable) return false;
    wr32(s.mdp + reg, value);
    // The controllers and the mixers are the panel's too. The flush alone goes out with every DP frame and routes nothing.
    const bool controller = reg - kCtlBase < kCtlCount * kCtlStride && (reg - kCtlBase) % kCtlStride != kCtlFlush;
    if (controller || reg - kLmBase < kLmCount * kLmStride) flipRouteChanged();
    return true;
  },
  [](void *) { dsb(); },
  delay,
  [](void *p, uint64_t generation, const Plan &plan) { return static_cast<Live *>(p)->acquire(generation, plan); },
  [](void *p, uint64_t, unsigned slot, Frame &frame) { return static_cast<Live *>(p)->prepare(slot, frame); },
  [](void *p, uint64_t) { const auto &s = static_cast<Live *>(p)->source; return s.video(s.context); },
  [](void *p, uint64_t) { const auto &s = static_cast<Live *>(p)->source; return s.idle(s.context); },
  [](void *p, uint64_t) { return static_cast<Live *>(p)->retire(); },
  [](void *p, uint64_t, bool wasStaged) { return static_cast<Live *>(p)->release(wasStaged); },
};

}  // namespace

bool startDpScanout(bool fixedPanel)
{
  gStream = streamProfile(pianoirq::bootArg);
  if (gStream != Stream::off && fixedPanel) {
    gLock = IOLockAlloc();
    if (gLock) gHeadWatchLock = IOSimpleLockAlloc();
  }
  return gLock != nullptr;
}

IOReturn dpHeadWatch(IOInterruptEventSource *source, bool attach)
{
  if (!gHeadWatchLock) return kIOReturnUnsupported;
  // The publisher holds this lock across the trigger. Detach drains a
  // trigger before the consumer removes and releases its event source.
  IOSimpleLockLock(gHeadWatchLock);
  const bool occupied = attach && gHeadWatch && source != gHeadWatch;
  if (!occupied && (attach || gHeadWatch == source)) gHeadWatch = attach ? source : nullptr;
  IOSimpleLockUnlock(gHeadWatchLock);
  return occupied ? kIOReturnBusy : kIOReturnSuccess;
}

void dpPanelReady()
{
  __atomic_store_n(&gPanelReady, true, __ATOMIC_RELEASE);
}

IOReturn dpScanoutRequest(void *request, const void *connection, const void *sourceOrPixels, OSObject *owner)
{
  if (!gLock) return kIOReturnUnsupported;
  auto *r = static_cast<Request *>(request);
  if (!r || !valid(*r)) return kIOReturnBadArgument;
  // The display work loop polls the head and must not block on a swap or
  // teardown. The port worker retries a contended mutation.
  if (!IOLockTryLock(gLock)) return kIOReturnBusy;
  OSObject *release = nullptr;
  IOReturn status = kIOReturnSuccess;
  r->head = {};
  r->modes = {};
  r->result = Result::offline;
  switch (r->action) {
  case Action::query:
    gLive.querying = true;
    gLive.queryBusy = false;
    r->head = gScanout.head();
    if (r->head.generation) r->modes = gScanout.headModes(static_cast<HeadMode *>(const_cast<void *>(connection)));
    gLive.querying = false;
    if (gLive.queryBusy) status = kIOReturnBusy;
    else if (!r->head.generation) gScanout.revoke();
    r->result = r->head.generation ? Result::ok : Result::offline;
    break;
  case Action::connect: {
    const auto *source = static_cast<const Source *>(sourceOrPixels);
    if (!connection || !source || !source->current || !source->configure || !source->video ||
        !source->idle || !source->unconfigure || !owner) {
      status = kIOReturnBadArgument;
      break;
    }
    if (!__atomic_load_n(&gPanelReady, __ATOMIC_ACQUIRE)) {
      r->result = Result::busy;
      break;
    }
    auto *flipLock = flipTransactionLock();
    if (!flipLock || !IOLockTryLock(flipLock)) {
      r->result = Result::busy;
      break;
    }
    const bool panelPaused = flipPanelPaused();
    IOLockUnlock(flipLock);
    if (panelPaused) {
      r->result = Result::busy;
      break;
    }
    if (gOwner) {
      r->result = Result::busy;
      break;
    }
    owner->retain();
    gOwner = owner;
    gLive.source = *source;
    r->result = gScanout.connect(r->generation, *static_cast<const Connection *>(connection), kBackend, &r->head);
    break;
  }
  case Action::present: {
    if (!gOwner || gOwner != owner || gStream != Stream::desktop || !sourceOrPixels) {
      status = kIOReturnNotPermitted;
      break;
    }
    const auto head = gScanout.head();
    if (!head.generation || head.generation != r->generation) {
      r->result = Result::stale;
      break;
    }
    gLive.producer = static_cast<const Pixels *>(sourceOrPixels);
    r->slot = head.frontSlot ^ 1;
    r->result = gScanout.present(r->generation, r->slot);
    gLive.producer = nullptr;
    break;
  }
  case Action::disconnect:
    if (gOwner && gOwner != owner) {
      status = kIOReturnNotPermitted;
      break;
    }
    r->result = gScanout.disconnect(r->generation);
    break;
  default:
    status = kIOReturnBadArgument;
    break;
  }
  if (!gScanout.ownsLease()) {
    release = gOwner;
    gOwner = nullptr;
    gLive.source = {};
  }
  const bool changed = (r->action == Action::connect && r->result == Result::ok) ||
                       (r->action == Action::disconnect && (r->result == Result::ok || r->result == Result::held));
  IOLockUnlock(gLock);
  if (changed && gHeadWatchLock) {
    IOSimpleLockLock(gHeadWatchLock);
    if (gHeadWatch) gHeadWatch->interruptOccurred(nullptr, nullptr, 0);
    IOSimpleLockUnlock(gHeadWatchLock);
  }
  OSSafeReleaseNULL(release);
  return status;
}

bool dpScanoutIntfWords(uint64_t generation, pianodp::IntfWords &out)
{
  if (!gLock || !IOLockTryLock(gLock)) return false;
  const bool ok = gScanout.intfWords(generation, out);
  IOLockUnlock(gLock);
  return ok;
}

bool dpScanoutHoldsPipe(unsigned pipe)
{
  return (gHeldPipes >> pipe) & 1u;
}

bool dpScanoutBlocksDirect() { return gHeldPipes != 0; }
bool dpOwnsDisplayResources() { return gLive.bandwidth.pending; }
uint64_t dpPanelMdpTarget(uint64_t panelHz) { return gLive.mdpLease.target(panelHz); }
void dpPanelMdpApplied(uint64_t panelHz)
{
  if (dpOwnsDisplayResources()) gLive.mdpLease.panelHz = panelHz;
}
bool dpUpdatePanelVote(uint32_t address, uint32_t value) { return gLive.bandwidth.panelVote(address, value); }

}  // namespace pianodpu::dp
