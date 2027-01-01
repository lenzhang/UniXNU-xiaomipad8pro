// SPDX-License-Identifier: GPL-2.0-or-later
// The VBUS/session override against the USB-C port, with PianoDwc3.cpp's own followPort() and takeoverSession() (port.inc, cut out by
// test_usbc_port.py), UsbCold.h's link watch and PianoUsbHost's session rules (PortRole.h) on a model of the port: the override is the D+
// pull-up, and the pull-up feeds a partner without its own power, which the port then never sees (vSafe0V); UCSI says what the port sees.
// A stick must get host mode after a cold start with an empty port, a wake, the link watch's cold starts, a computer and a charger
// unplugged; the computer on the port must get the device session in every case, also when UCSI never answers.
// One line per case, "ok" or "FAIL": the Python side wants all ok here, and the known ones failing with the old behaviour put back.
#include <new>
#include "Dwc3FakeHal.h"
#include "PortRole.h"
#include "UsbCold.h"
#include "UsbcPresence.h"

namespace {
using namespace pianousb;
using namespace pianousb::dwc3;

struct Hal : test::FakeHal {
  uint64_t ms = 1000;
  uint64_t nowUs() { return ms * 1000; }
  void note(const char *, ...) {}
} gHal;
Gadget<Hal> gGadget;
struct { void clear() {} } gRecovery;
UsbcFollow gFollow;
UsbcPort gWord{};
bool gPublished = true, gOverride = false;
unsigned gWrites = 0;

uint64_t nowNs() { return gHal.ms * 1000000; }
void note(const char *, ...) {}
bool sessionValid(bool on)
{
  gOverride = on;
  ++gWrites;
  return true;
}
bool portWord(uint32_t *word)
{
  *word = gPublished ? gWord.read() : 0;
  return gPublished;
}
#include "port.inc"

enum class Partner { none, stick, computer, charger };

struct Tablet {
  Partner partner = Partner::none;
  bool ucsi = true, asleep = false, ok = true;
  uint32_t status = UsbcPresence::kUnknown;   // what UCSI last said
  cold::Watch watch;
  pianousbhost::PortSession host;

  // The port's own view: a partner without power is there only while nothing feeds its VBUS, or once it has the port's 5 V.
  bool seesPartner = false;
  void port()
  {
    if (partner == Partner::none) seesPartner = false;
    else if (partner != Partner::stick || !gOverride) seesPartner = true;
  }
  void publish()
  {
    const unsigned type = !seesPartner ? 0 : partner == Partner::stick ? 2 : 1;
    gWord.publish(UsbcPresence::next(gWord.read(), ucsi, seesPartner, type), [](volatile uint32_t *) {});
  }
  void takeover()
  {
    gGadget.bind(&gHal, 2, 0x4d55, 0, true);
    uint32_t waited = 0;
    if (!gGadget.halt(100) || !gGadget.softReset(true, &waited) || !gGadget.init()) ok = false;
    (void)takeoverSession();
    if (!gGadget.run(10)) ok = false;
  }
  void boot(uint32_t word)
  {
    gHal.~Hal();
    new (&gHal) Hal;
    gGadget = Gadget<Hal>{};
    gFollow = UsbcFollow{};
    gWord = UsbcPort{word, nullptr};
    gPublished = true;
    gWrites = 0;
    gOverride = true;   // as ABL leaves it
    takeover();
    watch.arm(15000, gHal.ms);
  }
  // 100 ms steps of the port, UCSI, the USB thread and the port's thread.
  void run(uint32_t ms)
  {
    for (uint32_t t = 0; t < ms; t += 100) {
      gHal.ms += 100;
      port();
      publish();
      if (!asleep && !host.hosting) {
        followPort(true);
        if (watch.step(gHal.ms, hostThere(), gFollow.session()) == cold::WatchDo::coldStart) {
          ++watch.colds;
          takeover();
          watch.restarted(gHal.ms);
        }
      }
      const pianoucsi::ConnectorStatus s{.partnerType = uint8_t(partner == Partner::stick ? 2 : 1), .connected = seesPartner};
      const uint32_t word = gWord.read();
      const auto step = asleep ? pianousbhost::PortSession::Step::none : host.step(ucsi ? &s : nullptr, &word, gHal.ms);
      if (step == pianousbhost::PortSession::Step::stop) takeover();
      if (step != pianousbhost::PortSession::Step::none) host.done(step, true);
      if (host.hosting) gOverride = false;   // XhciHost.h's host role
    }
  }
  void sleep(uint32_t ms)
  {
    asleep = true;
    gHal.ms += ms / 1000;   // the kernel's uptime stands still; a little of it passes on the way down and up
    asleep = false;
    takeover();
  }
  bool hostThere() const { return gGadget.stats.resets || gGadget.stats.connects; }
  // The computer enumerates the device (the link ON, configured) where the core sees a session.
  void enumerate()
  {
    if (!gOverride || partner != Partner::computer) return;
    gHal.regs[DSTS] = SPEED_HS;
    gHal.devEvent(DEVT_RESET);
    gHal.devEvent(DEVT_CONNECT_DONE);
    gGadget.poll();
    control(5, 7);
    control(9, 1);
  }
  // SET_ADDRESS, SET_CONFIGURATION: a request without data.
  void control(uint8_t request, uint16_t value)
  {
    gHal.complete(0, test::setupBytes(0, request, value, 0, 0));
    gHal.epEvent(1, EPT_XFER_NOT_READY, EP0_NOTREADY_STATUS);
    gGadget.poll();
    gHal.complete(1);
    gGadget.poll();
  }
  void unplug()
  {
    partner = Partner::none;
    gHal.regs[DSTS] = 3u << 18;   // no SOFs: the link suspends
    gHal.devEvent(DEVT_LINK_CHANGE, 3);
    gGadget.poll();
  }
};

bool gAll = true;
void verdict(const char *name, bool ok)
{
  std::printf("%s %s\n", ok ? "ok  " : "FAIL", name);
  gAll &= ok;
}

// The pull-up is off on the empty port, a stick plugged in now has the port's attention and host mode within 5 s, and after it is gone a
// computer finds the device side.
bool stickThenComputer(Tablet &t)
{
  const bool off = !gOverride;
  t.partner = Partner::stick;
  t.run(5000);
  const bool hosting = t.seesPartner && t.host.hosting;
  t.unplug();
  t.run(1000);
  const bool back = !gOverride && !t.host.hosting;
  t.partner = Partner::computer;
  t.run(1000);
  return off && hosting && back && gOverride && t.ok;
}

constexpr uint32_t kReadEmpty = 1u << 2 | UsbcPresence::kEmpty;

void stickCases()
{
  {
    Tablet t;
    t.boot(kReadEmpty);   // UCSI read the port before the takeover
    t.run(5000);
    verdict("stick: cold start with an empty port", stickThenComputer(t));
  }
  {
    Tablet t;
    t.boot(0);   // UCSI reads the port after the takeover
    const bool early = gOverride;
    t.run(5000);
    verdict("stick: empty port read after the takeover", early && stickThenComputer(t));
  }
  {
    Tablet t;
    t.boot(0);
    t.run(3000);
    t.sleep(600000);
    t.run(1000);
    verdict("stick: after a wake", stickThenComputer(t));
  }
  {
    Tablet t;
    t.boot(0);
    t.run(200000);
    verdict("stick: after the link watch's cold starts", stickThenComputer(t));
    verdict("link watch: no cold start on an empty port", !t.watch.colds);
  }
  {
    Tablet t;
    t.partner = Partner::computer;
    t.boot(0);
    t.run(2000);
    t.enumerate();
    const bool live = gGadget.sessionLive();
    t.run(2000);
    t.unplug();
    t.run(1000);
    verdict("stick: after a computer was unplugged", live && stickThenComputer(t));
  }
  {
    Tablet t;
    t.partner = Partner::charger;
    t.boot(0);
    t.run(3000);
    const bool on = gOverride;
    t.unplug();
    t.run(1000);
    verdict("stick: after a charger was unplugged", on && stickThenComputer(t));
  }
  {
    Tablet t;
    t.boot(0);
    t.partner = Partner::stick;   // in the port before the system started
    t.run(5000);
    verdict("stick: in the port at the start", t.host.hosting);
  }
}

void computerCases()
{
  {
    Tablet t;
    t.partner = Partner::computer;
    t.ucsi = false;
    t.boot(0);
    bool always = gOverride;
    for (unsigned i = 0; i < 300; ++i) {
      t.run(100);
      always &= gOverride;
    }
    verdict("computer: UCSI never answers", always);
    gPublished = false;   // no PianoUsbHost: the maintenance system without it
    t.takeover();
    t.run(1000);
    verdict("computer: nobody publishes the port", gOverride);
  }
  {
    Tablet t;
    t.boot(kReadEmpty);
    t.run(1000);
    const bool off = !gOverride;
    t.ucsi = false;   // the DSP is gone, then the computer comes
    t.partner = Partner::computer;
    t.run(14000);
    const bool waits = !gOverride && gFollow.dueUs();
    t.run(2000);
    verdict("computer: UCSI gone on an empty port, 15 s", off && waits && gOverride && !gFollow.dueUs());
  }
  {
    Tablet t;
    t.partner = Partner::stick;
    t.boot(3);
    t.run(3000);
    const bool hosting = t.host.hosting;
    t.unplug();
    t.run(100);
    t.partner = Partner::stick;
    t.host.barred = true;
    gWord.word = (gWord.word & ~3u) | UsbcPresence::kPeripheral;
    followPort(true);
    t.ucsi = false;
    t.partner = Partner::computer;
    t.run(16000);
    verdict("computer: UCSI gone after a peripheral, 15 s", hosting && gOverride);
  }
  {
    Tablet t;
    t.boot(0);
    t.run(3000);
    t.partner = Partner::computer;   // plugged in during the sleep
    t.sleep(600000);
    t.run(500);
    verdict("computer: plugged in during a sleep", gOverride);
    t.sleep(600000);
    verdict("computer: on the port across a sleep", gOverride);
  }
  {
    Tablet t;
    t.partner = Partner::computer;
    t.boot(0);
    t.run(1000);
    t.enumerate();
    const unsigned writes = gWrites;
    bool kept = gGadget.sessionLive();
    for (const uint32_t state : {UsbcPresence::kEmpty, UsbcPresence::kPeripheral, UsbcPresence::kUnknown}) {
      gWord.word = 9u << 2 | state;   // UCSI is wrong: the host drives the bus
      for (unsigned i = 0; i < 400; ++i) {
        gHal.ms += 100;
        followPort(true);
      }
      kept &= gOverride && gWrites == writes;
    }
    verdict("computer: a wrong status while it drives the bus", kept);
  }
  {
    Tablet t;
    t.partner = Partner::computer;
    t.boot(0);
    t.run(50000);   // it never resets the bus: the inherited state was not right after all
    verdict("link watch: a silent computer still gets its cold starts", t.watch.colds == 2 && gOverride);
  }
  {
    gFollow = UsbcFollow{};
    gFollow.enabled = false;   // piano-usb-ucsi-detach=0
    gWord.word = kReadEmpty;
    (void)takeoverSession();
    followPort(true);
    verdict("piano-usb-ucsi-detach=0: always on", gOverride && gFollow.session());
  }
}
}  // namespace

int main()
{
  stickCases();
  computerCases();
  return gAll ? 0 : 1;
}
