// SPDX-License-Identifier: GPL-2.0-or-later
// What surrounds PianoUsbHost.cpp in the port's replay: the board (BoardModel.h) behind its mappings, PianoPower with the DSP's
// firmware, PianoDwc3 with the gadget and the real hand-off words and completion line, Apple's xHCI driver with an interrupt-driven
// device, and an external display on the shared PHY. Stand-ins for the tests only; each aborts on what its real one would not survive.
#pragma once

// ------------------------------------------------------------------------------------------------------------- the board and its line
boardmodel::Board gBoard;
void (*gSpiHandler)(void *);
void *gSpiContext;
bool gSpiEnabled, gLineHigh, gLineStuck;   // gLineStuck: a level nothing takes away
unsigned gSpiEntries;

uint32_t rd32(uintptr_t a)
{
  gBoard.us = sim::us;
  return gBoard.rd(a - kMapped);
}
void wr32(uintptr_t a, uint32_t v)
{
  gBoard.us = sim::us;
  gBoard.wr(a - kMapped, v);
}
extern "C" IOReturn armcpu_spi_attach(uint32_t, bool, void (*handler)(void *), void *context, uint32_t *readback, uint64_t *)
{
  gSpiHandler = handler;
  gSpiContext = context;
  gSpiEnabled = true;
  *readback = 3;
  return kIOReturnSuccess;
}
extern "C" IOReturn armcpu_spi_mask(uint32_t, bool masked)
{
  gSpiEnabled = !masked;
  return kIOReturnSuccess;
}
extern "C" uint64_t armcpu_spi_count(uint32_t) { return gSpiEntries; }
void takeInterrupts()
{
  if (sim::inInterrupt || sim::masked || sim::self->spinlocks) return;
  for (unsigned n = 0; gSpiEnabled && (gLineHigh || gLineStuck) && n < 100000; ++n) {
    sim::inInterrupt = sim::masked = true;
    ++gSpiEntries;
    sim::us += 2;
    gSpiHandler(gSpiContext);
    sim::inInterrupt = sim::masked = false;
  }
}
extern "C" {
volatile uint32_t sm8750_gcc_vote_owner;
PianoSpmiWords piano_spmi_words;
unsigned gHaltStage;
void piano_halt_stage(unsigned event) { gHaltStage = event; }
}

// --------------------------------------------------------------------------------------------------- PianoPower and the DSP's firmware
struct Power {
  const PianoPortClient *client = nullptr;
  void (*watch)() = nullptr;
  PianoUsbcObservation seen = {};
  uint32_t sequence = 0, claimed = 0;
  bool routed = false;
  uint64_t worstAnswerUs = 0;

  // One notification, as PianoPower's thread hands it on. The firmware's port state machine stands until its answer; true: the switch
  // was set when it came.
  bool notify(uint8_t mux, uint8_t orientation = 0xff, uint8_t pin = 0, bool hpd = false, bool irq = false)
  {
    PianoPortEvent e = {.sequence = ++sequence, .length = 32, .data = {}};
    const uint32_t words[3] = {0x800c, 2, 0x16u | (pin ? 0xff01u << 16 : 0)};
    memcpy(e.data, words, sizeof words);
    e.data[13] = orientation;
    e.data[14] = mux;
    e.data[20] = uint8_t(pin | hpd << 6 | irq << 7);
    claimed = 0;
    routed = false;
    seen.host_flags |= PIANO_USBC_HOST_STATUS_HELD;   // the status is read again after it
    const uint64_t at = sim::us;
    client->event(nullptr, &e);
    if (!claimed) return true;
    CHECK(sim::until([&] { return !claimed; }, 20000));
    worstAnswerUs = std::max(worstAnswerUs, sim::us - at);
    return routed;
  }
  // GET_CONNECTOR_STATUS committed.
  void status(bool connected, uint8_t partner = 0, uint8_t flags = 0, bool weSource = false, uint8_t mode = 1)
  {
    const uint32_t word = connected ? uint32_t(mode) << 16 | 1u << 19 | uint32_t(weSource) << 20 | uint32_t(flags) << 21 | uint32_t(partner) << 29 : 0;
    seen.version = PIANO_USBC_OBSERVATION_VERSION;
    seen.owned = seen.ready = seen.valid = 1;
    seen.generation = 1;
    seen.connector = 1;
    seen.status_bytes = 9;
    seen.ucsi_version = 0x200;
    ++seen.seq;
    memcpy(seen.status, &word, 4);
    seen.updated_ms = sim::us / 1000;
    seen.expires_ms = ~0ull;
    seen.host_flags &= ~PIANO_USBC_HOST_STATUS_HELD;
    if (watch) watch();
  }
} gPower;
int piano_port_events(const PianoPortClient *client, void *) { return gPower.client = client, 0; }
void piano_port_route_claim(uint32_t sequence) { gPower.claimed = sequence; }
void piano_port_route_done(uint32_t sequence, int routed)
{
  if (gPower.claimed != sequence) return;
  gPower.claimed = 0;
  gPower.routed = routed;
}
void piano_usbc_observation(PianoUsbcObservation *out) { *out = gPower.seen; }
int piano_usbc_watch_host(void (*wake)()) { return gPower.watch = wake, 0; }

// ------------------------------------------------------------------------------------------------- PianoDwc3: the gadget's side
class PianoDwc3 : public IOService {
  SIM_CLASS(PianoDwc3, IOService)
  uint32_t state = pianousb::kHoDevice;
  uint64_t busyUntil = 0;   // transfers it does not stop before
  unsigned releases = 0, gadgetRuns = 1;
  pianousb::UsbCompletionLine line;

  void device()   // the takeover, on the core as it was given back
  {
    auto &c = gBoard.core;
    CHECK(prtcap(c.gctl) == kPrtcapDevice && !c.running && (c.usbsts & kUsbStsHalted));
    CHECK(line.idle() && !gLineHigh);
    CHECK(!gBoard.usb3Up());
    c.dctl |= kDctlRunStop;
    c.dsts = 0;
    c.stores.clear();
    state = pianousb::kHoDevice;
    ++gadgetRuns;
  }
  IOReturn callPlatformFunction(const char *name, bool, void *p1, void *p2, void *p3, void *) override
  {
    using namespace pianousb;
    if (!strcmp(name, kDomainFunction)) return kIOReturnSuccess;
    if (!strcmp(name, kUsbCompletionIrqFunction)) {
      if (state != kHoReleased || !line.bind(*static_cast<CompletionHandler *>(p1), [] { return true; })) return kIOReturnNotReady;
      *static_cast<UsbCompletionLine **>(p2) = &line;
      return kIOReturnSuccess;
    }
    CHECK(!strcmp(name, kHandoffFunction));
    const auto ask = uint32_t(uintptr_t(p1)), waitMs = uint32_t(uintptr_t(p3));
    if (handoffDecide(state, ask) == HandoffDo::release) {
      const uint64_t end = sim::us + uint64_t(waitMs) * 1000;
      if (busyUntil > end) IOSleep(waitMs);
      else {
        if (busyUntil > sim::us) sim::sleepUs(busyUntil - sim::us);
        IOSleep(20);
        gBoard.core.dctl &= ~kDctlRunStop;
        gBoard.core.dsts = kDstsDevCtrlHlt;
        state = kHoReleased;
        ++releases;
      }
    } else if (handoffDecide(state, ask) == HandoffDo::reclaim) {
      IOSleep(50);
      device();
    }
    *static_cast<uint32_t *>(p2) = state;
    return kIOReturnSuccess;
  }
};
PianoDwc3 *gUsb;

// ------------------------------------------------------------------------------------------- Apple's stack on the nub, and its device
class AppleUSBHostPort : public IOService { SIM_CLASS(AppleUSBHostPort, IOService) };
class IOUSBHostDevice : public IOService { SIM_CLASS(IOUSBHostDevice, IOService) };
class AppleUSBHostResources : public IOService { SIM_CLASS(AppleUSBHostResources, IOService) };

struct Plugged {
  bool device = false, superSpeed = false;   // what is on the connector's data pairs
  bool transferring = false;                 // a transfer the device never answers any more
  unsigned stopMs = 20;                      // how long Apple's stack takes to let its devices go
  unsigned appleStartMs = 150;               // how long Apple's driver takes to leave halted and start the controller
} gPlugged;

class PianoXhciHost : public IOService {
  SIM_CLASS(PianoXhciHost, IOService)
  static inline PianoXhciHost *live;
  static inline unsigned completions, starts, stuckCommands;
  static inline uint32_t nubAvailable = ~0u, nubExtra = ~0u, nubMax = ~0u, nubU1 = ~0u, nubU2 = ~0u;
  static inline bool nubBuiltIn = false;
  bool workLoop = false, stopping = false;
  volatile bool enumerated = false, threadDone = false;
  IOUSBHostDevice *device = nullptr;

  static void filter(OSObject *owner, void *, IOService *nub, int source)   // IOFilterInterruptEventSource's disableInterruptOccurred
  {
    auto *self = static_cast<PianoXhciHost *>(owner);
    if (!gLineHigh) return;   // Apple's filter: nothing of the controller's
    nub->disableInterrupt(source);
    gLineHigh = false;
    self->workLoop = true;
    sim::wake(&self->workLoop);
  }
  // A command, or a transfer, whose completion is an event on the interrupt.
  bool command()
  {
    CHECK(prtcap(gBoard.core.gctl) == kPrtcapHost && gBoard.core.running);
    IOSleep(1);
    workLoop = false;
    gLineHigh = true;
    sim::interrupts();
    if (!sim::until([&] { return workLoop; }, 5000)) {
      ++stuckCommands;
      return false;
    }
    provider->enableInterrupt(0);
    ++completions;
    return true;
  }
  void addToWorkLoop()
  {
    CHECK(provider->registerInterrupt(0, this, filter, nullptr) == kIOReturnSuccess);
    CHECK(provider->enableInterrupt(0) == kIOReturnSuccess);
  }
  void run()
  {
    auto &c = gBoard.core;
    IOSleep(gPlugged.appleStartMs);
    int type = 0;
    CHECK(provider->getInterruptType(0, &type) == kIOReturnSuccess && type == kIOInterruptTypeLevel);
    // The event source registers when it is made, leaves its work loop and joins the controller's.
    CHECK(provider->registerInterrupt(0, this, filter, nullptr) == kIOReturnSuccess);
    CHECK(provider->unregisterInterrupt(0) == kIOReturnSuccess);
    addToWorkLoop();
    c.running = true;
    c.usbcmd = kUsbCmdRun | kUsbCmdInte;
    c.usbsts = 0;
    c.portsc[0] = c.portsc[1] = kPortPp;
    powerState = 1;
    for (unsigned i = 0; i < 2; ++i) {
      auto *port = new AppleUSBHostPort;
      port->setName(i ? "ss-port" : "hs-port");
      port->attach(this);
      port->registerService();
    }
    IOSleep(200);
    enumerate();
    threadDone = true;
  }
  unsigned rootPort() const { return gPlugged.superSpeed && gBoard.usb3Up() ? 1 : 0; }
  void enumerate()
  {
    if (!gPlugged.device || stopping) return;
    auto &c = gBoard.core;
    uint32_t &port = c.portsc[rootPort()];
    port |= kPortCcs;
    IOSleep(30);
    port |= kPortPr;
    IOSleep(50);
    port = (port & ~kPortPr) | kPortPed;
    for (unsigned i = 0; i < 4; ++i) CHECK(command());   // Enable Slot, Address Device, the descriptors
    if (!gBoard.repeater().regs[kRepForceEn5]) CHECK(!"the repeater's clock");
    // The port's hold keeps it On (PortPowerHold.h).
    CHECK(clients.at(rootPort())->powerChildren.size());
    device = new IOUSBHostDevice;
    auto *id = new OSNumber;
    id->value = 0x17ef;
    device->setProperty("idVendor", id);
    device->setProperty("idProduct", id);
    id->release();
    device->attach(clients.at(rootPort()));
    device->registerService();
    enumerated = true;
  }
  bool start(IOService *nub) override
  {
    attach(nub);
    live = this;
    ++starts;
    const auto *policy = OSDynamicCast(OSNumber, nub->getProperty("UsbHostControllerUSB2LPMPolicy"));
    CHECK(policy && policy->value == 0);
    const auto num = [nub](const char *key) {
      const auto *n = OSDynamicCast(OSNumber, nub->getProperty(key));
      return n ? uint32_t(n->value) : ~0u;
    };
    nubAvailable = num("AAPL,current-available");
    nubExtra = num("AAPL,current-extra");
    nubMax = num("AAPL,max-port-current");
    nubU1 = num("u1-init-disable");
    nubU2 = num("u2-init-disable");
    const auto *builtIn = OSDynamicCast(OSData, nub->getProperty("built-in"));
    nubBuiltIn = builtIn && builtIn->getLength() == 1 && static_cast<const uint8_t *>(builtIn->getBytesNoCopy())[0] == 0;
    retain();
    sim::spawn("Apple's xHCI", [this] {
      run();
      release();
    });
    return true;
  }
  // terminate(kIOServiceSynchronous) of the nub ends here: the devices' endpoints and slots are torn down with commands.
  void stop(IOService *nub) override
  {
    stopping = true;
    CHECK(sim::until([&] { return threadDone; }, 30000));
    if (enumerated)
      for (unsigned i = 0; i < (gPlugged.transferring ? 3 : 1); ++i) command();   // Stop Endpoint, Set TR Dequeue, Disable Slot
    IOSleep(gPlugged.stopMs);
    if (live != this) return;
    auto &c = gBoard.core;
    if (c.running) {
      c.usbcmd &= ~kUsbCmdRun;
      c.usbsts |= kUsbStsHalted;
    }
    nub->disableInterrupt(0);
    nub->unregisterInterrupt(0);
    c.running = false;
    live = nullptr;
  }
};
void servicePublished(IOService *s)
{
  if (s->isA("PianoUsbHostNub")) (new PianoXhciHost)->start(s);
}

// ---------------------------------------------------------------------------------------- the external display, on its half of the PHY
struct Display {
  unsigned trainMs = 150, passes = 0, trained = 0, lost = 0, staleTrains = 0;
  bool on = false, awake = true;
  uint8_t lanes = 0, orientation = 0;
  unsigned resets = 0;
  uint64_t offAt = 0;

  bool alive() const { return on && gBoard.phyResets == resets && gBoard.phyOn(); }
  void off()
  {
    if (!on) return;
    piano_port_phy(false, 0, 0);
    on = false;
    offAt = sim::us;
  }
  static void pass(void *context, const PianoPortDisplay *port)
  {
    auto &d = *static_cast<Display *>(context);
    ++d.passes;
    d.awake = port->awake;
    if (!port->awake || !port->hpd) return d.off();
    if (d.on && (port->lanes != d.lanes || port->orientation != d.orientation)) d.off();
    if (d.on) return;
    CHECK(gBoard.sbu() == (port->orientation ? dio4485::Aux::reverse : dio4485::Aux::normal));   // AUX goes over the SBU pair
    if (!piano_port_phy(true, port->lanes, port->orientation)) return;
    d.on = true;
    d.lanes = port->lanes;
    d.orientation = port->orientation;
    d.resets = gBoard.phyResets;
    for (unsigned ms = 0; ms < d.trainMs; ms += 10) {
      IOSleep(10);
      if (!piano_port_stale()) continue;
      ++d.staleTrains;
      d.off();
      return;
    }
    ++d.trained;
  }
} gDisplay;
