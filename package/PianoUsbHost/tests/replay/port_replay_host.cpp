// SPDX-License-Identifier: GPL-2.0-or-later
// The whole port, replayed: PianoUsbHost.cpp itself, on a stand-in kernel (Kernel.h) and board (ReplayWorld.h). Each scenario is a
// boot of its own: docks with a display, USB 3 and power; a busy gadget; role swaps and lane changes on one cable; an unplug during a
// transfer and a stack that does not let go; sleep and wake; interrupt source 0. REPLAY_LOG=1 prints the driver's lines.
#include "Kernel.h"
#include <sys/wait.h>
#include <unistd.h>
#include "../BoardModel.h"
#include "../../PianoUsbHost.cpp"
#include "ReplayWorld.h"

namespace {

PianoUsbHost *gHost;
constexpr uint8_t kUfp = 2, kDfp = 1, kUsb = 1, kAlt = 2, kPd = 3;
constexpr bool kDockPowers = false, kWeSource = true;

void boot()
{
  sim::boot();
  sim::interrupts = takeInterrupts;
  gUsb = new PianoDwc3;
  CHECK(gUsb->line.attach());
  gUsb->registerService();
  (new AppleUSBHostResources)->registerService();
  piano_port_display(Display::pass, &gDisplay);
  gHost = new PianoUsbHost;
  auto *expert = new IOPlatformExpertDevice;
  SInt32 score = 0;
  CHECK(gHost->probe(expert, &score) && gHost->start(expert));
  CHECK(gUsb->powerChildren.size() == 1);
  IOSleep(50);
  gPower.status(false);
  IOSleep(50);
}
bool hosting() { return PianoXhciHost::live && PianoXhciHost::live->enumerated; }
bool gadget() { return gUsb->state == pianousb::kHoDevice; }
bool says(const char *what) { return strstr(gHost->text("piano-usbhost-port"), what); }
// A dock with a display on two lanes, USB 3 on the other two, and its own supply.
void plugDock(uint8_t orientation = 0)
{
  gPlugged.device = gPlugged.superSpeed = true;
  gBoard.reverse = orientation;
  CHECK(gPower.notify(kMuxUsb3Dp, orientation, 4, true));
  gPower.status(true, kUfp, kUsb | kAlt, kDockPowers, kPd);
}
void unplug()
{
  gPlugged.device = false;
  gBoard.core.portsc[0] = gBoard.core.portsc[1] = kPortPp;
  CHECK(gPower.notify(kMuxNone));
  gPower.status(false);
}
void backToGadget()
{
  CHECK(sim::until([] { return gadget() && !PianoXhciHost::live && !gDisplay.on; }, 8000));
  CHECK(gBoard.sbu() == dio4485::Aux::off && !gBoard.usb3Up() && !gLineHigh);
  CHECK(gBoard.repeater().regs[kRepForceEn5] == 0x23 && gBoard.repeater().regs[kRepForceVal5] == 0x95);
  CHECK(!sm8750_gcc_vote_owner && gBoard.core.violations.empty());
}

// The display, USB 3 and the dock's supply at once, for as long as the dock is there, at the cost of a look every ten minutes.
void dock(uint8_t orientation)
{
  boot();
  plugDock(orientation);
  CHECK(sim::until([] { return hosting() && gDisplay.trained; }, 5000));
  CHECK(gDisplay.alive() && gDisplay.lanes == 2 && gBoard.usb3Up() && gBoard.phyReverse() == bool(orientation));
  CHECK(gBoard.core.portsc[1] & kPortPed);   // the SuperSpeed root port
  CHECK(says("we sink") && says("USB 3 host") && says("pin D"));
  // A dock supplies VBUS: the nub publishes a self-powered dock's budget (1500 mA at SuperSpeed, 2100 mA per port), U1/U2 init
  // disabled and a non-built-in root port.
  CHECK(PianoXhciHost::nubAvailable == 1500 && PianoXhciHost::nubExtra == 600 && PianoXhciHost::nubMax == 2100 &&
        PianoXhciHost::nubU1 == 1 && PianoXhciHost::nubU2 == 1 && PianoXhciHost::nubBuiltIn);
  CHECK(gPower.worstAnswerUs < 100000);
  const unsigned passes = gDisplay.passes, entries = gSpiEntries;
  IOSleep(3 * 3600 * 1000);
  CHECK(hosting() && gDisplay.alive() && PianoXhciHost::starts == 1 && gUsb->releases == 1);
  CHECK(gDisplay.passes - passes <= 18 && gSpiEntries == entries);
  unplug();
  backToGadget();
  CHECK(strstr(gHost->text("piano-usbhost-last-loan"), "END unplug; RETURN device"));
}
void dockNormal() { dock(0); }
void dockReverse() { dock(1); }

// The gadget is in the middle of transfers it does not stop: the display does not wait for it, and the host follows without a replug.
void busyGadget()
{
  boot();
  gUsb->busyUntil = sim::us + 9000000;
  plugDock();
  CHECK(sim::until([] { return gDisplay.trained; }, 5000) && !hosting() && gadget() && gUsb->gadgetRuns == 1);
  CHECK(sim::until(hosting, 12000));
  CHECK(gUsb->releases == 1 && gDisplay.trained == 1 && gDisplay.alive());
  unplug();
  backToGadget();
}

// The same cable, the roles swapped and swapped back, with a high-speed partner we source.
void roleSwap()
{
  boot();
  gPlugged.device = true;
  CHECK(gPower.notify(kMuxUsb3, 0));
  gPower.status(true, kUfp, kUsb, kWeSource);
  CHECK(sim::until(hosting, 5000));
  // We source VBUS here on the QMP USB 3 PIPE: the OTG cap (1500 mA) with the 900 mA SuperSpeed tier.
  CHECK(PianoXhciHost::nubAvailable == 900 && PianoXhciHost::nubExtra == 600 && PianoXhciHost::nubMax == 1500 &&
        PianoXhciHost::nubU1 == 1 && PianoXhciHost::nubU2 == 1 && PianoXhciHost::nubBuiltIn);
  for (unsigned i = 1; i <= 3; ++i) {
    gPower.status(true, kDfp, kUsb, kDockPowers);
    CHECK(sim::until([] { return gadget() && !PianoXhciHost::live; }, 8000));
    CHECK(gUsb->gadgetRuns == 1 + i);
    gPower.status(true, kUfp, kUsb, kWeSource);
    CHECK(sim::until(hosting, 5000) && PianoXhciHost::starts == 1 + i);
  }
  unplug();
  backToGadget();
}

// The display takes all four lanes and gives two back, on one cable: USB goes on at high speed beside it.
void laneChange()
{
  boot();
  plugDock();
  CHECK(sim::until([] { return hosting() && gDisplay.trained == 1; }, 5000));
  CHECK(gPower.notify(kMuxDp4, 0, 3, true));
  gPower.status(true, kUfp, kUsb | kAlt, kDockPowers, kPd);
  CHECK(sim::until([] { return hosting() && gDisplay.trained == 2; }, 8000));
  CHECK(gDisplay.alive() && gDisplay.lanes == 4 && gBoard.phyMode() == kPhyModeDp && !gBoard.usb3Up());
  CHECK((gBoard.core.portsc[0] & kPortPed) && says("high-speed host"));
  CHECK(gPower.notify(kMuxUsb3Dp, 0, 4, true));
  gPower.status(true, kUfp, kUsb | kAlt, kDockPowers, kPd);
  CHECK(sim::until([] { return hosting() && gDisplay.trained == 3; }, 8000) && gDisplay.alive() && gDisplay.lanes == 2);
  unplug();
  backToGadget();
}

// Pulled during a transfer: Apple's stack takes three seconds to let go, its commands still complete, and the firmware is answered all along.
void unplugInTransfer()
{
  boot();
  plugDock();
  CHECK(sim::until([] { return hosting() && gDisplay.trained; }, 5000));
  gPlugged.transferring = true;
  gPlugged.stopMs = 3000;
  const unsigned completions = PianoXhciHost::completions;
  gPower.worstAnswerUs = 0;
  unplug();
  IOSleep(500);
  CHECK(PianoXhciHost::live && !gadget());
  gPlugged = {.device = true, .superSpeed = true};   // the dock again, on the other side, while the stack still stops
  gBoard.reverse = true;
  CHECK(gPower.notify(kMuxUsb3Dp, 1, 4, true));
  CHECK(gPower.worstAnswerUs < 60000);
  gPower.status(true, kUfp, kUsb | kAlt, kDockPowers, kPd);
  CHECK(sim::until([] { return PianoXhciHost::starts == 2 && hosting() && gDisplay.trained == 2; }, 10000));
  CHECK(PianoXhciHost::completions >= completions + 3 && !PianoXhciHost::stuckCommands);
  CHECK(gBoard.usb3Up() && gBoard.phyReverse() && gDisplay.alive());
  unplug();
  backToGadget();
}

// The installed line on the tablet: level 4 (piano-usbhost absent, default 4), USB level 2, no explicit handoff, smmu or back,
// and the old piano-usbhost-* selectors that the port's one owner no longer reads. A UFP peripheral still gets host mode and
// the Mac (DFP) still comes back to PianoDwc3.
void installedDefaults()
{
  gBootArgs = {{"piano-usbhost-a2", 1}, {"piano-usbhost-qmp-init", 1}, {"piano-usbhost-repeater", 1},
               {"piano-usbhost-sinkhost", 1}, {"piano-usbhost-strict-gate", 1}, {"piano-usbhost-teardown-v2", 1}};
  boot();
  gPlugged.device = true;
  CHECK(gPower.notify(kMuxUsb3, 0));
  gPower.status(true, kUfp, kUsb, kWeSource);
  CHECK(sim::until(hosting, 5000) && says("we source") && says("host"));
  unplug();
  backToGadget();
  // The Mac: DFP, we sink, USB flag; the controller stays PianoDwc3's (no host session on a computer).
  CHECK(gPower.notify(kMuxUsb3, 0));
  gPower.status(true, kDfp, kUsb, kDockPowers);
  IOSleep(1500);
  CHECK(gadget() && !PianoXhciHost::live);
  gPower.status(false);
}

// A stack that keeps its devices: the controller is taken from it, the gadget runs, and no session starts on the old one's nub.
void stackHangs()
{
  boot();
  plugDock();
  CHECK(sim::until([] { return hosting() && gDisplay.trained; }, 5000));
  gPlugged.stopMs = 12000;
  unplug();
  CHECK(sim::until(gadget, 5600));
  CHECK(PianoXhciHost::live);
  plugDock();
  CHECK(sim::until([] { return gDisplay.trained == 2; }, 1000));
  IOSleep(4000);
  CHECK(gadget() && PianoXhciHost::starts == 1);
  gPlugged.stopMs = 20;
  CHECK(sim::until([] { return PianoXhciHost::starts == 2 && hosting(); }, 12000) && gDisplay.alive());
  unplug();
  backToGadget();
}

// Sleep with the dock on: the display lets go of the PHY before the system goes on, nothing touches it meanwhile, and the session is the
// same one after the wake.
void sleepAndWake()
{
  boot();
  plugDock();
  CHECK(sim::until([] { return hosting() && gDisplay.trained; }, 5000));
  for (unsigned i = 1; i <= 3; ++i) {
    gHost->acknowledged = false;
    const IOReturn worst = gHost->setPowerState(pianopower::kOff, gHost);
    CHECK(worst > 0 && sim::until([] { return gHost->acknowledged; }, uint64_t(worst) / 1000));
    CHECK(!gDisplay.on && !gDisplay.awake);
    const unsigned stores = gBoard.phyStores, passes = gDisplay.passes;
    IOSleep(8 * 60 * 1000);
    CHECK(gBoard.phyStores == stores && gDisplay.passes == passes);
    CHECK(gHost->setPowerState(pianopower::kOn, gHost) == kIOPMAckImplied);
    CHECK(sim::until([&] { return gDisplay.trained == 1 + i; }, 1000) && gDisplay.alive());
    CHECK(hosting() && PianoXhciHost::starts == 1 && gUsb->releases == 1 && gBoard.usb3Up());
    CHECK(PianoXhciHost::live->command());
  }
  // Pulled while asleep: the gadget is back once the system is.
  gHost->acknowledged = false;
  CHECK(gHost->setPowerState(pianopower::kOff, gHost) > 0 && sim::until([] { return gHost->acknowledged; }, 1000));
  unplug();
  CHECK(gHost->setPowerState(pianopower::kOn, gHost) == kIOPMAckImplied);
  backToGadget();
}

// Sleep in the middle of a session's start: the answer comes when it stands, inside what the power tree was told.
void sleepDuringStart()
{
  boot();
  plugDock();
  CHECK(sim::until([] { return PianoXhciHost::live; }, 2000) && !hosting());
  gHost->acknowledged = false;
  const IOReturn worst = gHost->setPowerState(pianopower::kOff, gHost);
  CHECK(sim::until([] { return gHost->acknowledged; }, uint64_t(worst) / 1000) && !gDisplay.on);
  CHECK(gHost->setPowerState(pianopower::kOn, gHost) == kIOPMAckImplied);
  CHECK(sim::until([] { return hosting() && gDisplay.alive(); }, 5000) && PianoXhciHost::starts == 1);
  unplug();
  backToGadget();
}

// After a system wake the controller can take longer than a second to leave halted behind the display's transition: the host
// session waits for it rather than failing the connection (Snapdragon8Elite-Hackintosh USB-001: 5 s).
void slowStart()
{
  gPlugged.appleStartMs = 2500;
  boot();
  gPlugged.device = gPlugged.superSpeed = true;
  CHECK(gPower.notify(kMuxUsb3, 0));
  gPower.status(true, kUfp, kUsb, kWeSource);
  CHECK(sim::until(hosting, 12000));
  unplug();
  backToGadget();
  gPlugged.appleStartMs = 150;
}

// Interrupt source 0 through its registrations, each completion delivered by the line; then a level nothing takes away: the line goes off
// for good and the source is polled, so the device goes on.
void interruptZero()
{
  boot();
  plugDock();
  CHECK(sim::until(hosting, 5000));
  const unsigned entries = gSpiEntries;
  for (unsigned i = 0; i < 1000; ++i) CHECK(PianoXhciHost::live->command());
  CHECK(gSpiEntries == entries + 1000 && !gNubIrq.polls && !gNubIrq.stormed);
  gLineStuck = true;
  CHECK(PianoXhciHost::live->command());
  sim::interrupts();
  IOSleep(20);
  CHECK(gNubIrq.stormed && !gSpiEnabled);
  gLineStuck = false;
  for (unsigned i = 0; i < 100; ++i) CHECK(PianoXhciHost::live->command());
  CHECK(gNubIrq.polls >= 100);
  unplug();
  backToGadget();
}

// The firmware is answered whatever the switch does: its port state machine stands until then.
void switchFails()
{
  boot();
  gBoard.nack = true;
  gPlugged.device = true;
  CHECK(!gPower.notify(kMuxUsb3Dp, 0, 4, false) && gPower.worstAnswerUs < 100000);
  gPower.status(true, kUfp, kUsb | kAlt, kDockPowers, kPd);
  CHECK(sim::until(hosting, 5000));
  gBoard.nack = false;
  unplug();
  backToGadget();
}

// Plugged in before the driver ran: no notification comes, the status alone and the orientation line are enough.
void pluggedAtBoot()
{
  gPlugged.device = gPlugged.superSpeed = true;
  gBoard.reverse = true;
  boot();
  gPower.status(true, kUfp, kUsb, kWeSource);
  CHECK(sim::until(hosting, 5000) && gBoard.usb3Up() && gBoard.phyReverse());
  unplug();
  backToGadget();
}

const struct {
  const char *name;
  void (*run)();
} kScenarios[] = {{"dock", dockNormal}, {"dock, reverse", dockReverse}, {"busy gadget", busyGadget}, {"role swap", roleSwap},
                  {"lane change", laneChange}, {"unplug in a transfer", unplugInTransfer},
                  {"installed default args", installedDefaults}, {"stack hangs", stackHangs},
                  {"sleep and wake", sleepAndWake}, {"sleep during a start", sleepDuringStart}, {"interrupt 0", interruptZero},
                  {"slow Apple start", slowStart}, {"switch fails", switchFails}, {"plugged at boot", pluggedAtBoot}};

}  // namespace

int main(int argc, char **argv)
{
  unsigned failed = 0, count = 0;
  for (const auto &s : kScenarios) {
    if (argc > 1 && strcmp(argv[1], s.name)) continue;
    ++count;
    std::fflush(nullptr);
    const pid_t child = fork();
    if (!child) {
      s.run();
      std::fflush(nullptr);
      _exit(0);
    }
    int status = 0;
    waitpid(child, &status, 0);
    std::printf("%s: %s\n", s.name, status ? "FAILED" : "ok");
    failed += status != 0;
  }
  std::printf("port-replay: %u scenarios, %u failed\n", count, failed);
  return failed != 0 || !count;
}
