// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoPower's debounceExternal(), plugAtSleepEntry() and wakeOnPlug() with its SleepHandover and AcDebounce.c, against a model of
// the root domain. Built by plug_at_entry_host.py, which cuts the functions out of the driver.
#include "AcDebounce.h"
#include "WakeOnPlug.h"
#include <initializer_list>
#include <cstdint>
#include <cstdio>

typedef int IOReturn;
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnNotReady = int(0xe00002d8);

static int cancels, lights, lidNow, displayNow;
static bool windowOpen;
static uint64_t clockMs;
static int gWakeOnPlug = 1;

struct IOPMrootDomain { void requestUserActive(void *, const char *) { ++lights; } };
static IOPMrootDomain root;
static IOPMrootDomain *getPMRootDomain() { return &root; }
static uint64_t nowMs() { return clockMs; }
static uint64_t sessionTimeMs() { return clockMs; }
template <typename... A> static void note(const char *, A...) {}

namespace pianopower {
[[maybe_unused]] static IOReturn cancelSystemSleep(const char *, const char *)
{
  if (!windowOpen) return kIOReturnNotReady;
  ++cancels;
  return kIOReturnSuccess;
}
}
namespace pianodark {
struct Block { int dark; };
static bool valid(const Block *) { return true; }
static int load(int v) { return v; }
}
static struct { bool psAcDebounce = true; } gArgs;
struct PackReading { bool full = false; int socPct = 50; };
constexpr int kTimeUnknown = 65535;
struct BatteryValues {
  bool external = false, externalKnown = true, chargeCapable = false, acHeld = false, charging = false, full = false;
  bool known = true, clamped = false;
  unsigned percent = 50;
  int timeToEmpty = 0, timeRemaining = 0;
};

#include "handover.inc"

struct PianoPower {
  SleepHandover fHandover;
  struct { bool quiet = false; } fSleepReports;
  struct { pianodark::Block b{0}; pianodark::Block *block() { b.dark = displayNow; return &b; } } fDark;
  pianopower::WopState fWop;
  PianoAcDebounce fAcDebounce{};
  uint32_t fAcRecheckDue = 0;
  bool fPolicyOn = true, fShutdownSeen = false, fWopAttachedBeforeSleep = false, fWopDisplayLogged = false;
  uint32_t fShutdownAsk = 0;
  int coverHall() { return lidNow; }
  void debounceExternal(BatteryValues &v, const PackReading &published, int gone, uint64_t t);
  void wakeOnPlug(int edge);
#include "declare.inc"

  void publish(bool external, int gone = PIANO_AC_GONE_NONE)
  {
    BatteryValues v;
    v.external = external;
    debounceExternal(v, PackReading{}, gone, clockMs / 1000);
  }
  // setPowerState's request, then the worker's first pass of the handover (stepPolicy)
  void sleep(bool attached)
  {
    fHandover.request(true);
    windowOpen = true;
    fHandover.update(fHandover.snapshot(), clockMs);
    fWopAttachedBeforeSleep = attached;
    fSleepReports.quiet = fHandover.takeAck(true, clockMs);
  }
  void wake()
  {
    windowOpen = false;
    fHandover.request(false);
    fHandover.update(fHandover.snapshot(), clockMs);
    fSleepReports.quiet = false;
  }
};

#include "methods.inc"

static int checks, failures;
static void check(bool ok, const char *what)
{
  ++checks;
  if (!ok) { ++failures; std::printf("FAIL: %s\n", what); }
}
static void fresh(PianoPower &p, bool external)
{
  cancels = lights = 0;
  lidNow = -1;
  displayNow = 1;
  gWakeOnPlug = 1;
  clockMs = 7878000;
  p.publish(external, PIANO_AC_GONE_UCSI);
}

int main()
{
  using namespace pianopower;
  {
    // Measured on a tablet, 2026-12-30: unplugged at 7878 s, asleep at 7884 s, plugged in at 7886 s before the freeze.
    PianoPower p;
    fresh(p, true);
    p.publish(false, PIANO_AC_GONE_UCSI);
    clockMs = 7884000;
    p.sleep(false);
    clockMs = 7886000;
    p.publish(true);
    check(cancels == 1, "the plug after the handover's acknowledgement cancels the sleep");
    p.wakeOnPlug(kWopEdgePlan);
    p.wakeOnPlug(kWopEdgeSource);
    check(cancels == 1, "one plug, three edges, one cancel");
    check(lights == 0, "no display request while the system goes down: the cancelled sleep is a full wake");
    p.wake();
    clockMs += 60000;
    p.sleep(true);
    p.publish(true);
    p.wakeOnPlug(kWopEdgeSource);
    p.wakeOnPlug(kWopEdgePlan);
    check(cancels == 1, "the next sleep, on power, goes on: no loop");
  }
  for (int edge : {int(kWopEdgeSource), int(kWopEdgePlan)}) {
    PianoPower p;
    fresh(p, false);
    p.sleep(false);
    p.wakeOnPlug(edge);
    check(cancels == 1, "either attach edge alone cancels");
    p.wake();
    p.sleep(false);
    p.wakeOnPlug(edge);
    check(cancels == 2, "a plug at a later sleep's entry counts again");
  }
  {
    PianoPower p;
    fresh(p, true);
    p.sleep(true);
    p.publish(false, PIANO_AC_GONE_UCSI);
    check(cancels == 0, "an unplug does not cancel");
  }
  {
    PianoPower p;
    fresh(p, false);
    lidNow = 0;
    p.sleep(false);
    p.publish(true);
    check(cancels == 0, "the cover is closed: the sleep goes on");
  }
  {
    PianoPower p;
    fresh(p, false);
    gWakeOnPlug = 0;
    p.sleep(false);
    p.publish(true);
    check(cancels == 0, "wake-on-plug off: the sleep goes on");
  }
  {
    PianoPower p;
    fresh(p, false);
    p.sleep(false);
    p.fShutdownSeen = true;
    p.publish(true);
    check(cancels == 0, "a shutdown is not stopped by a cable");
  }
  {
    PianoPower p;
    fresh(p, false);
    p.publish(true);
    p.wakeOnPlug(kWopEdgeSource);
    check(cancels == 0 && lights == 1, "awake: the display request as before, no sleep to cancel");
  }
  std::printf("plug_at_entry_host: %d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
