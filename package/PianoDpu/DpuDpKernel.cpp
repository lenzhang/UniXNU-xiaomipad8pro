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

namespace pianodpu::dp {

namespace {

using namespace pianodpd;
using pianoirq::dsb;
using pianoirq::rd32;
using pianoirq::wr32;

IOLock *gLock;
// DP request lock -> resources. The panel's flips and mode switches take only the second.
IOLock *gResources;
IOSimpleLock *gHeadWatchLock;
IOInterruptEventSource *gHeadWatch;
OSObject *gOwner;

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

  bool raise(uint32_t averageKBps, uint32_t peakKBps)
  {
    if (!discover() || !read(saved)) return false;
    peak = modes::mm0Field(peakKBps, unit, width, 1);
    added = modes::mm0Field(averageKBps, unit, width, 2);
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
  uintptr_t disp = 0, gcc = 0;
  MdpLease mdpLease;
  Bandwidth bandwidth;

  bool map()
  {
    if (!gcc) {
      const auto base = dp::map(kGcc + (kGccDispAhb & ~4095u), 4096);
      if (base) gcc = base + (kGccDispAhb & 4095u);
    }
    if (!disp) disp = dp::map(kDispCc, 0xa000);
    return gcc && disp;
  }

  bool dispBusOn() const
  {
    const uint32_t ahb = gcc ? rd32(gcc) : UINT32_MAX;
    return branchOn(ahb) || branchHwGated(ahb);
  }

  uint32_t clocks(uint64_t reg) const
  {
    if (reg == kGcc + kGccDispAhb) return gcc ? rd32(gcc) : UINT32_MAX;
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

  // The clock and the bandwidth of a second output on top of the panel's. After a failure release() takes back what went through.
  bool acquire(const external::Timing &t)
  {
    if (!map()) return false;
    const DisplayResources hold;
    const uint32_t minimum = minimumMdpHz(t);
    const auto rate = coreClock().mdpHz;
    const bool raiseClock = rate < minimum;
    // The average with the catalog's 20 percent over the lines, the peak of the reference's KMS votes.
    const uint32_t average = uint32_t(uint64_t(t.pixelKhz) * t.width / t.htotal() * 4 * 120 / 100);
    if (!rate || (raiseClock && !dpMmcxAtNomL1()) || !bandwidth.raise(average, modes::kKmsPeakKBps)) return false;
    mdpLease = {rate, minimum};
    return !raiseClock || stepCore(minimum).ok;
  }

  bool release()
  {
    const DisplayResources hold;
    const bool clockRestored = !mdpLease.panelHz || coreClock().mdpHz == mdpLease.panelHz ||
                               (gate().readable && stepCore(mdpLease.panelHz).ok);
    const bool restored = clockRestored && bandwidth.restore();
    if (restored) mdpLease = {};
    return restored;
  }
};

Live gLive;

struct Output {
  bool ready() { return externalReady(); }
  bool acquire(const external::Timing &t) { return gLive.acquire(t); }
  bool start(uint64_t generation, const external::Timing &t) { return externalStart(generation, t); }
  void stop()
  {
    if (!externalStop()) IOLog("PianoDpu: DP output: the timing engine did not stop at a frame's end\n");
  }
  uint32_t frames() { return externalFrames(); }
  bool release() { return gLive.release(); }
} gOutput;

Session<Output> gSession{gOutput};

}  // namespace

bool startDpScanout(bool fixedPanel)
{
  if (streamProfile(pianoirq::bootArg) == Stream::off || !fixedPanel) return false;
  gResources = IOLockAlloc();
  gHeadWatchLock = IOSimpleLockAlloc();
  if (gResources && gHeadWatchLock) gLock = IOLockAlloc();
  return gLock != nullptr;
}

DisplayResources::DisplayResources()
{
  if (gResources) IOLockLock(gResources);
}
DisplayResources::~DisplayResources()
{
  if (gResources) IOLockUnlock(gResources);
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

IOReturn dpScanoutRequest(void *request, const void *connection, const void *borrowed, OSObject *owner)
{
  if (!gLock) return kIOReturnUnsupported;
  auto *r = static_cast<Request *>(request);
  if (!r || !valid(*r)) return kIOReturnBadArgument;
  // The display work loop polls the head and must not block on a
  // teardown. The port worker retries a contended mutation.
  if (!IOLockTryLock(gLock)) return kIOReturnBusy;
  OSObject *release = nullptr;
  IOReturn status = kIOReturnSuccess;
  r->head = {};
  r->modes = {};
  r->result = Result::offline;
  switch (r->action) {
  case Action::query:
    r->head = gSession.head();
    if (r->head.generation) r->modes = gSession.headModes(static_cast<HeadMode *>(const_cast<void *>(connection)));
    r->result = r->head.generation ? Result::ok : Result::offline;
    break;
  case Action::connect: {
    const auto *source = static_cast<const Source *>(borrowed);
    if (!connection || !source || !source->current || !source->configure || !source->video ||
        !source->idle || !source->unconfigure || !owner) {
      status = kIOReturnBadArgument;
      break;
    }
    if (gSession.owned()) {
      r->result = Result::busy;
      break;
    }
    owner->retain();
    gOwner = owner;
    r->result = gSession.connect(r->generation, *static_cast<const Connection *>(connection), *source);
    if (r->result == Result::ok) r->head = gSession.head();
    break;
  }
  case Action::disconnect:
    if (gOwner && gOwner != owner) {
      status = kIOReturnNotPermitted;
      break;
    }
    r->result = gSession.disconnect(r->generation);
    break;
  case Action::withdraw:
    gSession.withdraw();
    r->result = gSession.owned() ? Result::busy : Result::ok;
    break;
  default:
    status = kIOReturnBadArgument;
    break;
  }
  if (!gSession.owned()) {
    release = gOwner;
    gOwner = nullptr;
  }
  const bool changed = (r->action == Action::connect && r->result == Result::ok) ||
                       (r->action == Action::disconnect && (r->result == Result::ok || r->result == Result::held)) ||
                       (r->action == Action::withdraw && r->result == Result::ok);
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
  const bool ok = gSession.online(generation);
  if (ok) externalIntfWords(out);
  IOLockUnlock(gLock);
  return ok;
}

bool dpOwnsDisplayResources() { return gLive.bandwidth.pending; }
uint64_t dpPanelMdpTarget(uint64_t panelHz) { return gLive.mdpLease.target(panelHz); }
void dpPanelMdpApplied(uint64_t panelHz)
{
  if (dpOwnsDisplayResources()) gLive.mdpLease.panelHz = panelHz;
}
bool dpUpdatePanelVote(uint32_t address, uint32_t value) { return gLive.bandwidth.panelVote(address, value); }

}  // namespace pianodpu::dp
