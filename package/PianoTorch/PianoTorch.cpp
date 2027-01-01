// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro, 751a0a12a6169c1af1d1d9f3e2b7ae2a8bd004cb
// SPDX-License-Identifier: BSD-2-Clause-Patent
// Upstream portions above, local portions below. See UPSTREAM.
// SPDX-License-Identifier: GPL-2.0-or-later
// PianoTorch serves the rear PM8550 pair (FlashHw.h). Control is available at boot, the lamp starts off.
// piano-torch=1 surveys only, 0 declines. Requests, including time limits, come through PianoTorchClient.h.
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMessage.h>
#include "CallerPrivilege.h"
#include "LogLine.h"
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/task.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <PianoPowerContract.h>
#include <PianoRpmhVote.h>
#include "TorchSpmi.h"
#include "../PianoKeyboard/CmdDb.h"
#include "PianoTorchClient.h"

using namespace pianotorch;
using pianopower::Window;

extern "C" {
// Post-mortem breadcrumb (also in the console log): the last stage reached, negative when it failed there.
volatile int32_t piano_torch_stage = 0;
}

namespace {

struct Args {
  uint32_t level;
};
Args gArgs;

uint32_t bootArg(const char *name, uint32_t fallback)
{
  uint32_t v = fallback;
  if (!PE_parse_boot_argn(name, &v, sizeof v)) v = fallback;
  return v;
}

void readArgs()
{
  gArgs.level = bootArg("piano-torch", kDefaultLevel);
  if (gArgs.level > 2) gArgs.level = 2;
}

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  erhai_log::vlogf("PianoTorch: ", fmt, ap);
  va_end(ap);
}

void stage(int32_t value, const char *what)
{
  piano_torch_stage = value;
  note("%s %d: %s", value < 0 ? "FAILED at stage" : "stage", value < 0 ? -value : value, what);
}

uint64_t nowMs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000000;
}

inline uint32_t rd32(uintptr_t a)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}
inline void wr32(uintptr_t a, uint32_t v) { __asm__ volatile("str %w0, [%1]" ::"r"(v), "r"(a) : "memory"); }

// ------------------------------------------------------------------------------------------------------------ SPMI windows
struct Region {
  IOMemoryMap *map;
  uintptr_t va;
};
Region gCore, gCnfg, gObsv, gChnl;

bool mapRegion(Region &r, uint64_t pa, uint64_t bytes)
{
  if (r.va) return true;
  const uint64_t base = pa & ~0xfffull, length = ((pa + bytes + 0xfff) & ~0xfffull) - base;
  IODeviceMemory *m = IODeviceMemory::withRange(base, length);
  r.map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  if (r.map && r.map->getVirtualAddress()) {
    r.va = uintptr_t(r.map->getVirtualAddress()) + uintptr_t(pa - base);
    return true;
  }
  if (r.map) r.map->release();
  r = {};
  return r.va != 0;
}
void unmapRegion(Region &r)
{
  if (r.map) r.map->release();
  r = {};
}

uintptr_t windowBase(Window w) { return w == Window::core ? gCore.va : w == Window::cnfg ? gCnfg.va : gObsv.va; }
uint32_t ioRd(void *, Window w, uint32_t offset) { return rd32(windowBase(w) + offset); }
// The observer channel's command word (a read request). No PMIC register is written through it.
void ioWr(void *, Window w, uint32_t offset, uint32_t value) { wr32(windowBase(w) + offset, value); }
void ioDelay(void *, unsigned us) { IODelay(us); }
const pianopower::Io gIo = {nullptr, ioRd, ioWr, ioDelay};

// The flash APID's owner channel (level 2): the one page mapped, the only PMIC write path of this driver.
uint32_t chRd(void *, uint32_t offset) { return rd32(gChnl.va + offset); }
void chWr(void *, uint32_t offset, uint32_t value) { wr32(gChnl.va + offset, value); }
const ChnlIo gChnlIo = {nullptr, chRd, chWr, ioDelay};

// The lamp's supply: BOB1's set point through the kernel's RPMh transport (FlashHw.h says why). The mode and the enable are others'.
// Asleep the kernel withdraws every vote itself.
uint32_t gBob1;   // its address from cmd-db; 0: not found, no vote
bool findBob1()
{
  constexpr uint64_t kCmdDb = 0x81c60000;
  constexpr uint32_t kCmdDbBytes = 0x20000;
  Region db = {};
  uint8_t *copy = static_cast<uint8_t *>(IOMallocData(kCmdDbBytes));
  int rc = -1;
  if (copy && mapRegion(db, kCmdDb, kCmdDbBytes)) {
    for (uint32_t i = 0; i < kCmdDbBytes; i += 4) {
      const uint32_t w = rd32(db.va + i);
      memcpy(copy + i, &w, 4);
    }
    rc = pianokeyboard::cmdDbFind(copy, kCmdDbBytes, "bobb1", &gBob1);
  }
  unmapRegion(db);
  if (copy) IOFreeData(copy, kCmdDbBytes);
  if (rc) gBob1 = 0;
  note("supply: BOB1 %s (%d) %#x", rc ? "NOT FOUND in cmd-db: a cool lamp may stay dark on a full battery" : "in cmd-db", rc, gBob1);
  return gBob1 != 0;
}
bool setSupply(void *, bool lit)
{
  const unsigned mv = lit ? kBob1LitMv : kBob1RestMv;
  const piano_rpmh_cmd cmd = {gBob1, mv, 1};
  const int rc = pianoRpmhVote(&cmd, 1);
  note("supply: BOB1 at least %u mV: %s (%d)", mv, pianoRpmhResult(rc), rc);
  if (lit && !rc) IOSleep(5);   // no on was measured sooner after the vote than this
  return rc == 0;
}

SpmiPort gPort;
pianopower::Arbiter gArbiter;
pianopower::Apid gApid;
Survey gSurvey, gWhileOn;

// ------------------------------------------------------------------------------------------------------ the control state
struct Request {
  bool pending;
  unsigned ma, seconds;
  char source[48];
  task_t console;   // retained for a console ON only
};
IOLock *gLock;
Request gReq;
task_t gOwner;   // the active console request, independent of a pending replacement

void releaseTask(task_t &task)
{
  if (task) task_deallocate(task);
  task = nullptr;
}

Torch gTorch;          // under gLock
bool gReady;           // level 2 control is up (under gLock)
bool gPowerJoined;
bool gWorker, gStopping;
unsigned gPublishedMa;  // under gLock
char gState[128] = "starting";

// The temperatures other drivers publish, looked up every 10 s until found (they never unload).
IOService *gThermal, *gBattery;
uint64_t gNextLookupMs;

IOService *lookup(const char *name, const char *use)
{
  OSDictionary *matching = IOService::serviceMatching(name);
  IOService *s = matching ? IOService::copyMatchingService(matching) : nullptr;
  OSSafeReleaseNULL(matching);
  if (s) note("found %s (%s)", name, use);
  return s;
}

Temperatures readTemperatures(uint64_t now)
{
  if ((!gThermal || !gBattery) && now >= gNextLookupMs) {
    gNextLookupMs = now + 10000;
    if (!gThermal) gThermal = lookup("PianoThermal", "the flash thermistor, logged only");
    if (!gBattery) gBattery = lookup("AppleSmartBattery", "the battery temperature, logged only");
  }
  Temperatures t;
  if (gThermal) {
    // B6's PMIC ADC publishes the flash thermistor. Retained: PianoThermal replaces the dictionary each update.
    OSObject *o = gThermal->copyProperty("BoardTemperaturesDeciC");
    if (OSDictionary *d = OSDynamicCast(OSDictionary, o)) {
      if (OSNumber *n = OSDynamicCast(OSNumber, d->getObject("flash"))) {
        t.flashDeci = int32_t(n->unsigned32BitValue());
        t.flashValid = true;
      }
    }
    OSSafeReleaseNULL(o);
  }
  if (gBattery) {
    OSObject *o = gBattery->copyProperty("Temperature");
    if (OSNumber *n = OSDynamicCast(OSNumber, o)) {
      t.batteryCenti = int32_t(n->unsigned32BitValue());
      t.batteryValid = true;
    }
    OSSafeReleaseNULL(o);
  }
  return t;
}

void temperatureText(const Temperatures &t, char *flash, char *battery, unsigned size)
{
  if (t.flashValid) snprintf(flash, size, "%d.%dC", t.flashDeci / 10, t.flashDeci % 10);
  else strlcpy(flash, "none", size);
  if (t.batteryValid) snprintf(battery, size, "%d.%02dC", t.batteryCenti / 100, t.batteryCenti % 100);
  else strlcpy(battery, "none", size);
}

// ------------------------------------------------------------------------------------------------------------ the report
void reportSurvey(const Survey &s)
{
  note("flash: revision %#04x type %#04x subtype %#04x: %s%s", s.revision, s.type, s.subtype,
       !s.flash ? "NOT a flash LED module (type 0x18 expected); nothing more read" : subtypeName(s.subtype),
       s.flash && !s.fourChannel ? " (not decoded: this driver knows the four-channel layout only)" : "");
  if (!s.flash) return;
  for (unsigned row = 0; row < 256; row += 16) {
    char line[64];   // "raw xx:" and 16 bytes of " xx"
    const int prefix = snprintf(line, sizeof line, "raw %02x:", row);
    if (prefix < 0) continue;
    size_t at = size_t(prefix);
    for (unsigned i = row; i < row + 16; ++i) {
      const int wrote = s.valid[i] ? snprintf(line + at, sizeof line - at, " %02x", s.reg[i])
                                  : snprintf(line + at, sizeof line - at, " --");
      if (wrote > 0) at += size_t(wrote);
    }
    note("%s", line);
  }
  if (!s.fourChannel) return;
  const uint8_t clamp = s.reg[kRegTorchClamp] & kClampMask;
  note("flash: module %s (%02x), channels on %02x, 5 mA steps %02x, torch clamp %u (%u mA a channel), otst thresholds %u/%u",
       s.moduleEn() ? "ENABLED" : "off", s.reg[kRegModuleEn], s.chanEn(), s.reg[kRegIres] & 0x0f, clamp, (clamp + 1u) * 5u,
       s.reg[kRegThermThrsh1] & kThrshMask, s.reg[kRegThermThrsh2] & kThrshMask);
  for (unsigned ch = 0; ch < kChannels4ch; ++ch) {
    const ChannelView v = s.channel(ch);
    const unsigned ua = v.ua();
    note("flash ch%u%s: itarget %u (%u.%u mA in %s steps) strobe %02x (%s) timer %02x (%s)%s", ch,
         (kPianoChannelMask & (1u << ch)) ? " (piano's lamp)" : " (not wired on piano)", v.itarget, ua / 1000, ua % 1000 / 100,
         v.torchSteps ? "5 mA" : "12.5 mA", v.strobe, strobeName(v.strobe), v.timer,
         (v.timer & kTimerEnable) ? "safety timer on" : "safety timer off", v.on ? ", ON" : "");
  }
  const Faults f = s.faults();
  note("flash status1 %02x status2 %02x status3 %02x rt %02x: %s%s%s%s%s%s%s", s.reg[kRegStatus1], s.reg[kRegStatus2],
       s.reg[kRegStatus3], s.reg[kRegIntRtSts], f.any() ? "" : "no fault on piano's channels", f.shortCircuit ? "SHORT " : "",
       f.open ? "OPEN " : "", f.timeout ? "TIMER-EXPIRED " : "", f.thermal ? "OVER-TEMPERATURE " : "",
       f.current ? "CURRENT-LIMIT " : "", f.voltage ? "LOW-SUPPLY" : "");
}

void summary(const Survey &s, const char *refusal, char *out, unsigned size)
{
  if (!s.flash) {
    snprintf(out, size, "no flash module at 0x1ee (APID %d, type %02x)", gApid.apid, s.type);
    return;
  }
  snprintf(out, size, "%s rev %02x %s; APID %d owner EE %u; ch0/ch1 itarget %u/%u ires %02x clamp %u; status %02x %02x %02x; %s",
           s.fourChannel ? "4ch" : "other", s.revision, s.lit() ? "LIT" : s.moduleEn() ? "module-on" : "off", gApid.apid, gApid.owner,
           s.reg[kRegItarget0] & kItargetMask, s.reg[kRegItarget0 + 1] & kItargetMask, s.reg[kRegIres] & 0x0f,
           s.reg[kRegTorchClamp] & kClampMask, s.reg[kRegStatus1], s.reg[kRegStatus2], s.reg[kRegStatus3],
           refusal ? "not writable" : "writable");
}

void logOutcome(const char *what, const Torch::Outcome &o, unsigned askedMa)
{
  const StepResult &r = o.steps;
  if (o.reason != Reason::none && o.reason != Reason::user && r.ok && !r.writes && !o.cleanedUp) {
    note("refused (%s): %s; nothing written%s", what, reasonName(o.reason), o.lit ? ", the torch stays as it was" : "");
    return;
  }
  if (o.lit) {
    note("on: %u mA (2 x %u mA, itarget %u, clamp %u) for %s; %u writes, %u read back; status %02x %02x %02x rt %02x, enables %02x %02x",
         o.ma, o.ma / 2, itargetForMa(o.ma), clampForMa(kHardMaxMa), what, r.writes, r.readbacks, o.live.status1,
         o.live.status2, o.live.status3, o.live.rt, o.live.moduleEn, o.live.chanEn);
    if (askedMa && askedMa != o.ma) note("on: %u mA asked, %u mA set (the limit is %u mA, 5 mA steps a channel)", askedMa, o.ma, kHardMaxMa);
    return;
  }
  note("off (%s): %s; %u writes, %u read back%s", what, reasonName(o.reason), r.writes, r.readbacks, r.ok ? "" : "; A STEP FAILED");
  if (!r.ok && r.why)
    note("failed step: register %#04x wanted %02x read %02x: %s (refused %u)", r.failedReg, r.failedWant, r.failedGot, r.why, r.refused);
  if (o.cleanedUp) {
    const StepResult &off = o.cleanup;
    note("explicit off after failed activation: %u writes, %u read back%s", off.writes, off.readbacks,
         off.ok ? "" : "; OFF UNCONFIRMED");
    if (!off.ok)
      note("failed off step: register %#04x wanted %02x read %02x: %s", off.failedReg, off.failedWant, off.failedGot, off.why);
  }
}

void publishState(IOService *self, bool reportState = false)
{
  IOLockLock(gLock);
  self->setProperty(kPropertyState, gState);
  self->setProperty(kPropertyLit, gTorch.lit());
  self->setProperty(kPropertyMa, gTorch.ma(), 32);
  const bool changed = gTorch.ma() != gPublishedMa;
  gPublishedMa = gTorch.ma();
  IOLockUnlock(gLock);
  if (changed) self->messageClients(kIOMessageServicePropertyChange, const_cast<char *>(kPropertyMa));
  else if (reportState) self->messageClients(kIOMessageServicePropertyChange, const_cast<char *>(kPropertyState));
}

void queueLocked(unsigned ma, unsigned seconds, const char *source, task_t console = nullptr)
{
  releaseTask(gReq.console);
  if (console && ma) {
    task_reference(console);
    gReq.console = console;
  }
  gReq.pending = true;
  gReq.ma = ma;
  gReq.seconds = seconds;
  snprintf(gReq.source, sizeof gReq.source, "%.*s", int(sizeof gReq.source - 1), source ? source : "?");
  IOLockWakeup(gLock, &gReq, false);
}

}  // namespace

// ------------------------------------------------------------------------------------------------------------ the service
class PianoTorch : public IOService {
  OSDeclareDefaultStructors(PianoTorch)
  bool ownsLock_ = false;
  void run();
  const char *surveyHardware();
  void serve();
  void offNow(Reason why, const char *what);
  static void thread(void *self, wait_result_t);

 public:
  using IOService::callPlatformFunction;
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  void free() override;
  IOReturn setProperties(OSObject *properties) override;
  IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4) override;
  IOReturn setPowerState(unsigned long state, IOService *device) override;
  void systemWillShutdown(IOOptionBits specifier) override;
};

OSDefineMetaClassAndStructors(PianoTorch, IOService)

IOService *PianoTorch::probe(IOService *provider, SInt32 *score)
{
  readArgs();
  if (!gArgs.level || !OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
  return IOService::probe(provider, score);
}

bool PianoTorch::start(IOService *provider)
{
  if (gLock || !IOService::start(provider)) return false;
  note("start: piano-torch=%u (PM8550 SID %u flash %#x, PPID %#x)", gArgs.level, kSid, kBase, kPpid);
  if (gArgs.level == 1) note("level 1: loads only, nothing written (the SPMI observer's read command is the only store)");
  setProperty("piano-torch", gArgs.level, 32);
  gLock = IOLockAlloc();
  if (!gLock) {
    stage(-1, "no lock; nothing done");
    return false;
  }
  ownsLock_ = true;
  gStopping = false;
  gTorch = {};
  gReq = {};
  gPublishedMa = 0;
  gPort = {};
  gNextLookupMs = 0;
  strlcpy(gState, "starting", sizeof gState);
  if (gArgs.level == 2) {
    gPowerJoined = pianopower::join(this) == kIOReturnSuccess;
    if (!gPowerJoined) PMstop();
  }
  thread_t t = nullptr;
  gWorker = true;
  retain();
  if (kernel_thread_start(&PianoTorch::thread, this, &t) != KERN_SUCCESS) {
    release();
    gWorker = false;
    if (gPowerJoined) {
      PMstop();
      gPowerJoined = false;
    }
    stage(-1, "no thread; nothing done");
    return false;
  }
  thread_deallocate(t);
  registerService();                               // tooling/native/piano-torch and other drivers find it by class
  return true;
}

void PianoTorch::thread(void *self, wait_result_t)
{
  thread_set_thread_name(current_thread(), "piano-torch");
  auto *driver = static_cast<PianoTorch *>(self);
  driver->run();
  IOLockLock(gLock);
  gReady = false;
  unmapRegion(gChnl);
  unmapRegion(gObsv);
  unmapRegion(gCnfg);
  unmapRegion(gCore);
  OSSafeReleaseNULL(gBattery);
  OSSafeReleaseNULL(gThermal);
  gWorker = false;
  IOLockWakeup(gLock, &gWorker, false);
  IOLockUnlock(gLock);
  driver->release();
  thread_terminate(current_thread());
}

// Null once the module's registers are read, else why they cannot be.
const char *PianoTorch::surveyHardware()
{
  stage(1, "SPMI: the arbiter and the flash module's APID (read only)");
  using namespace pianopower;
  if (!mapRegion(gCore, kSpmiCore, kSpmiCoreBytes) || !mapRegion(gCnfg, kSpmiCnfg, kSpmiCnfgBytes) ||
      !mapRegion(gObsv, kSpmiObsv, kSpmiObsvBytes)) {
    stage(-1, "the SPMI arbiter windows do not map");
    return "the SPMI arbiter windows do not map";
  }
  gArbiter = spmiArbiter(gIo);
  if (!gArbiter.v7) {
    note("spmi: arbiter version %#x, %u APIDs: not the v7 layout", gArbiter.version, gArbiter.count);
    stage(-1, "not the SPMI arbiter v7; nothing read");
    return "not the SPMI arbiter v7 this driver knows";
  }
  gApid = spmiFindApid(gIo, gArbiter, kPpid);
  note("spmi: arbiter %#x, %u APIDs; flash PPID %#x: APID %d, owner EE %u%s", gArbiter.version, gArbiter.count, kPpid, gApid.apid,
       gApid.owner, gApid.apid < 0 ? " (NOT in the map)" : gApid.owner == 0 ? " (this processor: writes possible)" : " (another EE: our writes would be refused)");
  if (gApid.apid < 0) {
    stage(-1, "the flash module is not in the APID map");
    return "the flash module is not in the SPMI arbiter's APID map";
  }
  gPort.io = &gIo;
  gPort.apid = gApid.apid;

  stage(2, "the flash module's registers over the observer channel (read only)");
  gSurvey = survey(portBus(gPort));
  return nullptr;
}

// This kext's one SPMI lock, on the shared words with its tag (PianoSpmi.h declares it: under -fapple-kext the header's `inline`
// variable was a private copy in every translation unit, so the kext's counts would have been split between them).
constinit PianoSpmiLock piano_spmi_kext_lock = piano_spmi_kext_lock_init();

void PianoTorch::run()
{
  IOLockLock(gLock);
  while (!gStopping && !gTorch.operational()) IOLockSleep(gLock, &gReq, THREAD_UNINT);
  const bool stopping = gStopping;
  const char *missing = stopping ? nullptr : surveyHardware();
  if (missing) snprintf(gState, sizeof gState, "unavailable: %s", missing);
  IOLockUnlock(gLock);
  if (missing) publishState(this);
  if (stopping || missing) return;
  reportSurvey(gSurvey);
  const char *refusal = writeRefusal(gSurvey, gApid.apid, gApid.owner);
  if (!refusal && gArgs.level >= 2 && !gPowerJoined) refusal = "could not register for synchronous power-off";
  char line[200];
  summary(gSurvey, refusal, line, sizeof line);
  setProperty(kPropertySurvey, line);
  note("summary: %s", line);
  {   // the SPMI lock every kext shares (PianoSpmi.h): this kext's transactions and waits, and every kext's
    char lockLine[360];
    pianospmi::format(lockLine, sizeof lockLine);
    note("%s", lockLine);
  }

  if (gArgs.level < 2) {
    stage(3, "done");
    note("done: %u observer reads (%u failed), 0 PMIC writes", gPort.reads, gPort.readFailures);
    IOLockLock(gLock);
    snprintf(gState, sizeof gState, "unavailable: read-only survey (piano-torch=1)");
    IOLockUnlock(gLock);
    publishState(this);
    return;
  }

  stage(3, "level 2: torch control (writes to the flash module only, each read back)");
  if (refusal || !mapRegion(gChnl, kSpmiChnls + uint64_t(kChnlStride) * uint32_t(gApid.apid), 0x20)) {
    note("level 2 refused: %s; the survey above is all this boot does", refusal ? refusal : "the APID's write channel does not map");
    IOLockLock(gLock);
    snprintf(gState, sizeof gState, "unavailable: %s", refusal ? refusal : "no write channel");
    IOLockUnlock(gLock);
    publishState(this);
    stage(-3, "no control");
    return;
  }
  gPort.chnl = &gChnlIo;
  const bool bob1 = findBob1();
  IOLockLock(gLock);
  if (gStopping) {
    IOLockUnlock(gLock);
    return;
  }
  Bus bus = portBus(gPort);
  if (bob1) bus.supply = setSupply;
  gTorch.configure(bus);
  gReady = true;
  const Torch::Outcome o = gTorch.checkBootState(nowMs(), gSurvey);
  gTorch.describe(nowMs(), gState, sizeof gState);
  IOLockUnlock(gLock);
  note("control: channels 1+2, up to %u mA total, PPID %#x", kHardMaxMa, kPpid);
  if (o.reason == Reason::bootFoundOn) logOutcome("it was lit when the driver started", o, 0);
  publishState(this, true);
  serve();
}

// Requests wake the worker. Only a lit or unconfirmed lamp needs the one-second guard.
void PianoTorch::serve()
{
  uint64_t lastLogMs = 0;
  uint8_t lastStatus[4] = {0, 0, 0, 0};
  bool look = false;   // an on whose registers have not been read back whole yet
  for (;;) {
    IOLockLock(gLock);
    if (!gStopping && !gReq.pending) {
      const bool active = gTorch.operational() && (gTorch.lit() || gTorch.needsOff());
      if (active) {
        const uint64_t now = nowMs();
        const uint64_t due = gTorch.deadlineMs();
        const unsigned wait = gTorch.lit() && due < now + 1000 ? (due > now ? unsigned(due - now) : 1) : 1000;
        uint64_t deadline = 0;
        clock_interval_to_deadline(wait, kMillisecondScale, &deadline);
        IOLockSleepDeadline(gLock, &gReq, deadline, THREAD_UNINT);
      } else {
        IOLockSleep(gLock, &gReq, THREAD_UNINT);
      }
    }
    const bool stopping = gStopping;
    const bool work = gTorch.operational() && (gReq.pending || gTorch.lit() || gTorch.needsOff());
    IOLockUnlock(gLock);
    if (stopping) return;
    if (!work) continue;

    const Temperatures t = readTemperatures(nowMs());
    IOLockLock(gLock);
    const uint64_t now = nowMs();
    Request r = gReq;
    gReq = {};
    // The console can switch between setProperties and this wake, or with no request pending.
    // Recheck the originating task, never the worker. An accepted OFF always runs.
    if (r.console && callerPrivilege(r.console) != CallerPrivilege::Console) r.pending = false;
    Torch::Outcome o;
    bool acted = false, polled = false;
    char changes[200] = "";
    if (r.pending && gTorch.operational()) {
      o = gTorch.request(now, r.ma, r.seconds);
      releaseTask(gOwner);
      if (o.lit) {
        gOwner = r.console;
        r.console = nullptr;
      }
      acted = true;
      look = o.lit;
    } else if (gTorch.operational() && (gTorch.lit() || gTorch.needsOff())) {
      if (gOwner && callerPrivilege(gOwner) != CallerPrivilege::Console)
        o = gTorch.turnOff(now, Reason::consoleChanged);
      else
        o = gTorch.poll(now);
      polled = true;
      if (look && o.lit) {   // a dark lamp reads like a lit one in every register named here: the whole module may tell them apart
        gWhileOn = survey(portBus(gPort));
        formatChanges(gSurvey, gWhileOn, changes, sizeof changes);
      }
      look = false;
    }
    releaseTask(r.console);
    if (!gTorch.lit()) releaseTask(gOwner);
    gTorch.describe(now, gState, sizeof gState);
    char state[sizeof gState];
    strlcpy(state, gState, sizeof state);
    IOLockUnlock(gLock);

    if (changes[0]) note("registers while on, against the start (reg old>new): %s", changes);
    if (acted) {
      char what[96];
      snprintf(what, sizeof what, "%s, %u mA %u s", r.source, r.ma, r.seconds);
      logOutcome(what, o, r.ma);
      char flash[24], battery[24];
      temperatureText(t, flash, battery, sizeof flash);
      note("temperatures: flash %s, battery %s", flash, battery);
      lastLogMs = now;
      lastStatus[0] = o.live.status1;
      lastStatus[1] = o.live.status2;
      lastStatus[2] = o.live.status3;
      lastStatus[3] = o.live.rt;
    } else if (polled) {
      if (!o.lit) {
        logOutcome("guard", o, 0);
      } else if (now - lastLogMs >= 30000 || o.live.status1 != lastStatus[0] || o.live.status2 != lastStatus[1] ||
                 o.live.status3 != lastStatus[2] || o.live.rt != lastStatus[3]) {
        char flash[24], battery[24];
        temperatureText(t, flash, battery, sizeof flash);
        note("lit: %s; status %02x %02x %02x rt %02x enables %02x %02x; flash %s battery %s", state, o.live.status1,
             o.live.status2, o.live.status3, o.live.rt, o.live.moduleEn, o.live.chanEn, flash, battery);
        lastLogMs = now;
        lastStatus[0] = o.live.status1;
        lastStatus[1] = o.live.status2;
        lastStatus[2] = o.live.status3;
        lastStatus[3] = o.live.rt;
      }
    }
    publishState(this, !o.lit && (acted || (polled && o.steps.ok)));
  }
}

// Verify OFF synchronously before acknowledging the power transition.
void PianoTorch::offNow(Reason why, const char *what)
{
  if (!gLock) return;
  IOLockLock(gLock);
  gReq.pending = false;
  releaseTask(gReq.console);
  releaseTask(gOwner);
  const bool act = gReady && (gTorch.lit() || gTorch.needsOff());
  const Torch::Outcome o = gTorch.quiesce(nowMs(), why);
  if (act) gTorch.describe(nowMs(), gState, sizeof gState);
  IOLockUnlock(gLock);
  if (act) {
    if (why == Reason::sleep && !o.steps.ok)
      pianopower::cancelSystemSleep(kServiceClass, "torch OFF unconfirmed");
    logOutcome(what, o, 0);
    publishState(this);
  }
}

IOReturn PianoTorch::setPowerState(unsigned long state, IOService *)
{
  if (state == pianopower::kOff) offNow(Reason::sleep, "system sleep");
  else if (state == pianopower::kOn && gLock) {
    IOLockLock(gLock);
    gTorch.resume();
    IOLockWakeup(gLock, &gReq, false);
    IOLockUnlock(gLock);
  }
  return pianopower::kAckNow;
}

void PianoTorch::systemWillShutdown(IOOptionBits specifier)
{
  offNow(Reason::shutdown, "shutdown or restart");
  IOService::systemWillShutdown(specifier);
}

void PianoTorch::stop(IOService *provider)
{
  if (!ownsLock_) {
    IOService::stop(provider);
    return;
  }
  offNow(Reason::shutdown, "driver stop");
  IOLockLock(gLock);
  gStopping = true;
  IOLockWakeup(gLock, &gReq, false);
  while (gWorker) IOLockSleep(gLock, &gWorker, THREAD_UNINT);
  IOLockUnlock(gLock);
  if (gPowerJoined) {
    PMstop();
    gPowerJoined = false;
  }
  IOService::stop(provider);
}

void PianoTorch::free()
{
  if (ownsLock_) {
    IOLockFree(gLock);
    gLock = nullptr;
  }
  IOService::free();
}

// A request from root or the console user (IORegistryEntrySetCFProperties): "piano-torch-set" = mA (0 off) or a boolean, "piano-torch-seconds"
// optional. ON is queued for the thread, OFF completes synchronously; the result is in "piano-torch-state".
IOReturn PianoTorch::setProperties(OSObject *properties)
{
  OSDictionary *d = OSDynamicCast(OSDictionary, properties);
  if (!d) return kIOReturnBadArgument;
  OSObject *set = d->getObject(kPropertySet);
  if (!set) return kIOReturnUnsupported;
  if (gArgs.level < 2 || !gLock) return kIOReturnUnsupported;
  const auto privilege = callerPrivilege(current_task());
  if (privilege == CallerPrivilege::None) return kIOReturnNotPrivileged;
  unsigned ma;
  if (OSNumber *n = OSDynamicCast(OSNumber, set)) ma = boundedRequest(n->unsigned64BitValue(), kHardMaxMa);
  else if (OSBoolean *b = OSDynamicCast(OSBoolean, set)) ma = b->isTrue() ? kOnMa : 0;
  else return kIOReturnBadArgument;
  OSObject *duration = d->getObject(kPropertySeconds);
  OSNumber *seconds = OSDynamicCast(OSNumber, duration);
  if (duration && !seconds) return kIOReturnBadArgument;
  IOLockLock(gLock);
  const bool ready = gReady && gTorch.operational();
  if (ready && !ma) {
    // A second level change can replace an unconsumed request. Finish OFF before accepting another level.
    gReq.pending = false;
    releaseTask(gReq.console);
    releaseTask(gOwner);
    const uint64_t now = nowMs();
    const auto off = gTorch.request(now, 0, 0);
    gTorch.describe(now, gState, sizeof gState);
    if (!off.steps.ok) IOLockWakeup(gLock, &gReq, false);
    IOLockUnlock(gLock);
    logOutcome("setProperties", off, 0);
    publishState(this, true);
    return off.steps.ok ? kIOReturnSuccess : kIOReturnIOError;
  }
  if (ready)
    queueLocked(ma, seconds ? boundedRequest(seconds->unsigned64BitValue(), UINT32_MAX) : 0, "setProperties",
                privilege == CallerPrivilege::Console ? current_task() : nullptr);
  IOLockUnlock(gLock);
  return ready ? kIOReturnSuccess : kIOReturnNotReady;
}

IOReturn PianoTorch::callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4)
{
  const bool set = name && name->isEqualTo(kFunctionSet), toggle = name && name->isEqualTo(kFunctionToggle),
             status = name && name->isEqualTo(kFunctionStatus);
  if (!set && !toggle && !status) return IOService::callPlatformFunction(name, wait, p1, p2, p3, p4);
  if (!gLock) return kIOReturnNotReady;
  if (status) {
    char *out = static_cast<char *>(p1);
    const size_t size = size_t(uintptr_t(p2));
    if (!out || !size) return kIOReturnBadArgument;
    IOLockLock(gLock);
    strlcpy(out, gState, size);
    IOLockUnlock(gLock);
    return kIOReturnSuccess;
  }
  IOLockLock(gLock);
  const bool ready = gReady && gTorch.operational();
  if (ready) {
    if (set)
      queueLocked(boundedRequest(uintptr_t(p1), kHardMaxMa), boundedRequest(uintptr_t(p2), UINT32_MAX),
                  p3 ? static_cast<const char *>(p3) : "a driver");
    else {
      const bool lit = gReq.pending ? gReq.ma != 0 : gTorch.lit();
      queueLocked(lit ? 0 : kOnMa, 0, p1 ? static_cast<const char *>(p1) : "a driver");
    }
  }
  IOLockUnlock(gLock);
  return ready ? kIOReturnSuccess : kIOReturnNotReady;
}
