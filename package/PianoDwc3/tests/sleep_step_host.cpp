// SPDX-License-Identifier: GPL-2.0-or-later
// A system sleep on the USB thread's own code: test_sleep_step.py takes sleepStep() and sleepRestore() of PianoDwc3.cpp as they are, and
// this file gives them the clock controller as registers and records what is done in which order.
#include "Dwc3Regs.h"
#include "UsbSleep.h"
#include <cstdio>
#include <map>
#include <string>
#include <vector>

using namespace pianousb;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static std::vector<std::string> did;
static bool halts, startsCold, takesOver, drains;
static std::map<uint32_t, uint32_t> gccWords;

static uint32_t gcc(uint32_t off) { return gccWords[off]; }
static void gccWrite(uint32_t off, uint32_t v)
{
  if (!(v & pianohw::kCbcrClkEnable) && did.back() != "gated") did.push_back("gated");
  if ((v & pianohw::kCbcrClkEnable) && did.back() != "clocked") did.push_back("clocked");
  gccWords[off] = v & pianohw::kCbcrClkEnable ? v & ~pianohw::kCbcrClkOff : v | pianohw::kCbcrClkOff;
}
static bool glueClocked()
{
  for (const SleepBranch &b : kSleepBranches)
    if (!(gccWords[b.offset] & pianohw::kCbcrClkEnable)) return false;
  return true;
}
static uint32_t gRefs[2] = {1, 1};
struct Region { uint32_t *va; } gTcsrUsb2{&gRefs[0]}, gTcsrUsb3{&gRefs[1]};
static uint32_t gGlue[64];
struct { uint8_t *va = reinterpret_cast<uint8_t *>(gGlue); } gQs;
template <class T> uint32_t rd32(T *p) { return *reinterpret_cast<uint32_t *>(p); }
template <class T> void wr32(T *p, uint32_t v)
{
  if (reinterpret_cast<uint8_t *>(p) >= gQs.va && reinterpret_cast<uint8_t *>(p) < gQs.va + sizeof gGlue) {
    CHECK(glueClocked());   // a glue write without its clocks resets the SoC
    did.push_back("glue");
  }
  *reinterpret_cast<uint32_t *>(p) = v;
}
static void dsb() {}
static void IODelay(unsigned) {}
static int *gSleepLock;
static void IOLockLock(int *) {}
static void IOLockUnlock(int *) {}
static void IOLockWakeup(int *, uint32_t *, bool) {}
static struct { void note(const char *, ...) {} } gHal;
static struct { uint32_t coldSteps = 1, smmu = 2, wedgeSim = 0; } gArgs;
static UsbSleep gSleep;
enum : uint32_t { kAskNone, kAskOff, kAskOn };
static uint32_t gSleepAsk, gSleepSeq, gSleepDone, gSnpsId;
static uint64_t gWedgeSimAtMs;
static bool gSleepGated;
static uint64_t nowNs() { return 0; }
static bool quiesceDeviceIrq(uint32_t) { return drains; }
static void clearDomainSession() {}
static struct { void clear() {} } gRecovery;
static struct {
  void markWedged(const char *, uint32_t) { did.push_back("wedged"); }
  void abandonSession() {}
  bool sleepDisconnect()
  {
    CHECK(glueClocked());
    did.push_back("halted");
    return halts;
  }
} gGadget;
static bool coldMap() { return true; }
struct ColdHal {};
namespace cold {
constexpr uint32_t kStepBcr = 8;
struct Result {
  int failed = 1;
  uint32_t soft = 0;
  bool rptInit = false, phyInit = false;
  bool ok() const { return !failed; }
};
static uint32_t lastSteps;
static Result coldStart(ColdHal &, uint32_t steps)
{
  lastSteps = steps;
  did.push_back("cold start");
  return startsCold ? Result{0, 0, true, true} : Result{};
}
}  // namespace cold
static bool identityVerify() { return true; }
static bool smmuSetup() { return true; }
static bool takeover(bool coldStart, bool prepared, bool restored)
{
  CHECK(!coldStart && !prepared && restored && glueClocked());
  did.push_back("takeover");
  return takesOver;
}

#include "step.inc"

static void reset()
{
  using namespace pianohw;
  halts = startsCold = takesOver = drains = true;
  gSleep = UsbSleep();
  gSleepDone = gSleepSeq = 0;
  gRefs[0] = gRefs[1] = 1;
  gccWords.clear();
  for (const SleepBranch &b : kSleepBranches) gccWords[b.offset] = kCbcrClkEnable;
  for (const uint32_t gdsc : kSleepGdscs) {
    gccWords[gdsc] = kGdscPwrOn | kGdscRetainFf | kCbcrClkEnable;
    gccWords[gdsc + kGdscCfgOff] = kGdscPowerUpComplete;
  }
  did.assign(1, "awake");
}
static bool ask(uint32_t what)
{
  gSleepAsk = what;
  ++gSleepSeq;
  return sleepStep();
}
using Order = std::vector<std::string>;

int main()
{
  reset();
  CHECK(sleepStep() && did == Order{"awake"});
  for (unsigned n = 1; n <= 2; ++n) {
    did.assign(1, "awake");
    CHECK(!ask(kAskOff) && gSleepDone == gSleepSeq && gSleepGated);
    CHECK(did == (Order{"awake", "halted", "gated"}) && !glueClocked() && !(gRefs[0] & 1) && !(gRefs[1] & 1));
    CHECK(!sleepStep() && did.size() == 3);                            // a kick while asleep touches nothing
    CHECK(!gSleep.qscratchWrite(pianohw::kQsHsPhyCtrl, 7, false));     // the port's word came meanwhile
    CHECK(ask(kAskOn));
    CHECK(did == (Order{"awake", "halted", "gated", "clocked", "cold start", "glue", "takeover"}) && glueClocked());
    CHECK((gRefs[0] & 1) && (gRefs[1] & 1) && gGlue[pianohw::kQsHsPhyCtrl / 4] == 7 && gSleep.wakes() == n && cold::lastSteps == 1);
  }

  reset();
  halts = false;   // a core that does not halt keeps its clocks
  CHECK(!ask(kAskOff) && !gSleepGated && gSleepDone == gSleepSeq && glueClocked() && did == (Order{"awake", "halted"}));
  CHECK(ask(kAskOn) && did.back() == "takeover");

  for (bool *part : {&startsCold, &takesOver}) {   // a restore that fails: the core is left alone, and the next wake restores it
    reset();
    CHECK(!ask(kAskOff));
    *part = false;
    CHECK(!ask(kAskOn) && !sleepStep() && !gSleep.coreUsable());
    *part = true;
    CHECK(glueClocked() && !ask(kAskOff) && gSleepGated && !glueClocked());   // no USB clock runs through the next sleep
    CHECK(ask(kAskOn) && did.back() == "takeover");
  }

  reset();
  drains = false;   // an interrupt handler that does not end: nothing was done, and the sleep is refused
  CHECK(ask(kAskOff) && gSleepDone != gSleepSeq && glueClocked() && did == Order{"awake"});

  reset();
  CHECK(!ask(kAskOff));
  gccWords[pianohw::kGccUsb30Gdsc + pianohw::kGdscCfgOff] = 0;   // the domain lost its state in the sleep
  CHECK(!ask(kAskOn) && did.back() != "takeover");               // and does not come back
  gccWords[pianohw::kGccUsb30Gdsc + pianohw::kGdscCfgOff] = pianohw::kGdscPowerUpComplete;
  CHECK(!ask(kAskOff) && ask(kAskOn));
  std::printf("sleep_step_host: %d failure(s)\n", failures);
  return failures != 0;
}
