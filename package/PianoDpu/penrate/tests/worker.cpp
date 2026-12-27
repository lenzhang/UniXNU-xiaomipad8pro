// SPDX-License-Identifier: GPL-2.0-or-later
// No kernel, display services or registers. The real client, slice requests,
// timing and PCC transactions run against the timed host model.
#include "DpuSliceArgs.h"
#include "../NativeGopDisplay/GopModes.h"
#include "DpuPanel.h"
#include "DpuModeSwitch.h"
#include "tests/dpu_model.h"
#include <cassert>
using namespace pianodpu;
using namespace pianodpu::slices;
using task_t = void *;
using UInt32 = unsigned;
using IOReturn = int;
enum { kIOReturnSuccess, kIOReturnUnsupported, kIOReturnNotReady, kIOReturnOffline, kIOReturnBusy,
       kIOReturnAborted, kIOReturnNoResources, kIOReturnTimeout, kIOReturnNotPrivileged, kIOReturnNoMemory,
       kIOReturnError, kIOClientPrivilegeAdministrator, kIOClientPrivilegeConsoleUser, THREAD_UNINT, THREAD_TIMED_OUT,
       kMillisecondScale };
#define OSDeclareDefaultStructors(name)
#define OSDefineMetaClassAndStructors(name, base)
#define OSTypeAlloc(name) new name
class IOUserClient;
class OSDictionary {};
class IOService {
 public:
  virtual ~IOService() = default;
  virtual IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) { return kIOReturnUnsupported; }
};
class IOUserClient : public IOService {
  IOService *owner = nullptr;
 public:
  static IOReturn clientHasPrivilege(task_t, unsigned p) { return p == kIOClientPrivilegeConsoleUser ? 0 : 1; }
  bool initWithTask(task_t, void *, UInt32, OSDictionary *) { return true; }
  bool attach(IOService *p) { owner = p; return true; }
  void detach(IOService *) { owner = nullptr; }
  virtual bool start(IOService *) { return true; }
  virtual IOReturn clientClose() = 0;
  virtual void stop(IOService *p) { detach(p); }
  bool isInactive() { return !owner; }
  void terminate() { stop(owner); }
  void release() { delete this; }
};
struct IOLock { bool locked = false; } stateLock, timingLock;
IOLock *gLock = &stateLock;
void IOLockLock(IOLock *p) { assert(!p->locked); p->locked = true; }
void IOLockUnlock(IOLock *p) { assert(p->locked); p->locked = false; }
void IOLockWakeup(IOLock *p, void *, bool) { assert(p->locked); }
void clock_interval_to_deadline(unsigned, unsigned, uint64_t *d) { *d = 0; }
int IOLockSleepDeadline(IOLock *, void *, uint64_t, int) { std::abort(); }
model::Dpu gIo = model::modeSwitchFixture();
uint64_t nowUs() { return gIo.nowUs(); }
uint64_t nowMs() { return nowUs() / 1000; }
SliceArgs gA;
unsigned gHz = 120, gInitialWindowRetries, gSwitchFailures, gSwitches;
bool gAsleep, gEnginesStopped, gPanelUnsafe, gDisplayOff, gPccBroken, gNightShiftVerified, gBoe = true;
pcc::Replay gNightShiftReplay;
pcc::PanelColour gNightShiftLast;
IOReturn gModeFailure = kIOReturnSuccess;
struct { void value(unsigned) {} } gDarkIdle;
bool voteFails;
IOReturn voteScanoutDdr(unsigned) { assert(timingLock.locked); return voteFails ? kIOReturnError : kIOReturnSuccess; }
bool flipPresentationQuarantined() { return false; }
void flipQuarantinePresentation() { std::abort(); }
IOLock *flipTransactionLock() { return &timingLock; }
bool flipDirectBusy() { return false; }
bool flipClearCursor() { return true; }
void flipInvalidateCleanEpochs() {}
void flipSetFramePeriodUs(unsigned) { assert(timingLock.locked); }
void publish() {}
void reread(const char *) { assert(readPath(gIo).ok); }
void nightShiftUpdateLocked(bool, const char *) { gNightShiftVerified = pcc::captureColour(gIo, readPath(gIo), gNightShiftLast); }
void note(const char *, ...) {}
void darkIdleStep() {}
#include "transactions.inc"

PianoDpu service;
unsigned selected = 120;
extern "C" void boot()
{
  gA = readStartupArgs([](const char *, void *, size_t) { return false; }, [](const char *, char *, size_t) { return false; });
  gIdleRefusal = gA.idleRefusal();
  gS.idle.configure(gA.idle);
  gS.modeReady = true;
  nightShiftUpdateLocked(true, "startup");
  modes::ModeCall call{};
  unsigned verified;
  assert(!requestMode(selected, &verified, &call) && verified == selected && call.nativeReady && gS.idle.armed());
  assert(gNightShiftVerified);
  gIo.sleepMs(gA.idle.idleMs);
  idleStep();
  assert(gHz == gA.idle.idleHz);
}
extern "C" void choose(unsigned hz)
{
  unsigned index = 0;
  while (index != gopmodes::kMaxTimings && gopmodes::kTimings[index].hz != hz) ++index;
  assert(index != gopmodes::kMaxTimings);
  const auto result = gopmodes::switchMode<IOReturn>(
      index, selected, kIOReturnSuccess, kIOReturnAborted, kIOReturnOffline, kIOReturnNotReady,
      [](unsigned target, unsigned &verified) {
        modes::ModeCall call{.runtime = true, .previousHz = selected};
        return requestMode(target, &verified, &call);
      },
      [](unsigned committed) { selected = gopmodes::kTimings[committed].hz; },
      [](gopmodes::Presentation) { std::abort(); }, gS.nativeReady);
  assert(result == kIOReturnSuccess && selected == hz);
}
extern "C" unsigned scan()
{
  idleStep();
  assert(!stateLock.locked && !timingLock.locked && !gIo.glitches && !gIo.desync && !gIo.modeUnderruns());
  for (unsigned i : {1u, 2u}) {
    assert(gIo.intf[i].cur * gHz == modes::kPixelClockHz);
    assert((gIo.dsi[i-1].total >> 16) + 1 == gIo.vtotal(i));
  }
  return gHz;
}
extern "C" void lastPorch()
{
  gIo.advanceTo(gIo.intf[1].start + gIo.frameNs(1) - 1);
}
extern "C" void *connectPen(unsigned type)
{
  IOUserClient *c = nullptr;
  const auto stores = gIo.stores.size();
  service.newUserClient(nullptr, nullptr, type, nullptr, &c);
  assert(stores == gIo.stores.size());
  return c;
}
extern "C" void closePen(void *p)
{
  if (!p) return;
  auto *client = static_cast<IOUserClient *>(p);
  const auto stores = gIo.stores.size();
  client->clientClose();
  client->release();
  assert(stores == gIo.stores.size());
}
extern "C" void quiet() { gIo.sleepMs(gA.idle.idleMs + gA.idle.deepMs); }
extern "C" void power(bool on)
{
  gS.idle.display(on, nowMs());
  gS.idle.setDarkIdle(!on);
  if (!on) idleStep();
  gAsleep = gDisplayOff = !on;
}
bool extra(const char *name)
{
  if (!strcmp(name, "legacy")) {
    gS.policy.applied(60, nowMs());
    return legacy(nowMs()).hz == 120;
  }
  if (!strcmp(name, "content")) {
    gA.idle.bits = idle::kBitContent;
    gS.idle.configure(gA.idle);
    return scan() == 120 && !gS.idle.decide(nowMs()).nextMs;
  }
  if (!strcmp(name, "vote")) {
    voteFails = true;
    const auto stores = gIo.stores.size();
    const bool refused = scan() == 60 && gS.idleStats.retries == 1 && stores == gIo.stores.size();
    voteFails = false;
    quiet();
    return refused && scan() == 120;
  }
  assert(!strcmp(name, "boundary"));
  // Enter during the extended front porch. The first timing store must
  // follow the old frame's end. No shortened frame, even on bonded DSI.
  const auto end = gIo.ns + 1;
  const auto first = gIo.stores.size();
  if (!gS.wake || scan() != 120 || first == gIo.stores.size()) return false;
  const auto last = gIo.stores.size();
  std::printf("model: first store after %llu ns, transaction %u us, %zu stores, client callbacks 0 stores\n",
              (unsigned long long)(gIo.stores[first].ns - end + 1), gS.idleStats.lastUs, last - first);
  quiet();
  return gIo.stores[first].ns >= end && scan() == 120 && last == gIo.stores.size();
}
