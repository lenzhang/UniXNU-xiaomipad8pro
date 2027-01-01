// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// PianoWifi's waits for something late (the firmware partition, the firmware's service, a calibration, the supplicant) and the
// power-down between two passes, on a virtual clock. The driver's own functions run here: latewifi_sources.py takes their text out
// of PianoWifi.cpp. The pins, the rails' regulators, the link and the SMMU are a model; PianoWcnRails.h, WifiBringup.h's
// power-off, WifiCal.h, WifiUserControl.h, WifiWlfw.h, WifiIrq.h, WifiMsix.h and WifiMhi.h's event rings are the real ones. What
// the chip says goes through a model of the controller's MSI receiver and is seen only by a turn that walks the rings, so a wake
// that is lost or late shows in the time, and one nobody asked for in the count of wakes.
//   python3 latewifi_sources.py $T/latewifi.inc && c++ -std=c++20 -Wall -Wextra -Werror -I.. -I../../include -I$T latewifi_host.cpp
#include <algorithm>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <utility>
#include <vector>
#include "PianoWcnRails.h"
#include "WifiBringup.h"
#include "WifiCal.h"
#include "WifiChannels.h"
#include "WifiIrq.h"
#include "WifiMhi.h"
#include "WifiPbl.h"
#include "WifiProfile.h"
#include "WifiRestart.h"
#include "WifiScanRefresh.h"
#include "WifiTally.h"
#include "WifiWlfw.h"
#include "WifiWmi.h"

using namespace pianowifi;

// ------------------------------------------------------------------------------------------------------------- the clock
struct Asleep {};   // nothing is left that could wake the ladder
static uint64_t clockMs;
struct Event { uint64_t at; std::function<void()> run; };
static std::vector<Event> events;
static void at(uint64_t when, std::function<void()> run) { events.push_back({when, std::move(run)}); }
static bool step(uint64_t limit)   // to the next event at or before `limit`
{
  auto next = std::min_element(events.begin(), events.end(), [](const Event &a, const Event &b) { return a.at < b.at; });
  if (next == events.end() || next->at > limit) return false;
  const Event e = *next;
  events.erase(next);
  clockMs = std::max(clockMs, e.at);
  e.run();
  return true;
}
static void advance(uint64_t ms)
{
  const uint64_t end = clockMs + ms;
  while (step(end)) {}
  clockMs = std::max(clockMs, end);
}
static uint64_t nowMs() { return clockMs; }
static unsigned sleeps, wakes;   // the ladder's sleeps by the clock alone, and every time it was woken
static void IOSleep(unsigned ms)
{
  if (++sleeps > 5000000) throw Asleep{};
  ++wakes;
  advance(ms);
}
static void IODelay(unsigned us) { clockMs += us / 1000; }
namespace pianoirq {
struct Waiter {
  uint32_t gen = 0;
  uint32_t now() const { return gen; }
  void kick() { ++gen; }
  bool wait(uint32_t seen, uint32_t ms, bool = true)
  {
    if (gen == seen && ++wakes > 5000000) throw Asleep{};
    const uint64_t end = clockMs + ms;
    while (gen == seen && step(end)) {}
    if (gen != seen) return true;
    clockMs = std::max(clockMs, end);
    return false;
  }
  void wait(uint32_t seen)
  {
    wakes += gen == seen;
    while (gen == seen)
      if (!step(UINT64_MAX)) throw Asleep{};
  }
};
}  // namespace pianoirq

// ------------------------------------------------------------------------------------------------------------- the machine
static std::string transcript;
__attribute__((format(printf, 1, 2))) static void note(const char *f, ...)
{
  char line[600];
  va_list a;
  va_start(a, f);
  vsnprintf(line, sizeof line, f, a);
  va_end(a);
  transcript += line;
  transcript += '\n';
}
static unsigned notes(const char *what)
{
  unsigned n = 0;
  for (size_t i = transcript.find(what); i != std::string::npos; i = transcript.find(what, i + 1)) ++n;
  return n;
}
__attribute__((format(printf, 1, 2))) static void IOLog(const char *f, ...)
{
  char line[600];
  va_list a;
  va_start(a, f);
  vsnprintf(line, sizeof line, f, a);
  va_end(a);
  transcript += line;
}

struct Machine {
  uint32_t cfg[2] = {}, io[2] = {};   // WLAN_EN, PERST#
  bool stuck = false;                 // WLAN_EN does not follow the write
  bool linkUp = false, smmuBusy = false, btEnHigh = false;
  bool l2 = false;                    // the power-down leaves the link in L2.Idle: PORT_DEBUG1 keeps its link-up bit
  bool rail[PIANO_WCN_RAIL_COUNT] = {};
  unsigned powerUps = 0, railCuts = 0, cutsUnderPins = 0, windowsFreed = 0, freedLive = 0;
  unsigned quiesced = 0, quiescedLate = 0, pcieDowns = 0, pcieDownsLive = 0;
  bool firmware = true;
  bool pcieDownFailed = false;        // pcieDownNow reports PCIe0 not proven down
  int powerUpAnswer = 0;
} machine;
static bool wlanEnHigh() { return machine.io[0] & 3u; }
static unsigned pinOf(uint32_t off)
{
  return off / kTlmmStride == kPins[kPinWlanEn].gpio ? 0 : off / kTlmmStride == kPins[kPinPerst].gpio ? 1 : 2;
}
static uint32_t hwRead(void *, unsigned win, uint32_t off)
{
  // The controller answers in the L2 scenario only (pcieAccessible): the others look at the pads and the SMMU.
  if (machine.l2 && win == kWinGcc) return off == kGccPcie0Gdsc + kGdscCfgOff ? kGdscPowerUpComplete : off == kGccVote8 ? kVote8Bits : 0;
  const unsigned pin = pinOf(off);
  if (win != kWinTlmm || pin > 1) return 0;
  return off % kTlmmStride ? machine.io[pin] : machine.cfg[pin];
}
static void hwWrite(void *, unsigned win, uint32_t off, uint32_t value, const char *)
{
  const unsigned pin = pinOf(off);
  if (win != kWinTlmm || pin > 1) return;
  if (!(off % kTlmmStride)) machine.cfg[pin] = value;
  else if (pin || !machine.stuck || value) machine.io[pin] = value ? 3u : 0u;
  if (!wlanEnHigh()) machine.linkUp = machine.linkUp && machine.smmuBusy;   // a busy link outlives its pins in this model
}
static const Hw gHw = {nullptr, hwRead, hwWrite, [](void *, unsigned) {}, [](void *, unsigned ms) { IOSleep(ms); },
                       [](void *) { return nowMs(); }};
static int modelPowerUp(PowerState &, const Hw &, const Options &)
{
  ++machine.powerUps;
  machine.cfg[0] = machine.cfg[1] = 0x201;
  machine.io[0] = machine.io[1] = 3;
  if (machine.powerUpAnswer) {   // the real one ends in the safe state too
    PowerState p;
    safeOff(gHw, p, Options{});
    return machine.powerUpAnswer;
  }
  machine.linkUp = true;
  return 0;
}
#define powerUp modelPowerUp

static int vrm(void *, const char *name, const PianoWcnVrmCmd *c, unsigned n)
{
  for (unsigned i = 0; i < PIANO_WCN_RAIL_COUNT; ++i) {
    if (strcmp(piano_wcn_rail_table[i].cmd_db, name)) continue;
    for (unsigned k = 0; k < n; ++k)
      if (c[k].reg == PianoWcnVrmEnable) {
        if (!c[k].value && machine.rail[i]) {
          ++machine.railCuts;
          if (wlanEnHigh() || machine.btEnHigh || machine.linkUp) ++machine.cutsUnderPins;
        }
        machine.rail[i] = c[k].value != 0;
      }
  }
  return 0;
}
static int pmic(void *, uint16_t ppid, uint8_t *status, uint8_t *enable, uint8_t *mode, uint16_t *mv)
{
  const unsigned i = ppid - 1u;
  *status = 0;
  *enable = machine.rail[i] || !piano_wcn_rail_table[i].order ? 0x80 : 0;
  *mode = 7;
  *mv = piano_wcn_rail_table[i].min_mv;
  return 0;
}
static uint32_t railState, pmuOwner;
static const PianoWcnRailsOps railOps = {nullptr, vrm, pmic, nullptr, [](void *, uint32_t ms) { IOSleep(ms); }, [](void *) {},
                                         [](void *) {}, nullptr};
static PianoWcnRails railsOf(uint32_t tag)
{
  PianoWcnRails r = {};
  r.state = &railState;
  r.lock = &pmuOwner;
  r.tag = tag;
  r.ops = &railOps;
  for (unsigned i = 0; i < PIANO_WCN_RAIL_COUNT; ++i) r.ppid[i] = uint16_t(i + 1);
  return r;
}
static struct { PianoWcnRails rails; } gWcn;
static PianoWcnRails bluetooth;
static int wcnReleaseSafe(void *) { return wifiOffPins(gHw) && !machine.btEnHigh; }
static volatile uint32_t &piano_wcn_pmu_owner = pmuOwner;

// ------------------------------------------------------------------------------------- what PianoWifi.cpp has around the parts
class IOService {
 public:
  void setProperty(const char *, const char *) {}
  void setProperty(const char *, uint32_t, unsigned) {}
};
class PianoWifi : public IOService {
 public:
  bool restartWait(uint32_t pass, PowerState &power, const Options &opt);
};
static struct {
  bool regSet = false;
  uint32_t level = 8, restart = 1, sleepOff = 2, release = 0, blind = 0, fastRestart = 1, softoff = 0;
  uint32_t deadlineMs = 60000, qmiTimeoutMs = 10000, calTimeoutMs = kCalTimeoutMsDefault, restartCap = 6, clientWaitMs = 30000;
  bool sleepRelease = false, wcnSleepRelease = false, sleepScans = false;
} gArgs;
struct PassEnd {
  uint32_t pass = 0;
  int level = 0;
  bool failed = false, opened = false, fast = false, woke = false, scanUnconfirmed = false, fastJoinFailed = false,
       deafJoin = false, firmwareMissing = false;
};
static PassEnd gPass;
static struct Profile { uint8_t security = PianoWifiSecWpa2Psk; } gProfile;
static struct { bool profileSet = false; int step = 0; uint64_t deadline = 0; int error = 0; } gSta;
enum { kStaIdle = 700, kStaProfileWait = 1, kStaErrNoProfile = -99 };
static struct { uintptr_t va = 1; } gWin[16];
struct IOLock {};
static IOLock lockStorage;
static IOLock *gScanLock = &lockStorage, *gProfileLock = &lockStorage, *gPortLock = &lockStorage;
static void IOLockLock(IOLock *) {}
static void IOLockUnlock(IOLock *) {}
static WifiRestart gRestart;
static uint32_t gRestartRun, gRestarts, gRestartsWake, gRestartsCrash, gRestartsFail;
static uint64_t gRestartBegan;
static uint32_t gRejoinScanCause;
static const char *gRestartWhy = "";
static WifiScanRecovery gBgScanRecovery;
static WifiUserControl gUserControl;
static WifiJoinRequest gJoinRequest;
static WifiJoinRequest joinRequest() { return gJoinRequest; }
static uint32_t gStopRequested, gRadioStopped, gSoftParked, gPressureRelease, gSleeps, gWakes, gParkedFor, gRadioUsable;
static bool gChipDead, gLastNetValid, gFastNext, gProfileSet, gProfileFromMenu, gCtlRegistered = true;
static uint32_t gProfileGeneration, gCtlUnit, gCtlConnects;
static WifiDdrFloor gDdrFloor;
static bool gChipHeld;
static uint8_t window[1];
static uint8_t *gDmaBuffer;
static bool gIovaTable = true, gIovaFenced;
static int gIovaPlan;
static struct LinkModel { unsigned left = 0; bool scanStarted = false, scanTimedOut = false, deleted = false; } gLink;
static uintptr_t gSmmuVa;
static uint32_t smmuRead(uint32_t) { return 0; }
static void dsb() {}

// The controller's MSI receiver and its level line. The interrupt runs where the clock stands, and after a holder of its lock.
struct IOSimpleLock { bool held = false; };
using IOInterruptState = bool;
using IOReturn = int;
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnUnsupported = 0xe00002c7, kIOReturnNotReady = 0xe00002d8;
namespace pianopower {
unsigned cancelCalls;
const char *cancelWho = nullptr, *cancelWhy = nullptr;
inline IOReturn cancelSystemSleep(const char *who, const char *why)
{
  ++cancelCalls;
  cancelWho = who;
  cancelWhy = why;
  return kIOReturnSuccess;
}
}
extern "C" { volatile uint32_t sm8750_gcc_vote_owner = 0; }
static IOSimpleLock msiLock;
static struct { uint32_t lo, hi, enable, mask, status; } receiver;
static void msixDeliver();
static IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock *l) { return std::exchange(l->held, true); }
static void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *l, IOInterruptState) { l->held = false; msixDeliver(); }
static void IOSimpleLockLock(IOSimpleLock *l) { l->held = true; }
static void IOSimpleLockUnlock(IOSimpleLock *l) { l->held = false; }
namespace pianoirq {
struct SpiLine {
  bool up = false, tripped = false;
  uint64_t strays = 0, taken = 0;
  bool live() const { return up && !tripped; }
  uint64_t count() const { return taken; }
  void disable() { tripped = true; }
  void enable() { tripped = false; }
  bool stray() { return ++strays, tripped; }
};
}
constexpr uintptr_t kDbiAt = uintptr_t(1) << 40;
static uint32_t *receiverWord(uintptr_t at)
{
  switch (at - kDbiAt) {
  case kMsiRxAddrLo: return &receiver.lo;
  case kMsiRxAddrHi: return &receiver.hi;
  case kMsiRxIntrEnable(0): return &receiver.enable;
  case kMsiRxIntrMask(0): return &receiver.mask;
  case kMsiRxIntrStatus(0): return &receiver.status;
  default: return nullptr;
  }
}
static void wr32(uintptr_t at, uint32_t v)
{
  uint32_t *const word = receiverWord(at);
  if (word == &receiver.status) *word &= ~v;
  else if (word) *word = v;
}
static uint32_t rd32(uintptr_t at)
{
  if (const uint32_t *word = receiverWord(at)) return *word;
  const bool parked = machine.l2 && !wlanEnHigh();
  if (at == gWin[kWinParf].va + kParfLtssm) return parked ? kLtssmL2Idle : machine.linkUp ? kLtssmL0 : 0;
  return machine.linkUp || parked ? kPortDebug1LinkUp : 0;
}
static MsiSetup gMsi;
namespace iova {
template <class R, class W, class Late>
const char *detach(int, unsigned, R, W, Late) { return machine.smmuBusy ? "a transaction is outstanding" : nullptr; }
}
static int pcieDdrFloor(uint32_t) { return 0; }
// The power-down's two ends at PCIe0 (their register order: pcie_sleep_host.cpp): the endpoint quiesced while its pads are still
// up, the controller's clocks and power domains off only with both pads low and nothing left on the link.
static struct { bool done, msiOff; ChipReset reset; } gQuiesce;
static void chipQuiesce()
{
  ++machine.quiesced;
  if (machine.linkUp && !wlanEnHigh()) ++machine.quiescedLate;
}
static bool pcieDownNow()
{
  ++machine.pcieDowns;
  if (wlanEnHigh() || (machine.io[1] & 3u) || machine.linkUp || machine.smmuBusy) ++machine.pcieDownsLive;
  return !machine.pcieDownFailed;
}
static bool sleepRailReleaseEnabled() { return gArgs.sleepOff == 2 && (gArgs.sleepRelease || gArgs.wcnSleepRelease); }
static bool scanPowerAvailable() { return !gUserControl.radioStop() && gWakes == gSleeps; }
static bool chipCleanupNeeded() { return gDmaBuffer || gDdrFloor.cleanupNeeded(gChipHeld); }
static void invalidateRegulatory() {}
static void invalidateScanCache(IOService *) {}
static void renew(LinkModel &) {}
static void ladderReset() {}
static void deferPhase() {}
static void softOff(unsigned) { gSoftParked = 1; }
static void releaseDmaWindow()
{
  if (gDmaBuffer) {
    ++machine.windowsFreed;
    if (machine.linkUp || machine.smmuBusy || wlanEnHigh()) ++machine.freedLive;
  }
  gDmaBuffer = nullptr;
  gIovaFenced = false;
}
[[maybe_unused]] static bool firmwareThere() { return machine.firmware; }

// level 5
static struct { unsigned remote_count = 0; bool hello_received = true; struct { uint32_t service, node, port; } remote[4]; } gRouter;
struct IpcrModel {
  unsigned txDone = 1, commandErrors = 0, lastCode = 0;
  bool started[2] = {};
  const char *error = nullptr;
  uint64_t cmdPending = 0;
  struct { uint8_t ctx[64] = {}; } cmd;
};
static IpcrModel gIpcr;
static MhiIo gMhiIo;
static struct BootModel {} gBoot;
static unsigned doorbells;
static bool ipcrStart(IpcrModel &, const MhiIo &, uint32_t) { return true; }
static unsigned ipcrRingAll(IpcrModel &, MhiContexts &, const MhiIo &) { return ++doorbells; }
static uint32_t mhiStateRead(const BootModel &) { return 2; }
static uint32_t mhiEeRead(const BootModel &) { return 2; }
static WlfwClient gClient;
static WifiCalState gCal;
// The event rings in the DMA window: the chip's read pointer moves, and what it said is known once a turn has walked them.
static uint8_t contextBytes[kMhiContextBytes];
static MhiContexts gContexts;
static std::vector<std::function<void()>> said;
static std::function<void()> afterWalk;   // what happens between a turn's look at the rings and its sleep
static unsigned turns;
static void chipWrites(std::function<void()> what)
{
  uint8_t *const rp = mhiEventCtx(gContexts, 1) + 28;
  mhidetail::put64(rp, mhidetail::get64(rp) + kMhiElement);
  said.push_back(std::move(what));
}
static void msi(uint32_t vector)
{
  receiver.status |= 1u << vector & receiver.enable;
  msixDeliver();
}
static void chipSays(std::function<void()> what)
{
  chipWrites(std::move(what));
  msi(2);
}
static void pump(bool &stop)
{
  ++turns;
  for (unsigned r = 0; r < kMhiEventRings; ++r) gContexts.acked[r] = mhidetail::get64(mhiEventCtx(gContexts, r) + 28);
  for (const auto &what : std::exchange(said, {})) what();
  stop = gChipDead;
  if (const auto now = std::exchange(afterWalk, nullptr)) now();
}

// level 6's copy engine: `left` completions until the teardown, or the scan's stop, is through; one a millisecond.
static bool ceSaid;
[[maybe_unused]] static int gCe;
[[maybe_unused]] static bool cePending(int) { return ceSaid; }
static void linkStep()
{
  at(clockMs + 1, [] { ceSaid = true; msi(kMsixVecCe); });
}
static bool linkStopRequest(LinkModel &link, uint64_t)
{
  if (!std::exchange(ceSaid, false)) return false;
  if (link.left && --link.left) linkStep();
  return !link.left;
}
static void linkDisable(LinkModel &) {}
static int linkRun(LinkModel &link, uint64_t) { return linkStopRequest(link, 0), 0; }
static int linkSendWmi(LinkModel &link, const uint8_t *, uint32_t) { return link.left ? 0 : 1; }
bool gLinkTornDown;
static bool levelLate() { return gStopRequested || gUserControl.radioStop(); }
static bool wlfwFind(uint32_t *node, uint32_t *port)
{
  for (unsigned i = 0; i < gRouter.remote_count; ++i)
    if (gRouter.remote[i].service == kWlfwService) return *node = gRouter.remote[i].node, *port = gRouter.remote[i].port, true;
  return false;
}
static void announceService(bool there)
{
  gRouter.remote_count = there;
  gRouter.remote[0] = {kWlfwService, 7, 0x20};
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "latewifi.inc"
#pragma GCC diagnostic pop
static void msixDeliver()
{
  if (msiLock.held || !gMsixLine.live() || !(receiver.status & receiver.enable & ~receiver.mask)) return;
  ++gMsixLine.taken;
  msixInterrupt(nullptr);
}
// Level 4's part of it (irqOpen): the receiver open, its line on, the endpoint's messages on.
static void irqUp()
{
  gMsiLock = &msiLock;
  gMsixLine.up = true;
  gMsixLine.enable();
  gMsi.enabled = true;
  withMsiReceiver([](MsiReceiver &r) { r.start(DbiIo(), kMsixTargetAddr); });
}

// ------------------------------------------------------------------------------------------------------------- the scenarios
static PianoWifi driver;
static PowerState power;
static const Options opt;
static int failures, scenarioFailures;
#define CHECK(x) do { if (!(x)) { std::printf("    line %d: %s\n", __LINE__, #x); ++scenarioFailures; } } while (0)

static void begin()
{
  clockMs = 1000;
  sleeps = wakes = turns = doorbells = 0;
  events.clear();
  said.clear();
  afterWalk = nullptr;
  transcript.clear();
  machine = Machine{};
  gArgs = {};
  gPass = PassEnd{};
  gProfile = {};
  gSta = {};
  gRestart = WifiRestart{};
  gRestartRun = gRestarts = gRestartsWake = gRestartsCrash = gRestartsFail = 0;
  gRejoinScanCause = 0;
  gRestartWake = gMsixWake = pianoirq::Waiter{};
  gSleepWatch = SleepWatch{};
  gMsiReceiver = MsiReceiver{};
  gMsixLine = {};
  gMsix.mhiIrqs = 0;
  gMsix.ceIrqs = 0;
  receiver = {};
  gWin[kWinDbi].va = kDbiAt;
  memset(contextBytes, 0, sizeof contextBytes);
  gContexts = MhiContexts{};
  gContexts.va = contextBytes;
  gIpcr = IpcrModel{};
  gRouter.hello_received = true;
  gLink = LinkModel{};
  ceSaid = gLinkTornDown = false;
  irqUp();
  gBgScanRecovery = WifiScanRecovery{};
  gUserControl.word = WifiUserControl::kPower | WifiUserControl::kJoin;
  gUserControl.applied = 0;
  gJoinRequest = WifiJoinRequest{};
  gStopRequested = gRadioStopped = gSoftParked = gPressureRelease = gSleeps = gWakes = gParkedFor = gRadioUsable = 0;
  gChipDead = gLastNetValid = gFastNext = gProfileSet = gProfileFromMenu = false;
  gProfileGeneration = gCtlUnit = gCtlConnects = 0;
  gDdrFloor = WifiDdrFloor{};
  gChipHeld = gIovaFenced = false;
  gDmaBuffer = nullptr;
  pianopower::cancelCalls = 0;
  pianopower::cancelWho = pianopower::cancelWhy = nullptr;
  sm8750_gcc_vote_owner = 0;
  railState = pmuOwner = 0;
  gWcn.rails = railsOf(PianoWcnTagWifi);
  bluetooth = railsOf(PianoWcnTagBt);
  announceService(false);
  gClient = WlfwClient{};
  gCal = WifiCalState{};
  machine.cfg[0] = machine.cfg[1] = 0x201;
#ifdef LATEWIFI_MISSED
  gClientMissed = 0;
#endif
}
static void bluetoothOn()
{
  piano_wcn_rails_get(&bluetooth, PIANO_WCN_BT);
  machine.btEnHigh = true;
}
static bool railsUp() { return std::all_of(machine.rail, machine.rail + PIANO_WCN_VOTED_RAILS, [](bool on) { return on; }); }

// One pass: the real level 2, a window the chip may write, and how it ended.
static int pass(int level, bool failed)
{
  gPass = PassEnd{};
  gPass.pass = gRestarts + 1;
  gPass.level = level;
  gPass.failed = failed;
  gChipDead = false;
  const int rc = levelTwo(power, opt);
  if (!rc && level > 3) {
    gDmaBuffer = window;
    irqUp();
  }
  return rc;
}
// The wait after it: how long, or -1 when nothing will ever wake it.
static int64_t restart()
{
  const uint64_t from = clockMs;
  try {
    if (!driver.restartWait(gPass.pass, power, opt)) return -2;
  } catch (const Asleep &) {
    return -1;
  }
  CHECK(!gDmaBuffer && !gChipHeld && !wlanEnHigh());   // the next pass always begins from a chip that is off
  return int64_t(clockMs - from);
}
static void systemSleep() { ++gSleeps; gStopRequested = 1; workKick(); gRestartWake.kick(); }
static void systemWake() { gWakes = gSleeps; workKick(); gRestartWake.kick(); }
static void chipDies()   // its system error is an interrupt of the control event ring's vector
{
  gChipDead = true;
  msi(1);
}
static void joinFromAirportd(uint32_t generation)
{
  gProfileSet = gProfileFromMenu = true;
  gProfileGeneration = generation;
  gUserControl.join();
  gJoinRequest.accept(generation, clockMs, gRestarts);
  gRestartWake.kick();
}

static void partitionLate()
{
  machine.firmware = false;
  bluetoothOn();
  // Published an hour and a quarter after the boot.
  at(4500000, [] { machine.firmware = true; });
  int64_t waited = 0;
  unsigned passes = 0;
  while (!machine.firmware && passes < 50) {
    pass(4, true);
    gPass.firmwareMissing = true;
    const int64_t w = restart();
    if (w < 0) break;
    waited += w;
    ++passes;
  }
  CHECK(machine.firmware && waited >= 4498000 && waited < 4498000 + 10001);
  CHECK(machine.powerUps == 1);          // the chip was off all the while, not power-cycled to look
  CHECK(gRestart.run == 0 && gRestart.backoffMs() == 1000 && gRestart.patienceMs() == 90000);
  CHECK(railsUp() && machine.btEnHigh);
  pass(8, false);
  CHECK(gChipHeld && wlanEnHigh());
}

static void partitionLateWithButtons()
{
  // The wait for the partition takes a sleep, a wake, OFF and ON like any other.
  machine.firmware = false;
  pass(4, true);
  gPass.firmwareMissing = true;
  at(20000, systemSleep);
  at(50000, systemWake);
  CHECK(restart() > 0 && clockMs == 50000);
  CHECK(gParkedFor == 1);
  pass(4, true);
  gPass.firmwareMissing = true;
  at(clockMs + 5000, [] { gUserControl.setPower(false); gRestartWake.kick(); });
  at(clockMs + 9000, [] { machine.firmware = true; });
  at(clockMs + 60000, [] { gUserControl.setPower(true); gRestartWake.kick(); });
  CHECK(restart() == 60000);             // the publication does not override the user's OFF
}

static void manyFailures()
{
  // Twenty passes fail in a row (the service, or anything else), the next one is good.
  unsigned served = 0;
  uint64_t longest = 0;
  for (unsigned i = 0; i < 20; ++i) {
    pass(5, true);
    const int64_t w = restart();
    if (w < 0) break;
    ++served;
    longest = std::max(longest, uint64_t(w));
  }
  CHECK(served == 20);
  CHECK(longest == 120000);
  CHECK(gRestart.patienceMs() == 720000);
  pass(8, false);
  gPass.opened = true;
  gChipDead = true;                      // and a later death starts from a short back-off again
  CHECK(restart() == 1000);
}

static void serviceLate()
{
  // The service comes 75 s after the router; s97 gave it 10 s.
  at(76000, [] { chipSays([] { announceService(true); }); });
  CHECK(serviceWait());
  CHECK(clockMs == 76000);
  CHECK(wakes <= 76 && gSleepWatch.lost == 0);   // one a second at most: 5 ms polls were 15000
}
static void serviceVeryLate()
{
  // Ten minutes after the chip's start: the passes in between fail, each one more patient than the last.
  uint64_t started = 0;
  bool met = false;
  unsigned passes = 0;
  while (!met && passes < 12) {
    pass(5, true);
    started = clockMs;
    announceService(false);
    at(started + 600000, [] { chipSays([] { announceService(true); }); });
    met = serviceWait();
    events.clear();
    ++passes;
    if (!met && restart() < 0) break;
  }
  CHECK(met && passes == 4);             // 90, 180, 360 and 720 s
}
static void serviceWaitEnds()
{
  at(3000, systemSleep);
  CHECK(!serviceWait() && clockMs < 3100);
  gStopRequested = 0;
  at(clockMs + 2000, chipDies);
  uint64_t from = clockMs;
  CHECK(!serviceWait() && clockMs - from == 2000);
  gChipDead = false;
  at(clockMs + 2500, [] { gChipDead = true; });   // without a word: the turns' own look at its health, once a second
  from = clockMs;
  CHECK(!serviceWait() && clockMs - from <= 2500 + kSleepMaxMs);
}

static void runExchange() { exchange(7, 0x20, clockMs, clockMs); }
static void indicationLate()
{
  // The firmware's ready indication, 80 s after the last answer.
  announceService(true);
  gClient.step = kWlfwStepFwReady;
  at(81000, [] { chipSays([] { gClient.step = kWlfwStepDone; ++gClient.indications; }); });
  runExchange();
  CHECK(gClient.step == kWlfwStepDone && clockMs == 81000 && wakes <= 81);
  // A request keeps the reference's 10 s.
  gClient = WlfwClient{};
  gClient.step = kWlfwStepBoard;
  gClient.waiting = true;
  const uint64_t from = clockMs;
  runExchange();
  CHECK(gClient.step == kWlfwStepStopped && clockMs - from >= 10000 && clockMs - from < 10100);
}
static void serviceWithdrawn()
{
  announceService(true);
  gClient.step = kWlfwStepFwReady;
  at(5000, [] { chipSays([] { announceService(false); }); });
  runExchange();
  CHECK(gClient.step == kWlfwStepStopped && clockMs < 5100);
}

static void calibrationSlow()
{
  announceService(true);
  wifiCalInit(gCal, 1);
  gClient.cal = wifiCalPassMode(gCal);
  gClient.step = kWlfwStepCalWait;
  at(71000, [] { chipSays([] { gClient.calIndicated = true; ++gClient.indications; gClient.step = kWlfwStepCalDone; }); });
  runExchange();
  CHECK(calibrationSettled() && gCal.outcome == kCalDone);
}
static void calibrationDies()
{
  // The firmware dies in the calibration: the next pass must not ask for it again.
  announceService(true);
  wifiCalInit(gCal, 1);
  gClient.cal = wifiCalPassMode(gCal);
  gClient.step = kWlfwStepCalWait;
  at(3000, chipDies);
  runExchange();
  CHECK(!calibrationSettled());
  CHECK(gCal.outcome != kCalPending && wifiCalPassMode(gCal) == kCalPassNone);
}
static void calibrationRefusedOrSilent()
{
  announceService(true);
  wifiCalInit(gCal, 1);
  gClient.cal = wifiCalPassMode(gCal);
  gClient.step = kWlfwStepCalWait;
  runExchange();                         // no done indication at all
  CHECK(calibrationSettled() && gCal.outcome == kCalTimedOut && wifiCalPassMode(gCal) == kCalPassNone);
  wifiCalInit(gCal, 1);                  // withdrawn after the done indication: the calibration counts
  gClient = WlfwClient{};
  gClient.cal = wifiCalPassMode(gCal);
  gClient.step = kWlfwStepCalOff;
  gClient.calIndicated = true;
  at(clockMs + 1000, [] { chipSays([] { announceService(false); }); });
  runExchange();
  CHECK(calibrationSettled() && gCal.outcome == kCalDone);
}
static void calibrationStopped()
{
  // A sleep or the user's OFF in the middle leaves it for the next pass.
  for (int user = 0; user < 2; ++user) {
    announceService(true);
    wifiCalInit(gCal, 1);
    gClient = WlfwClient{};
    gClient.cal = wifiCalPassMode(gCal);
    gClient.step = kWlfwStepCalWait;
    at(clockMs + 1000, [user] { if (user) gUserControl.setPower(false); else gStopRequested = 1; workKick(); });
    runExchange();
    CHECK(!calibrationSettled() && gCal.outcome == kCalPending);
    gStopRequested = 0;
  }
}

static void outstandingDma()
{
  // A level times out while the chip still writes. Nothing is given back, and no pass begins, until the SMMU lets go.
  bluetoothOn();
  pass(6, true);
  machine.smmuBusy = true;
  bool early = false;
  for (uint64_t t = 2000; t < 40000; t += 1000)
    at(t, [&early] { early |= !gDmaBuffer || !gChipHeld || !(railState & PIANO_WCN_WLAN); });
  at(40000, [] { machine.smmuBusy = machine.linkUp = false; });
  const int64_t w = restart();
  CHECK(w >= 39000 && w <= 41000);
  CHECK(!early && machine.freedLive == 0 && machine.windowsFreed == 1 && machine.cutsUnderPins == 0);
  CHECK(notes("dma: the window stays wired") < 60);   // 50 ms for ever was about 260 lines in this time
  CHECK((railState & PIANO_WCN_CLIENTS) == PIANO_WCN_BT && railsUp());
}
static void linkInL2AtSleep()
{
  // pad1, 2026-12-28: the chip answered PME_Turn_Off, and L2.Idle kept PORT_DEBUG1's link-up bit. One power-down is enough; a
  // second one would read the registers of a chip without power.
  pass(8, false);
  gPass.opened = true;
  machine.l2 = true;
  at(2000, systemSleep);
  at(3000, [] { CHECK(gParkedFor == 1 && !gDmaBuffer && !gChipHeld && machine.quiesced == 1 && machine.pcieDowns == 1); });
  at(30000, systemWake);
  CHECK(restart() > 0 && clockMs == 30000);
  CHECK(notes("dma: the window stays wired") == 0 && machine.quiescedLate == 0 && machine.pcieDownsLive == 0);
}
static void outstandingDmaAtSleepAndOff()
{
  // The sleep is not acknowledged and the OFF not confirmed while the chip can still write.
  pass(8, false);
  gPass.opened = true;
  machine.smmuBusy = true;
  at(2000, systemSleep);
  at(9000, [] { CHECK(gParkedFor == 0 && gDmaBuffer && gChipHeld); machine.smmuBusy = machine.linkUp = false; });
  at(12000, [] { CHECK(gParkedFor == 1 && !gDmaBuffer && !gChipHeld && machine.quiesced && machine.pcieDowns == 1); });
  at(30000, systemWake);
  CHECK(restart() > 0 && clockMs == 30000);
  pass(8, false);
  gPass.opened = true;
  machine.smmuBusy = true;
  static uint32_t off;
  at(clockMs + 1000, [] { off = gUserControl.setPower(false); gRestartWake.kick(); });
  at(clockMs + 5000, [] { CHECK(!gUserControl.radioOffConfirmed(off)); machine.smmuBusy = machine.linkUp = false; });
  at(clockMs + 8000, [] { CHECK(gUserControl.radioOffConfirmed(off)); gUserControl.setPower(true); gRestartWake.kick(); });
  CHECK(restart() == 8000 && machine.freedLive == 0);
}

static void ownerKeptUnderLivePin()
{
  // Level 2 fails and WLAN_EN does not go low. Bluetooth, going to sleep, must not find itself the last owner.
  gArgs.release = 1;
  bluetoothOn();
  machine.stuck = true;
  machine.powerUpAnswer = -7;
  CHECK(pass(2, true));
  CHECK(wlanEnHigh() && (railState & PIANO_WCN_WLAN) && gChipHeld);
  machine.btEnHigh = false;
  piano_wcn_rails_put(&bluetooth, PIANO_WCN_BT | PIANO_WCN_RELEASE);
  CHECK(machine.cutsUnderPins == 0 && railsUp());
  // The pin follows at last: the power-down gives the owner up, and only then may the rails go.
  at(20000, [] { machine.stuck = false; });
  const int64_t w = restart();
  CHECK(w >= 19000 && w <= 21000);
  CHECK(!(railState & PIANO_WCN_CLIENTS) && machine.cutsUnderPins == 0);
}
static void ownerDroppedWhenOff()
{
  bluetoothOn();
  machine.powerUpAnswer = -7;
  CHECK(pass(2, true));
  CHECK(!gChipHeld && (railState & PIANO_WCN_CLIENTS) == PIANO_WCN_BT && railsUp());
}

static void toggleDuringBluetooth()
{
  // OFF and ON, slow and quick, while Bluetooth is up. Its rails hold and WLAN_EN is what goes.
  gArgs.release = 1;
  bluetoothOn();
  for (unsigned i = 0; i < 12; ++i) {
    pass(8, false);
    gPass.opened = true;
    const uint64_t t = clockMs;
    at(t + 1000, [] { gUserControl.setPower(false); gRestartWake.kick(); });
    at(t + 1000 + (i & 1 ? 0 : 5000), [] { gUserControl.setPower(true); gRestartWake.kick(); });
    CHECK(restart() >= 1000);
    CHECK(gRestarts == i + 1 && railsUp() && machine.railCuts == 0 && (railState & PIANO_WCN_CLIENTS) == PIANO_WCN_BT);
    CHECK(!gUserControl.radioStop() && gUserControl.allowed(gUserControl.read()));
  }
  // Bluetooth goes first, Wi-Fi keeps the rails.
  pass(8, false);
  machine.btEnHigh = false;
  piano_wcn_rails_put_checked(&bluetooth, PIANO_WCN_BT | PIANO_WCN_RELEASE, wcnReleaseSafe);
  CHECK(railsUp() && machine.railCuts == 0);
}

// W-020: level 6 looks for the access point after a wake, so level 7 does not scan again for an end before the sleep. Every other
// restart keeps the cause.
static void wakeDropsRejoinScan()
{
  gRejoinScanCause = 3;
  pass(5, true);
  CHECK(restart() >= 1000 && gRejoinScanCause == 3);
  pass(8, false);
  gPass.opened = true;
  systemSleep();
  at(clockMs + 20000, systemWake);
  restart();
  CHECK(gPass.woke && gRejoinScanCause == 0);
}

static void sleepDuringBackoff()
{
  for (unsigned i = 0; i < 5; ++i) {     // a long back-off
    pass(5, true);
    restart();
  }
  pass(5, true);
  joinFromAirportd(3);
  gJoinRequest.finish(3, 9, clockMs + 30000, 0);
  at(clockMs + 10000, systemSleep);
  at(clockMs + 25000, systemWake);
  CHECK(restart() == 25000);             // at once at the wake
  CHECK(gRestart.run == 0 && !gStopRequested && gParkedFor == 1);
  CHECK(gJoinRequest.generation == 3 && gJoinRequest.canStart(clockMs));   // Personal: the wake opens the same generation again
  // An enterprise profile is airportd's.
  pass(8, false);
  gPass.opened = true;
  gProfile.security = PianoWifiSecEnterprise;
  gJoinRequest.consume(clockMs);
  gJoinRequest.finish(3, 1, clockMs, 0);
  at(clockMs + 1000, systemSleep);
  at(clockMs + 5000, systemWake);
  CHECK(restart() == 5000 && !gJoinRequest.canStart(clockMs) && gJoinRequest.consumed);
}

static void joinDuringBackoff()
{
  // A new SET20 cuts the back-off once; the same request then sits out the next one.
  for (unsigned i = 0; i < 6; ++i) {
    pass(5, true);
    restart();
  }
  pass(5, true);
  at(clockMs + 4000, [] { joinFromAirportd(9); });
  CHECK(restart() == 4000);
  pass(5, true);
  CHECK(restart() == 120000);
  CHECK(gRestart.run == 8);              // the request did not make the chip look healthy
  pass(5, true);
  at(clockMs + 4000, [] { joinFromAirportd(10); gUserControl.disconnect(); });
  CHECK(restart() == 120000);            // a leave has no claim on the back-off
}

static void idleScanStuck()
{
  // The restart that should cure the idle scans did not. s97 then stayed down until a join or a power change.
  pass(7, false);
  gPass.scanUnconfirmed = true;
  CHECK(restart() == 1000);
  pass(7, false);
  gPass.scanUnconfirmed = true;
  CHECK(restart() == 120000);
}
static void normalEnds()
{
  // No profile, or a normal end: the chip stays as it is until something is asked of it.
  pass(7, true);
  gSta.error = kStaErrNoProfile;
  CHECK(restart() == -1 && gChipHeld && wlanEnHigh());
  pass(7, true);
  at(clockMs + 7000, [] { joinFromAirportd(4); });
  CHECK(restart() == 7000 + kPerstDelayMs);   // the power-down holds PERST# before the power goes
  // A shutdown ends the ladder from any wait.
  pass(5, true);
  at(clockMs + 300, [] { gRadioStopped = 1; gRestartWake.kick(); });
  CHECK(restart() == -2);
}

// Level 7's idle loop and a join's wait for its profile, as far as the request, the profile and the client go.
struct Station {
  uint32_t generation = 0;
  uint64_t takenAt = 0;
  bool withClient = false;
  unsigned joins = 0;
};
static Station station(uint64_t forMs)
{
  Station s;
  bool joining = false;
  uint64_t waitFrom = 0;
  for (const uint64_t end = clockMs + forMs; clockMs < end && !s.joins; IOSleep(20)) {
    const uint64_t now = clockMs;
    if (!joining) {
      clientJoinReturns(now);
      if (!gUserControl.allowed(gUserControl.read()) || !gJoinRequest.canStart(now) || !gProfileSet) {
        if (gJoinRequest.nativeOwner && !gJoinRequest.terminal && gJoinRequest.result(now) == 9)
          gJoinRequest.finish(gJoinRequest.generation, 9, now, gRestarts);
        continue;
      }
      joining = true;
      waitFrom = 0;
      gSta = {};
      gSta.step = kStaProfileWait;
    }
    if (!gUserControl.allowed(gUserControl.read()) || !gJoinRequest.canStart(now)) {
      if (!gUserControl.allowed(gUserControl.read())) gUserControl.stopped(gUserControl.read());
      joining = false;
      continue;
    }
    if (clientWaitHold(now, waitFrom, 0)) continue;
    gJoinRequest.consume(now);
    s = {gProfileGeneration, now, gCtlUnit != 0, s.joins + 1};
  }
  return s;
}
static void connectClient() { gCtlUnit = 1; ++gCtlConnects; }

static void supplicantLate()
{
  for (const uint8_t security : {PianoWifiSecWpa2Psk, PianoWifiSecSae}) {
    begin();
    gProfile.security = security;
    joinFromAirportd(5);
    at(47000, connectClient);            // 46 s, past the request's 22 s and the 30 s of s97
    const Station s = station(120000);
    CHECK(s.joins == 1 && s.withClient && s.generation == 5 && s.takenAt >= 47000 && s.takenAt < 47200);
  }
  // Within the request's life nothing is opened twice.
  begin();
  joinFromAirportd(6);
  at(9000, connectClient);
  const Station s = station(120000);
  CHECK(s.joins == 1 && s.withClient && s.takenAt < 9200);
  gJoinRequest.finish(6, 1, clockMs, 0);
  const Station again = station(60000);
  CHECK(!again.joins && gJoinRequest.result(clockMs) == 1);
}
static void supplicantLateFileProfile()
{
  // Without airportd the profile has no request, and no deadline takes it away.
  gProfileSet = true;
  gProfileGeneration = 1;
  at(301000, connectClient);
  const Station s = station(400000);
  CHECK(s.joins == 1 && s.withClient && s.takenAt >= 301000);
}
static void supplicantNotNeeded()
{
  // Open needs none, and a managed association waits for its client by itself.
  for (const uint8_t security : {PianoWifiSecOpen, PianoWifiSecEnterprise, PianoWifiSecEnterprise256}) {
    begin();
    gProfile.security = security;
    joinFromAirportd(5);
    const Station s = station(120000);
    CHECK(s.joins == 1 && s.takenAt < 1100);
    gJoinRequest.finish(5, 9, clockMs + 60000, 0);
    connectClient();
    CHECK(!station(60000).joins);        // and is never opened again behind airportd's back
  }
}
static void noStaleAuthorization()
{
  // A leave, an OFF, another network or a cancelled request, while the client is missing: the old generation stays closed.
  for (int how = 0; how < 5; ++how) {
    begin();
    joinFromAirportd(5);
    at(30000, [how] {
      switch (how) {
      case 0: gUserControl.disconnect(); break;
      case 1: gUserControl.setPower(false); break;
      case 2: gJoinRequest.terminal = 0; gJoinRequest.cancel(); break;
      case 3: gProfileSet = false; break;
      default: ++gProfileGeneration; gProfile.security = PianoWifiSecOpen; gJoinRequest.cancel(); break;
      }
    });
    at(50000, connectClient);
    at(50100, [] { CHECK(!gJoinRequest.canStart(clockMs)); });
    CHECK(!station(120000).joins);
    CHECK(!gJoinRequest.canStart(clockMs));
    CHECK(!gJoinRequest.currentReceipt(clockMs, gRestarts, 5, true, true));
  }
  // The rule by itself.
  WifiJoinRequest request;
  WifiUserControl user;
  request.accept(5, 1000, 0);
  CHECK(!lateClientRejoins(request, user, 5, 22999) && lateClientRejoins(request, user, 5, 23000));
  CHECK(!lateClientRejoins(request, user, 0, 23000) && !lateClientRejoins(request, user, 4, 23000));
  WifiJoinRequest had = request;         // its attempt
  had.consume(2000);
  CHECK(had.result(23000) == 9 && !lateClientRejoins(had, user, 5, 23000));
  had = request;
  had.finish(5, 1, 3000, 0);
  CHECK(!lateClientRejoins(had, user, 5, 23000));
  had = request;
  had.cancel();
  CHECK(!lateClientRejoins(had, user, 5, 23000));
  user.disconnect();
  user.stopped(user.read());
  CHECK(!lateClientRejoins(request, user, 5, 23000));
  // A replacement while it waits: only the new one is joined.
  begin();
  joinFromAirportd(5);
  at(15000, [] { joinFromAirportd(6); });
  at(40000, connectClient);
  const Station s = station(120000);
  CHECK(s.joins == 1 && s.generation == 6);
}

// ---- the waits themselves: no wake that nothing asked for, none missed
static void userPower(bool on) { gUserControl.setPower(on); workKick(); gRestartWake.kick(); }

static void radioOffAllNight()
{
  pass(8, false);
  gPass.opened = true;
  static unsigned atPark, atRequest;
  at(2000, [] { userPower(false); });
  at(3000, [] { atPark = wakes; });
  at(4000, [] { workKick(); msi(2); msi(kMsixVecCe); });   // the ladder's other word, and messages to a receiver that is closed
  at(8 * 3600000ull, [] { atRequest = wakes; userPower(true); });
  CHECK(restart() > 0 && clockMs == 8 * 3600000ull);
  CHECK(!gUserControl.radioStop() && atRequest == atPark && sleeps < 100);
  pass(8, false);                        // the same in a system sleep
  gPass.opened = true;
  at(clockMs + 1000, systemSleep);
  at(clockMs + 2000, [] { atPark = wakes; });
  at(clockMs + 8 * 3600000ull, [] { atRequest = wakes; systemWake(); });
  CHECK(restart() == int64_t(8 * 3600000ull) && atRequest == atPark);
}
static void requestDuringPowerDownRetry()
{
  // OFF with DMA outstanding: the retries are a second apart when the chip lets go and ON comes. It is taken then, not a second on.
  for (int asked = 0; asked < 3; ++asked) {
    begin();
    pass(8, false);
    gPass.opened = true;
    machine.smmuBusy = true;
    at(2000, [asked] { if (asked == 1) systemSleep(); else userPower(false); });
    at(10100, [asked] {
      machine.smmuBusy = machine.linkUp = false;
      if (asked == 2) { gRadioStopped = 1; gRestartWake.kick(); }
      else if (asked) systemWake();
      else userPower(true);
    });
    const int64_t w = restart();
    if (asked == 2) CHECK(w == -2);
    CHECK(clockMs == 10100);
    CHECK(asked == 2 || (machine.freedLive == 0 && machine.windowsFreed == 1));
  }
}
static void eventBetweenLookAndSleep()
{
  // The chip speaks after the turn walked the rings: with the receiver open, and with it masked by the interrupt before.
  for (int masked = 0; masked < 2; ++masked) {
    begin();
    auto speak = [] { afterWalk = [] { chipSays([] { announceService(true); }); }; };
    if (masked) at(5000, [speak] { speak(); msi(2); });   // an interrupt begins the turn, nothing on the rings yet
    else speak();
    CHECK(serviceWait());
    CHECK(clockMs == (masked ? 5000u : 1000u));
    CHECK(gSleepWatch.lost == 0);
  }
}
static void interruptLost()
{
  // An entry nobody announces is found at the clock's look and recorded as lost; the sleeps stay short until an interrupt comes.
  at(1500, [] { chipWrites([] {}); });
  at(2003, [] { chipWrites([] { announceService(true); }); });
  CHECK(serviceWait());
  CHECK(clockMs >= 2003 && clockMs <= 2005 + kSleepLostMs && gSleepWatch.lost >= 1 && gSleepWatch.late == 0);
  // One that comes a moment after the clock's look was late, and nothing gets short for it.
  begin();
  at(1998, [] { chipWrites([] { announceService(true); }); });
  at(2002, [] { msi(2); });
  CHECK(serviceWait() && clockMs == 2002 && gSleepWatch.lost == 0 && gSleepWatch.late == 1);
}
static void routerStarts()
{
  gRouter.hello_received = false;
  at(1430, [] { chipSays([] { gRouter.hello_received = true; }); });
  CHECK(helloWait() && clockMs == 1430 && wakes <= 2);
  gRouter.hello_received = false;
  uint64_t from = clockMs;
  CHECK(!helloWait() && clockMs - from == 500);
  // A channel's start: the doorbells again at 250 and 1000 ms and not before, its completion taken when it comes.
  from = clockMs;
  wakes = 0;
  at(from + 1203, [] { chipSays([] { gIpcr.started[0] = true; }); });
  CHECK(startChannel(kChanIpcrOut) && clockMs - from == 1203 && doorbells == 2 && wakes <= 4);
  from = clockMs;
  CHECK(!startChannel(kChanIpcrIn) && clockMs - from == kMhiCommandTimeoutMs);
}
static void quietOff()
{
  gClient.step = kWlfwStepModeOff;
  at(1777, [] { chipSays([] { gClient.step = kWlfwStepOff; }); });
  CHECK(modeOffWait(clockMs) && clockMs == 1777 && wakes <= 2);
  gClient.step = kWlfwStepModeOff;
  const uint64_t from = clockMs;
  CHECK(modeOffWait(from) && clockMs - from == gArgs.qmiTimeoutMs);
  // The teardown moves with the copy engine's completions, and ends without them.
  gLink.left = 20;
  linkStep();
  uint64_t began = clockMs;
  linkTeardown();
  CHECK(clockMs - began == 20 && gMsix.ceIrqs == 20);
  gLinkTornDown = false;
  gLink.left = 1;
  began = clockMs;
  linkTeardown();
  CHECK(clockMs - began == 1000);
  gLink.left = 3;
  linkStep();
  began = clockMs;
  stopFirmwareScan(7);
  CHECK(clockMs - began == 3 + kSleepStepMs && notes("stop scan 7: sent") == 1);   // room at 3, seen by the next step
}
// PCIe0's power-down not proven (clocks/GDSC/clkref or absent mappings): the park cancels the sleep, chipDown reports failure.
static void pcieDownNotProven()
{
  machine.pcieDownFailed = true;
  unsigned cancels = pianopower::cancelCalls;
  at(2000, systemSleep);
  at(8000, [cancels] { CHECK(pianopower::cancelCalls == cancels + 1 && gParkedFor == 1); });
  at(10000, systemWake);
  const int64_t w = restart();
  CHECK(w > 0 && clockMs == 10000 && gParkedFor == 1 && pianopower::cancelCalls == cancels + 1);
  CHECK(pianopower::cancelWho && std::string(pianopower::cancelWho) == "PianoWifi");
  // With a held chip, pciePowerDown's result reaches chipDown (no park is marked while PCIe0 is not proven down).
  pass(8, false);
  CHECK(gChipHeld && wlanEnHigh());
  machine.pcieDownFailed = true;
  CHECK(!chipDown(&driver, power, opt));
  CHECK(machine.pcieDowns >= 2);
  machine.pcieDownFailed = false;
  CHECK(chipDown(&driver, power, opt));
  CHECK(machine.pcieDowns >= 3);
}
// The ladder did not park within 3.5 s: the sleep is cancelled before the acknowledgement for this sleep's number only.
static void parkTimeoutCancels()
{
  gSleeps = 1;
  gWakes = 0;
  gParkedFor = 0;
  unsigned cancels = pianopower::cancelCalls;
  parkRadio();
  CHECK(pianopower::cancelCalls == cancels + 1 && clockMs == 4500);
  CHECK(pianopower::cancelWho && std::string(pianopower::cancelWho) == "PianoWifi");
  gParkedFor = 1;   // parked for this sleep: no cancel
  cancels = pianopower::cancelCalls;
  parkRadio();
  CHECK(pianopower::cancelCalls == cancels);
  gSleeps = 2;      // parked for an older sleep only: this sleep timed out
  cancels = pianopower::cancelCalls;
  parkRadio();
  CHECK(pianopower::cancelCalls == cancels + 1);
  gSleeps = 3;      // woken before the park: no cancel
  gWakes = 3;
  cancels = pianopower::cancelCalls;
  parkRadio();
  CHECK(pianopower::cancelCalls == cancels);
}
// A GCC vote lock held 50 ms: hwVoteLock reports it and owns nothing, so no vote RMW runs without the word.
static void voteLockTimeout()
{
  sm8750_gcc_vote_owner = 0x5555;
  CHECK(hwVoteLock(nullptr, 1) == -EBUSY);
  CHECK(sm8750_gcc_vote_owner == 0x5555 && notes("not taken") == 1);
  sm8750_gcc_vote_owner = 0;
  CHECK(hwVoteLock(nullptr, 1) == 0 && sm8750_gcc_vote_owner == kTag);
  CHECK(hwVoteLock(nullptr, 0) == 0 && sm8750_gcc_vote_owner == 0);
}

int main()
{
  static const struct { const char *name; void (*run)(); } scenarios[] = {
    {"the firmware partition published 75 minutes late", partitionLate},
    {"sleep, wake, OFF and ON while the partition is missing", partitionLateWithButtons},
    {"twenty failed passes, then a good one", manyFailures},
    {"the QMI service 75 s late", serviceLate},
    {"the QMI service 10 minutes late in every pass", serviceVeryLate},
    {"a stop or a dead chip ends the wait for the service", serviceWaitEnds},
    {"the ready indication 80 s late, a request at 10 s", indicationLate},
    {"the service withdrawn during the exchange", serviceWithdrawn},
    {"a calibration of 70 s", calibrationSlow},
    {"the firmware dies in the calibration", calibrationDies},
    {"a silent and a withdrawn calibration", calibrationRefusedOrSilent},
    {"a stop during the calibration", calibrationStopped},
    {"a timeout with outstanding DMA", outstandingDma},
    {"sleep and OFF with outstanding DMA", outstandingDmaAtSleepAndOff},
    {"WLAN_EN stuck high after level 2: the rails stay owned", ownerKeptUnderLivePin},
    {"level 2 failed with both pins low: the owner bit goes", ownerDroppedWhenOff},
    {"OFF and ON during Bluetooth", toggleDuringBluetooth},
    {"sleep and wake during a back-off, Personal and Enterprise", sleepDuringBackoff},
    {"a wake drops the scan of a rejoin", wakeDropsRejoinScan},
    {"a new join during a back-off", joinDuringBackoff},
    {"an idle scan engine that stays stuck", idleScanStuck},
    {"a normal end, no profile, a shutdown", normalEnds},
    {"the supplicant 46 s late, WPA2 and WPA3", supplicantLate},
    {"the supplicant 5 minutes late, no airportd", supplicantLateFileProfile},
    {"open and enterprise do not wait for it", supplicantNotNeeded},
    {"no join from a request that was withdrawn", noStaleAuthorization},
    {"the radio off for eight hours: no wake until the request", radioOffAllNight},
    {"a request during the power-down's retry", requestDuringPowerDownRetry},
    {"an event between the look and the sleep", eventBetweenLookAndSleep},
    {"an interrupt lost, and one late, in the bring-up", interruptLost},
    {"the router's hello and a channel's start by their events", routerStarts},
    {"mode OFF, the teardown and a scan's stop by their interrupts", quietOff},
    {"PCIe0 not proven down: the park cancels the sleep", pcieDownNotProven},
    {"the link in L2 at a sleep: one power-down, nothing read again", linkInL2AtSleep},
    {"the 3.5 s park timeout cancels before the acknowledgement", parkTimeoutCancels},
    {"the vote lock held for 50 ms: error and no writes", voteLockTimeout},
  };
  for (const auto &s : scenarios) {
    scenarioFailures = 0;
    begin();
    s.run();
    CHECK(machine.pcieDownsLive == 0);
    std::printf("%s %s\n", scenarioFailures ? "FAIL" : "ok  ", s.name);
    failures += scenarioFailures != 0;
  }
  std::printf("latewifi_host: %zu scenarios, %d failed\n", sizeof scenarios / sizeof scenarios[0], failures);
  return failures != 0;
}
