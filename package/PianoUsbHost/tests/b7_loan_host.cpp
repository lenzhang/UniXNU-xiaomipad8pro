// SPDX-License-Identifier: GPL-2.0-or-later
// c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. -I../../PianoDwc3 b7_loan_host.cpp -o /tmp/b7_loan_host && /tmp/b7_loan_host
#include "ControllerLoan.h"
#include "Eusb2Repeater.h"
#include "NubIrqGate.h"
#include "PortRole.h"
#include "QmpPhy.h"
#include "UsbHandoff.h"
#include "../../include/tests/PianoUsbcDockCapture.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace pianousbhost;
using namespace pianoucsi;

struct ActiveEndpoints {
  NubIrqGate irq{};
  uint64_t now = 0;
  unsigned commands = 2, pending = 0, completed = 0, erdp = 0, resets = 0, reclaims = 0;
  bool timeout = false, wedged = false, drainFailed = false, terminated = false, drainBeforeTerminate = false;

  ActiveEndpoints() { assert(irq.enable([] {})); }

  // Apple submits Stop Endpoint, waits for its completion, then submits Disable Slot.
  // Both doorbells are rung by terminate(), after the manager began teardown.
  bool terminate(unsigned budget)
  {
    assert(!pending);
    drainBeforeTerminate = irq.quiescing();
    const uint64_t end = now + budget;
    for (unsigned command = 0; command < commands; ++command) {
      ++pending;
      while (pending && now < end) {
        ++now;
        if (irq.enter() && !wedged) {
          ++completed;
          erdp += 16;
          --pending;
        }
        irq.leave();
      }
      if (pending) {
        timeout = true;
        return false;
      }
    }
    terminated = true;
    return true;
  }

  AppleDownResult down()
  {
    const auto drain = [&] {
      if (drainFailed) irq.enter();
      return irq.teardownDrain([] {}, [&] { return now; }, [&] { ++now; }, 10);
    };
    const auto result = appleDownOrder(drain, [&](unsigned budget) { return terminate(budget); });
    if (result == AppleDownResult::stopped) {
      assert(terminated && !pending && irq.quiescing() && !irq.inFlight);
      ++resets;
      ++reclaims;
    }
    if (drainFailed) irq.leave();
    return result;
  }
};

static void testActiveEndpoints()
{
  ActiveEndpoints emptyPort;
  emptyPort.commands = 0;
  assert(emptyPort.down() == AppleDownResult::stopped);
  assert(!emptyPort.drainBeforeTerminate && !emptyPort.erdp && emptyPort.reclaims == 1);

  ActiveEndpoints live;
  assert(live.down() == AppleDownResult::stopped);
  assert(!live.drainBeforeTerminate && !live.timeout && !live.pending && live.now == 2 && live.completed == 2 && live.erdp == 32);
  assert(live.resets == 1 && live.reclaims == 1 && !live.irq.enable([] {}));

  ActiveEndpoints wedged;
  wedged.wedged = true;
  assert(wedged.down() == AppleDownResult::terminationUnconfirmed);
  assert(wedged.now == 2000 && wedged.timeout && wedged.pending == 1 && !wedged.irq.quiescing());
  assert(!wedged.resets && !wedged.reclaims);
  assert(wedged.irq.enter());  // late Stop Endpoint can still complete while held
  wedged.irq.leave();

  ActiveEndpoints undrained;
  undrained.drainFailed = true;
  assert(undrained.down() == AppleDownResult::drainUnconfirmed);
  assert(undrained.terminated && !undrained.timeout && undrained.irq.quiescing());
  assert(!undrained.resets && !undrained.reclaims);
}

static std::array<uint8_t, 33> panFrame(uint8_t orientation = 0, uint8_t mux = kMuxUsb3)
{
  std::array<uint8_t, 33> frame{};
  put32(frame.data(), kOwnerPort);
  put32(frame.data() + 4, kTypeRequest);
  put32(frame.data() + 8, kOpPortNotify);
  frame[13] = orientation;
  frame[14] = mux;
  return frame;
}

static void testStrictGate()
{
  PianoUsbcObservation status{};
  status.version = PIANO_USBC_OBSERVATION_VERSION;
  status.owned = status.ready = status.valid = 1;
  status.connector = 1;
  status.generation = 5;
  status.updated_ms = 20;
  status.expires_ms = 200;
  status.ucsi_version = kV1_2;
  status.status_bytes = 9;
  status.status[2] = kModeDefault | (1u << 3) | (1u << 4) | (kPartnerFlagUsb << 5);
  status.status[3] = kPartnerUfp << 5;
  PortWitnesses w;
  w.gpioRead = true;
  assert(observePort(w, status, 20));
  assert(!observedHostPowerReady(status, 20));
  status.host_flags = PIANO_USBC_HOST_OWN_BUS_GUARD;
  assert(!observedHostPowerReady(status, 20));
  status.host_flags = PIANO_USBC_HOST_BOARD_ACKED;
  assert(!observedHostPowerReady(status, 20));
  status.host_flags |= PIANO_USBC_HOST_OWN_BUS_GUARD;
  assert(observedHostPowerReady(status, 20));
  assert(!observedHostPowerReady(status, 19) && !observedHostPowerReady(status, 201));
  auto unbound = status;
  unbound.generation = 0;
  assert(!observedHostPowerReady(unbound, 20));
  status.version--;
  assert(!observedHostPowerReady(status, 20));

  const auto frame = panFrame();
  const auto pan = receivePan(frame.data(), 32, 5, 10);
  HostRoute original, later;
  assert(strictHostGate(true, w, false, pan, 5, 20, 1, &original));
  assert(strictHostGate(true, w, false, pan, 5, 21, 1, &later) && original.matches(later));
  assert(!strictHostGate(false, w, false, pan, 5, 20, 1));
  assert(!strictHostGate(true, w, false, pan, 6, 20, 1));  // previous owner generation
  assert(!strictHostGate(true, w, false, pan, 5, 20, 11)); // previous attachment
  assert(!strictHostGate(true, w, false, pan, 5, 9, 0));   // future timestamp
  assert(strictHostGate(true, w, false, pan, 5, 9 + kPanFreshMs, 0));
  assert(!strictHostGate(true, w, false, pan, 5, 10 + kPanFreshMs, 0));
  assert(strictHostGate(true, w, false, pan, 5, 10 + kPanFreshMs, 0, &later, true) && original.matches(later));
  assert(!strictHostGate(true, w, false, pan, 6, 10 + kPanFreshMs, 0, &later, true));
  for (unsigned length = 0; length <= frame.size(); ++length) {
    const std::vector<uint8_t> bytes(frame.begin(), frame.begin() + length);
    const auto report = receivePan(bytes.data(), length, 5, 10);
    assert(strictHostGate(true, w, false, report, 5, 20, 0) == (length >= 21));
  }
  auto invalid = frame;
  put32(invalid.data() + 4, 3);
  assert(!receivePan(invalid.data(), 32, 5, 10).port.full);
  put32(invalid.data() + 4, kTypeNotify);   // PMIC_GLINK_NOTIFY: what the SM8750 firmware really sends (testDockCapture)
  assert(receivePan(invalid.data(), 32, 5, 10).port.full);
  invalid = frame;
  invalid[12] = 1;
  assert(!receivePan(invalid.data(), 32, 5, 10).port.full);
  invalid = frame;
  put32(invalid.data() + 8, kOpNotify);
  assert(!receivePan(invalid.data(), 32, 5, 10).port.full);

  for (uint8_t mux : {uint8_t(kMuxTunnel), uint8_t(kMuxNone), uint8_t(0xff)}) {
    const auto changed = panFrame(0, mux);
    assert(!strictHostGate(true, w, false, receivePan(changed.data(), 32, 5, 11), 5, 20, 0));
  }
  // C0 (G5, G6): DP 4 lanes (pin C/E) removes only the SS lanes, so the UTMI host is admitted, and a dock entering DP after the
  // USB start (mux 1 -> 2 or 3) is a plan update: the live route still matches.
  for (uint8_t mux : {uint8_t(kMuxDp4), uint8_t(kMuxUsb3Dp)}) {
    const auto dpMux = panFrame(0, mux);
    assert(strictHostGate(true, w, false, receivePan(dpMux.data(), 32, 5, 11), 5, 20, 0, &later));
    assert(later.mux == mux && original.matches(later));
  }
  // The connector epoch is part of the route: a committed detach or partner change between admission and now ends the loan.
  assert(strictHostGate(true, w, false, pan, 5, 20, 1, &later, false, false, 7) && !original.matches(later));
  HostRoute epochA, epochB;
  assert(strictHostGate(true, w, false, pan, 5, 20, 1, &epochA, false, false, 7));
  assert(strictHostGate(true, w, false, pan, 5, 21, 1, &epochB, true, false, 7) && epochA.matches(epochB));
  // G7: a PAN the arbiter committed to the current epoch admits a host however old it is (a dock plugged long before host=1).
  assert(!strictHostGate(true, w, false, pan, 5, 10 + 10 * kPanFreshMs, 0));
  assert(strictHostGate(true, w, false, pan, 5, 10 + 10 * kPanFreshMs, 0, &later, false, true, 7) && later.epoch == 7);
  assert(!strictHostGate(true, w, false, pan, 6, 10 + 10 * kPanFreshMs, 0, &later, false, true, 7));   // still its generation
  assert(!strictHostGate(true, w, false, pan, 5, 10 + 10 * kPanFreshMs, 11, &later, false, true, 7));  // still after the detach
  {
    PianoUsbcPlan plan{};
    plan.version = PIANO_USBC_PLAN_VERSION;
    plan.valid = plan.pan = plan.connected = 1;
    plan.generation = 5;
    plan.mux = kMuxUsb3;
    plan.orientation = 0;
    assert(planCommitsPan(plan, pan, 5));
    assert(!planCommitsPan(plan, pan, 6));
    plan.mux = kMuxDp4;
    assert(!planCommitsPan(plan, pan, 5));   // the plan holds a newer PAN than this witness
    plan.mux = kMuxUsb3;
    plan.orientation = 1;
    assert(!planCommitsPan(plan, pan, 5));
    plan.orientation = 0;
    plan.valid = 0;
    assert(!planCommitsPan(plan, pan, 5));
    plan.valid = 1;
    plan.version = 3;
    assert(!planCommitsPan(plan, pan, 5));
  }
  assert(hostMuxAllowed(kMuxUsb3) && hostMuxAllowed(kMuxDp4) && hostMuxAllowed(kMuxUsb3Dp));
  assert(!hostMuxAllowed(kMuxNone) && !hostMuxAllowed(kMuxTunnel));
  assert(!strictHostGate(true, w, false, {}, 5, 20, 0)); // PAN lost/replaced during release
  const auto reversed = panFrame(1);
  const auto reversePan = receivePan(reversed.data(), 32, 5, 10);
  assert(!strictHostGate(true, w, false, reversePan, 5, 20, 0));
  w.gpioHigh = true;
  assert(strictHostGate(true, w, false, reversePan, 5, 20, 0, &later));
  assert(later.orientation == 2 && original.orientation == 1 && !original.matches(later));
  w.ucsi.orientation = 0;
  assert(!strictHostGate(true, w, false, reversePan, 5, 20, 0)); // UCSI 2.x disagrees
  w.ucsi.orientation = -1;
  w.gpioRead = false;
  assert(!strictHostGate(true, w, false, reversePan, 5, 20, 0)); // missing independent witness
  w.gpioRead = true;
  w.gpioHigh = false;
  const auto unknown = panFrame(0xff);
  assert(!strictHostGate(true, w, false, receivePan(unknown.data(), 32, 5, 10), 5, 20, 0));
  w.ucsi.partnerType = kPartnerAudio;
  assert(!strictHostGate(true, w, false, pan, 5, 20, 0));
  w.ucsi.partnerType = kPartnerCableUfp;
  w.ucsi.provider = false;
  assert(!strictHostGate(true, w, false, pan, 5, 20, 0));
  assert(strictHostGate(true, w, true, pan, 5, 20, 0, &later));
  assert(!original.matches(later));
  // The USB data witness with a PAN is the no-PAN branch's: the USB flag, else the partner type (UFP, powered cable + UFP).
  w.ucsi.partnerFlags = kPartnerFlagAltMode;
  assert(strictHostGate(true, w, true, pan, 5, 20, 0));
  w.ucsi.partnerType = kPartnerCable;
  assert(!strictHostGate(true, w, true, pan, 5, 20, 0));   // a powered cable alone: nothing to host
  w.ucsi.partnerType = kPartnerCableUfp;
  assert(hostGate(true, portView(w), true)); // legacy admits this witness

  // The strict gate's no-PAN branch (USBHOST-GATE.md §5): this firmware sends PANs only on altmode events, so a plain non-PD OTG
  // UFP gets none at all; the arbiter's committed plan admits USB2HOST for the connector epoch instead (machdep.piano_usbc.nopan,
  // the kext's default). Without a plan the branch is closed, exactly as before.
  assert(!strictHostGate(true, w, false, {}, 5, 20, 0, &later, false, false, 7, true));
  assert(!strictHostGate(true, w, false, {}, 5, 20, 0));  // the default keeps the old behaviour (nopan off)
  {
    w.ucsi.partnerType = kPartnerUfp;
    w.ucsi.provider = true;      // the OTG adapter: we source VBUS
    w.ucsi.partnerFlags = 0;     // the firmware's flags byte is unreliable (§2): the partner type itself is the data witness
    PianoUsbcPlan plan{};
    plan.version = PIANO_USBC_PLAN_VERSION;
    plan.valid = plan.connected = 1;
    plan.generation = 5;
    plan.epoch = 7;
    plan.partner = kPartnerUfp;
    plan.power = 1;
    plan.admitted = PIANO_USBC_FN_USB2HOST;
    HostRoute loaned, again;
    bool noPan = false;
    assert(strictHostGate(true, w, false, {}, 5, 20, 0, &loaned, false, false, 7, true, &plan, &noPan));
    assert(noPan && loaned.epoch == 7 && loaned.mux == 0 && loaned.orientation == 1 && loaned.vbus == 1);
    assert(strictHostGate(true, w, false, {}, 5, 21, 0, &again, true, false, 7, true, &plan, &noPan) && loaned.matches(again));
    // A committed detach, partner or power change bumps the epoch: the loan's route stops matching and the loan ends at once.
    plan.epoch = 8;
    assert(strictHostGate(true, w, false, {}, 5, 20, 0, &again, false, false, 8, true, &plan, &noPan) && !loaned.matches(again));
    plan.connected = 0;
    plan.admitted = 0;
    assert(!strictHostGate(true, w, false, {}, 5, 20, 0, &again, false, false, 8, true, &plan));  // the detach itself closes
    plan.connected = 1;
    // A DFP (the Mac console cable) never passes: the plan admits nothing for it, and even with the bit forced the role
    // decision keeps a DFP partner in device mode.
    plan.partner = kPartnerDfp;
    assert(!strictHostGate(true, w, false, {}, 5, 20, 0, &again, false, false, 8, true, &plan));
    plan.partner = kPartnerUfp;
    plan.admitted = PIANO_USBC_FN_USB2HOST;   // forced: only the role decision may refuse a DFP now
    w.ucsi.partnerType = kPartnerDfp;
    assert(!strictHostGate(true, w, false, {}, 5, 20, 0, &again, false, false, 8, true, &plan));
    w.ucsi.partnerType = kPartnerUfp;
    plan.partner = kPartnerUfp;
    w.ucsi.partnerType = kPartnerDfp;
    assert(!strictHostGate(true, w, false, {}, 5, 20, 0, &again, false, false, 8, true, &plan));
    w.ucsi.partnerType = kPartnerUfp;
    // Scoping: a stale plan, a stale caller epoch, an epoch that saw a PAN, no USB2HOST admission (e.g. a USB3 route holding the
    // PIPE), no data witness, no gpio61, a witness disagreement and the switch off each close.
    plan.generation = 6;
    assert(!strictHostGate(true, w, false, {}, 5, 20, 0, &again, false, false, 8, true, &plan));
    plan.generation = 5;
    plan.version = PIANO_USBC_PLAN_VERSION - 1;
    assert(!strictHostGate(true, w, false, {}, 5, 20, 0, &again, false, false, 8, true, &plan));
    plan.version = PIANO_USBC_PLAN_VERSION;
    assert(!strictHostGate(true, w, false, {}, 5, 20, 0, &again, false, false, 7, true, &plan));  // the caller's epoch is stale
    plan.pan = 1;
    assert(!strictHostGate(true, w, false, {}, 5, 20, 0, &again, false, false, 8, true, &plan));  // this epoch saw a PAN
    plan.pan = 0;
    plan.admitted = PIANO_USBC_FN_DP;
    assert(!strictHostGate(true, w, false, {}, 5, 20, 0, &again, false, false, 8, true, &plan));
    plan.admitted = PIANO_USBC_FN_USB2HOST;
    plan.usb_partner = 0;
    plan.partner = kPartnerCable;
    assert(!strictHostGate(true, w, false, {}, 5, 20, 0, &again, false, false, 8, true, &plan));  // a powered cable alone: no data
    plan.partner = kPartnerUfp;
    noPan = false;
    assert(strictHostGate(true, w, false, {}, 5, 20, 0, &again, false, false, 8, true, &plan, &noPan) && noPan);
    plan.usb_partner = 1;
    assert(!strictHostGate(true, w, false, {}, 5, 20, 0, &again, false, false, 8, false, &plan)); // machdep.piano_usbc.nopan=0
    w.gpioRead = false;
    assert(!strictHostGate(true, w, false, {}, 5, 20, 0, &again, false, false, 8, true, &plan));  // no independent orientation
    w.gpioRead = true;
    w.gpioHigh = true;
    w.ucsiVersion = kV2_0;
    w.ucsi.orientation = 0;      // UCSI 2.x says normal, gpio61 says reverse
    assert(!strictHostGate(true, w, false, {}, 5, 20, 0, &again, false, false, 8, true, &plan));
    w.ucsi.orientation = 1;
    assert(strictHostGate(true, w, false, {}, 5, 20, 0, &again, false, false, 8, true, &plan) && again.orientation == 2);
    w.ucsiVersion = kV1_2;
    w.ucsi.orientation = -1;
    w.gpioHigh = false;
    // The powered cable + UFP partner type admits too (tonight's OTG adapter reports partner 4), with the USB flag clear.
    w.ucsi.partnerType = kPartnerCableUfp;
    plan.partner = kPartnerCableUfp;
    plan.usb_partner = 0;
    noPan = false;
    assert(strictHostGate(true, w, false, {}, 5, 20, 0, &again, false, false, 8, true, &plan, &noPan) && noPan);
  }
}

// The real dock session of 2026-12-13 (include/tests/PianoUsbcDockCapture.h): a VIA dock with a monitor and a mouse, DP alt mode pin
// D. Its PANs carry pmic_glink type 2; the UCSI partner is "powered cable + UFP", we source VBUS, the plug is normal (gpio61 low).
// Before the fix the host's own PAN witness refused every frame (type != 1): once the arbiter accepts the PAN (plan.pan) the no-PAN
// branch closes, and with no PAN witness of its own the host was refused or its loan ended at the first PAN.
static void testDockCapture()
{
  using namespace pianodock20261213;
  PianoUsbcObservation status{};
  status.version = PIANO_USBC_OBSERVATION_VERSION;
  status.owned = status.ready = status.valid = 1;
  status.connector = 1;
  status.generation = 6;
  status.updated_ms = 20;
  status.expires_ms = 20000;
  status.ucsi_version = kV1_2;
  status.status_bytes = 9;
  status.status[2] = kModeDefault | (1u << 3) | (1u << 4);   // connected, provider (we source), no partner flags at all
  status.status[3] = kPartnerCableUfp << 5;
  PortWitnesses w;
  w.gpioRead = true;                                         // gpio61 low: normal
  assert(observePort(w, status, 20));

  PianoUsbcPlan plan{};
  plan.version = PIANO_USBC_PLAN_VERSION;
  plan.valid = plan.connected = 1;
  plan.generation = 6;
  plan.epoch = 5;
  plan.partner = kPartnerCableUfp;
  plan.power = 1;
  plan.admitted = PIANO_USBC_FN_USB2HOST;

  // 15:55:01.930: the no-PAN admit of the capture (plan epoch 5), before the first PAN.
  HostRoute admitted, withPan, live;
  bool noPan = false;
  assert(strictHostGate(true, w, false, selectHostPan(plan, {}, 6, 0), 6, 30, 0, &admitted, false, false, 5, true, &plan, &noPan));
  assert(noPan && admitted.orientation == 1 && admitted.epoch == 5);

  // 15:55:02.265: PAN #1 (attach, pin D, HPD low). The arbiter takes it (plan.pan, mux 3), the host decodes the same frame.
  const PanWitness attach = receivePan(kPanAttach, sizeof kPanAttach, 6, 400);
  assert(attach.port.full && attach.port.mux == kMuxUsb3Dp && attach.port.orientation == 0 && attach.port.svid == 0xff01 &&
         attach.port.vid == 0x2109 && attach.port.dp == 0x04);
  plan.pan = 1;
  plan.mux = kMuxUsb3Dp;
  plan.orientation = 0;
  plan.lease = 0x11;   // our own SuperSpeed claim (the capture's "lease 0x11"): the arbiter withholds USB2HOST beside it
  plan.admitted = 0;
  assert(planCommitsPan(plan, attach, 6));
  // Without a PAN witness of its own (the old type-1 decode) the host is refused although nothing is wrong with the port ...
  noPan = false;
  assert(!strictHostGate(true, w, false, selectHostPan(plan, {}, 6, 0), 6, 500, 0, &withPan, false, true, 5, true, &plan, &noPan));
  // ... with it, the PAN branch admits the same route (same epoch, orientation and power: the loan begun on it goes on).
  assert(strictHostGate(true, w, false, selectHostPan(plan, attach, 6, 0), 6, 500, 0, &withPan, false, true, 5, true, &plan, &noPan));
  assert(!noPan && withPan.mux == kMuxUsb3Dp && admitted.matches(withPan));

  // 15:55:04.029: PAN #2 (HPD high) during the loan: a plan update, the live route still matches.
  const PanWitness hpd = receivePan(kPanHpdHigh, sizeof kPanHpdHigh, 6, 2200);
  assert(hpd.port.full && hpd.port.mux == kMuxUsb3Dp && hpd.port.dp == 0x44);
  assert(planCommitsPan(plan, hpd, 6));
  assert(strictHostGate(true, w, false, selectHostPan(plan, hpd, 6, 0), 6, 2300, 0, &live, true, true, 5, true, &plan));
  assert(admitted.matches(live));

  // 15:55:09.374: PAN #3 (detach: mux 0, orientation none): decoded, and it closes the gate.
  const PanWitness detach = receivePan(kPanDetach, sizeof kPanDetach, 6, 7500);
  assert(detach.port.full && detach.port.mux == kMuxNone && detach.port.orientation == 2);
  assert(!strictHostGate(true, w, false, detach, 6, 7600, 0, &live, true, false, 5, true, &plan));
  // The arbiter drops the PAN on mux 0 (arbiter_host testDockCapture): the next plain device of a later epoch has no stale PAN
  // against it, the host's own old witness is not consulted (selectHostPan) and the no-PAN branch admits it.
  plan.pan = plan.mux = 0;
  plan.orientation = 2;
  plan.lease = 0;
  plan.epoch = 6;
  plan.partner = kPartnerUfp;
  plan.admitted = PIANO_USBC_FN_USB2HOST;
  w.ucsi.partnerType = kPartnerUfp;
  noPan = false;
  assert(strictHostGate(true, w, false, selectHostPan(plan, detach, 6, 9000), 6, 9500, 9000, &live, false, false, 6, true, &plan,
                        &noPan) && noPan && !admitted.matches(live));
  // A header type that is neither request/response nor notify stays refused.
  uint8_t other[32];
  for (unsigned i = 0; i != 32; ++i) other[i] = kPanHpdHigh[i];
  other[4] = 3;
  assert(!receivePan(other, 32, 6, 2200).port.full);
}

static void testFaultReturn()
{
  using namespace pianousb;
  assert(portOvercurrentBits(kPortOcc | kPortCcs) == kPortOcc);
  assert(portOvercurrentBits(kPortOca | kPortPp) == kPortOca);
  assert(!portOvercurrentBits(~0u));
  for (const auto input : {LoanFaults{kPortOca, 0}, LoanFaults{kPortOcc, 0},
                           LoanFaults{0, 0x40000402, true}}) {
    ControllerLoan loan;
    assert(loan.begin(0, 1000, false));
    loan.started();
    assert(loan.end(200, true, true, true, true, false, true, {kPortCcs, 0x400}) == LoanEnd::none);
    assert(loan.end(201, true, true, true, true, false, false, input) == LoanEnd::none);
    const auto end = loan.end(201, true, true, true, true, false, true, input);
    assert(end == (input.portsc ? LoanEnd::overcurrent : LoanEnd::smmuFault));
    assert(loan.returning());
    const bool stopped = true; // quiescence and host reset confirmed
    assert(handoffDecide(kHoReleased, kAskReclaimFault) == HandoffDo::reclaim);
    assert(handoffDecide(kHoUnsafe, kAskReclaimFault) == HandoffDo::nothing);
    assert(handoffDecide(kHoDevice, kAskReclaimFault) == HandoffDo::nothing);
    uint32_t fsr = input.fsr;
    bool resumed = false;
    constexpr uint32_t cb = 0x80000;
    clearSmmuContextFault(cb, fsr, [&](uint32_t offset, uint32_t value) {
      assert(stopped);
      if (offset == cb + kCbFsr) {
        assert(value == 0x40000002);
        fsr &= ~value; // W1C
      } else {
        assert(offset == cb + 8 && value == 1);
        resumed = true;
      }
    });
    assert((fsr & kFsrFaults) == 0 && fsr == (input.fsr & 0x400) && resumed == (input.fsr != 0));
    const bool reclaimed = handoffSettled(kAskReclaimFault, kHoDevice);
    loan.returned(stopped, true, reclaimed);
    assert(loan.phase == LoanPhase::device && !loan.canBegin());
    loan.disconnected();
    assert(loan.canBegin());
  }
  ControllerLoan diagnostic;
  assert(diagnostic.begin(0, 1000, true));
  diagnostic.started();
  assert(diagnostic.end(10, false, false, false, false) == LoanEnd::none);
  assert(diagnostic.end(10, false, false, false, false, false, true) == LoanEnd::relay);
  assert(diagnostic.end(10, true, true, false, false, false, true) == LoanEnd::role);
  assert(diagnostic.end(10, true, true, true, false, false, true, {0, 0, true}) == LoanEnd::failure);
  assert(diagnostic.end(1000, false, false, false, false) == LoanEnd::timeout);
}

struct RepeaterBus {
  std::array<uint8_t, 256> regs{};
  std::vector<uint8_t> writes;
  unsigned calls = 0, failAt = 0;
  bool writeOnNack = false, ignoreEnableWrite = false, inaccessible = false;
  uint8_t ignoreWriteReg = 0xff, stuckReg = 0xff;   // one tuning register drops its writes; one takes only its as-found value
  uint8_t stuckKeep = 0x03;

  RepeaterBus()
  {
    regs[kRepForceEn5] = 0x23;
    regs[kRepForceVal5] = 0x95;
  }
  bool read(uint8_t reg, uint8_t &value)
  {
    if (++calls == failAt || inaccessible) return false;
    value = regs[reg];
    return true;
  }
  bool write(uint8_t reg, uint8_t value)
  {
    writes.push_back(reg);
    const bool ok = ++calls != failAt && !inaccessible;
    // A stuck register takes only its as-found value: every other store, the board's tuning included, is a no-op that answers ok.
    if ((ok || writeOnNack) && !(ignoreEnableWrite && reg == kRepForceEn5) && reg != ignoreWriteReg &&
        !(reg == stuckReg && value != stuckKeep))
      regs[reg] = value;
    return ok;
  }
  unsigned writesTo(uint8_t reg) const
  {
    return unsigned(std::count(writes.begin(), writes.end(), reg));
  }
};

static void testRepeater()
{
  RepeaterBus bus;
  Eusb2Repeater repeater;
  const auto before = bus.regs;
  assert(repeater.enter(false, bus) && repeater.restore(bus));
  assert(!bus.calls && !repeater.pending() && bus.regs == before);

  assert(repeater.enter(true, bus));
  assert(!repeater.enter(true, bus)); // no second snapshot during a loan
  assert(repeater.pending() && bus.calls == 6);
  assert(bus.regs[kRepForceEn5] == uint8_t(before[kRepForceEn5] | kRepForce19p2));
  assert(bus.regs[kRepForceVal5] == uint8_t(before[kRepForceVal5] | kRepForce19p2));
  assert(repeater.restore(bus) && !repeater.pending() && bus.regs == before);
  assert((bus.writes == std::vector<uint8_t>{kRepForceVal5, kRepForceEn5, kRepForceEn5, kRepForceVal5}));

  for (unsigned fail = 1; fail <= 6; ++fail) {
    for (bool applied : {false, true}) {
      RepeaterBus nack;
      nack.failAt = fail;
      nack.writeOnNack = applied;
      assert(!repeater.enter(true, nack) && !repeater.pending() && nack.regs == before);
      if (fail <= 2) assert(nack.writes.empty());
    }
  }
  RepeaterBus ignored;
  ignored.ignoreEnableWrite = true;
  assert(!repeater.enter(true, ignored) && !repeater.pending() && ignored.regs == before);
  for (unsigned fail = 7; fail <= 12; ++fail) {
    RepeaterBus nack;
    nack.failAt = fail;
    assert(repeater.enter(true, nack));
    assert(!repeater.restore(nack) && repeater.pending());
    assert(repeater.restore(nack) && !repeater.pending() && nack.regs == before);
  }
  RepeaterBus saved;
  saved.regs[kRepForceEn5] |= kRepForce19p2;
  assert(repeater.enter(true, saved));
  saved.regs[kRepForceVal5] ^= 1u; // retain an unrelated change
  saved.inaccessible = true;
  assert(!repeater.restore(saved) && repeater.pending());
  saved.inaccessible = false;
  assert(repeater.restore(saved) && !repeater.pending());
  assert(saved.regs[kRepForceEn5] == uint8_t(before[kRepForceEn5] | kRepForce19p2));
  assert(saved.regs[kRepForceVal5] == (before[kRepForceVal5] ^ 1u));
}

// The board's host tuning while the port is lent (Linux's writes for piano): every register read, the board's value stored where
// it differs, everything as found again at the restore; a store that cannot be confirmed is owed its as-found value.
static void testRepeaterTune()
{
  // The table is Linux's for this board, its order: preem 06, disc 07, amplitude 0e, res-fsdif 01, squelch 03 (0x56 untouched).
  assert(kRepHostTuneCount == 5);
  const uint8_t order[kRepHostTuneCount] = {0x57, 0x53, 0x51, 0x52, 0x54};
  const uint8_t values[kRepHostTuneCount] = {0x06, 0x07, 0x0e, 0x01, 0x03};
  for (unsigned i = 0; i < kRepHostTuneCount; ++i) assert(kRepHostTune[i].reg == order[i] && kRepHostTune[i].value == values[i]);

  // The stock device values seen after the firmware (SUN's read): every register differs, all five are stored, all read back.
  RepeaterBus bus;
  bus.regs[kRepTunePreem] = 0x03;
  bus.regs[kRepTuneHsDisc] = 0x01;
  bus.regs[kRepTuneAmplitude] = 0x08;
  bus.regs[kRepTuneResFsdif] = 0x00;
  bus.regs[kRepTuneSquelch] = 0x03;   // already the board's value: read, never written
  const auto before = bus.regs;
  Eusb2Repeater repeater;
  assert(repeater.enter(true, bus));
  assert(repeater.tune(bus));
  assert(!repeater.tune(bus)); // no second pass during a loan
  assert(repeater.pending());
  for (unsigned i = 0; i < kRepHostTuneCount; ++i) {
    const auto t = repeater.tuned(i);
    assert(t.reg == kRepHostTune[i].reg && t.value == kRepHostTune[i].value && t.found == before[t.reg]);
    assert(t.stored == (before[t.reg] != kRepHostTune[i].value));
  }
  assert(repeater.readCount() == kRepHostTuneCount);
  assert(bus.regs[kRepTunePreem] == 0x06 && bus.regs[kRepTuneHsDisc] == 0x07 && bus.regs[kRepTuneAmplitude] == 0x0e);
  assert(bus.regs[kRepTuneResFsdif] == 0x01 && bus.regs[kRepTuneSquelch] == 0x03);
  assert(bus.regs[0x56] == 0 && bus.writesTo(0x56) == 0 && bus.writesTo(kRepTuneSquelch) == 0);
  assert(bus.regs[kRepForceEn5] == uint8_t(before[kRepForceEn5] | kRepForce19p2));   // the force untouched by the tuning

  // The restore: the tuning back first (the last stored register first), then the force; nothing left owed.
  std::vector<uint8_t> tunedWrites;
  for (uint8_t reg : order)
    if (reg != kRepTuneSquelch) tunedWrites.push_back(reg);
  const auto writesAfterTune = bus.writes.size();
  assert((bus.writes == std::vector<uint8_t>{kRepForceVal5, kRepForceEn5, 0x57, 0x53, 0x51, 0x52}));
  assert(repeater.restore(bus) && !repeater.pending() && bus.regs == before);
  (void)writesAfterTune;
  (void)tunedWrites;
  // A second loan sees the device values again: five fresh reads (the count starts over), the same stores, the same restore.
  assert(repeater.enter(true, bus) && repeater.tune(bus) && repeater.readCount() == kRepHostTuneCount && repeater.pending());
  assert(repeater.restore(bus) && !repeater.pending() && bus.regs == before);

  // Already tuned (Linux ran before us): five reads, no store, nothing owed; the force still restored.
  RepeaterBus already;
  for (unsigned i = 0; i < kRepHostTuneCount; ++i) already.regs[order[i]] = values[i];
  Eusb2Repeater other;
  assert(other.enter(true, already) && other.tune(already) && other.readCount() == kRepHostTuneCount);
  for (unsigned i = 0; i < kRepHostTuneCount; ++i) assert(!other.tuned(i).stored);
  assert(other.restore(already) && !other.pending() && already.regs[0x51] == 0x0e && already.regs[0x57] == 0x06);
  assert((already.writes == std::vector<uint8_t>{kRepForceVal5, kRepForceEn5, kRepForceEn5, kRepForceVal5}));

  // A read of a tuning register fails: nothing stored for it, the loan still ends clean (the force is owed and restored).
  RepeaterBus unreadable;
  unreadable.regs[kRepTunePreem] = 0x03;
  Eusb2Repeater blind;
  assert(blind.enter(true, unreadable));
  unreadable.inaccessible = true;
  assert(!blind.tune(unreadable));
  unreadable.inaccessible = false;
  assert(blind.pending() && blind.readCount() == 0);
  assert(blind.restore(unreadable) && !blind.pending());
  assert(unreadable.regs == [&] { auto r = unreadable.regs; r[kRepForceEn5] = 0x23; r[kRepForceVal5] = 0x95; return r; }());

  // A store's read-back fails or reads the old value: what was stored (or may have been) is owed; a later restore first writes the
  // as-found value where the register does not read it.
  for (unsigned failAt = 7; failAt <= 14; ++failAt) {
    RepeaterBus nack;
    nack.regs[kRepTunePreem] = 0x03;
    nack.failAt = failAt;
    Eusb2Repeater owedish;
    assert(owedish.enter(true, nack));
    const bool stored = owedish.tune(nack);
    (void)stored;
    assert(owedish.pending() && owedish.restore(nack) && !owedish.pending());
    assert(nack.regs[kRepTunePreem] == 0x03 && nack.regs[kRepTuneHsDisc] == 0 && nack.regs[0x56] == 0);
  }
  // A tuning register that drops its writes: the tune fails, the restore still walks it clean.
  RepeaterBus drops;
  drops.regs[kRepTunePreem] = 0x03;
  drops.ignoreWriteReg = kRepTunePreem;
  Eusb2Repeater dropped;
  assert(dropped.enter(true, drops));
  (void)dropped.tune(drops);
  assert(dropped.pending() && dropped.restore(drops) && !dropped.pending() && drops.regs[kRepTunePreem] == 0x03);
  // A register that took the tuning but refuses to write anything else: the tune succeeds (the board's value reads back), the
  // restore stores the as-found value twice per try and reports the miss (pending stays: no device reclaim); a bus that works
  // again takes the next store.
  RepeaterBus never;
  never.regs[kRepTunePreem] = 0x03;
  never.stuckReg = kRepTunePreem;
  never.stuckKeep = 0x06;   // it keeps the board's value
  Eusb2Repeater stuck;
  assert(stuck.enter(true, never));
  assert(stuck.tune(never) && stuck.pending() && never.writesTo(kRepTunePreem) == 1);
  assert(!stuck.restore(never) && stuck.pending() && never.regs[kRepTunePreem] == 0x06 && never.writesTo(kRepTunePreem) == 3);
  assert(!stuck.restore(never) && stuck.pending() && never.writesTo(kRepTunePreem) == 5);
  never.stuckReg = 0xff;
  assert(stuck.restore(never) && !stuck.pending() && never.regs[kRepTunePreem] == 0x03 && never.writesTo(kRepTunePreem) == 6);
}

static void testStorageAndSleep()
{
  ControllerLoan loan;
  assert(loan.begin(1, 100, false));
  loan.started();
  assert(loan.end(101, true, true, true, true) == LoanEnd::timeout);
  assert(loanMustDefer(LoanEnd::timeout, true));
  assert(loanMustDefer(LoanEnd::release, true));
  assert(loanMustDefer(LoanEnd::suspend, true));
  assert(!loanMustDefer(LoanEnd::suspend, false));
  assert(!loanMustDefer(LoanEnd::role, true));
  assert(!loanMustDefer(LoanEnd::unplug, true));
  assert(loan.end(102, true, false, false, true, false, true, {}, LoanEnd::suspend) == LoanEnd::unplug);
  const LoanFaults fault = {kPortOvercurrent, 0, false};
  assert(loan.end(102, true, true, true, true, false, true, fault, LoanEnd::release) == LoanEnd::overcurrent);
  assert(loan.end(102, true, true, true, true, false, true, {}, LoanEnd::suspend) == LoanEnd::suspend);
  assert(loan.returning());
  loan.deferReturn();
  assert(loan.phase == LoanPhase::host && loan.deadline == 101 && loan.returning());
  loan.parked(true);
  loan.disconnected();
  assert(loan.phase == LoanPhase::parked && !loan.canBegin());
  loan.returned(true, true, true);
  assert(loan.phase == LoanPhase::device && !loan.canBegin());
  loan.disconnected();
  assert(loan.canBegin());
  assert(loan.begin(200, 100, false) && loan.returning());
  loan.parked(false);
  loan.disconnected();
  assert(loan.phase == LoanPhase::held && !loan.canBegin());
}

// G3 (P7): a reverse-VBUS source loan holds its ticket only while PianoPower publishes the charging-settled flag,
// and a Mac (DFP) plugged at boot stays in device mode with no source loan at all.
static void testSourceSettleAndDfp()
{
  PianoUsbcObservation status{};
  status.version = PIANO_USBC_OBSERVATION_VERSION;
  status.owned = status.ready = status.valid = 1;
  status.connector = 1;
  status.generation = 5;
  status.updated_ms = 20;
  status.expires_ms = 200;
  status.ucsi_version = kV1_2;
  status.status_bytes = 9;
  assert(!sourcePowerSettled(status, 20));                     // the flag is not set yet
  status.host_flags = PIANO_USBC_HOST_OWN_BUS_GUARD | PIANO_USBC_HOST_BOARD_ACKED;
  assert(!sourcePowerSettled(status, 20));                     // the board flags alone are not the settle
  status.host_flags |= PIANO_USBC_HOST_POWER_SETTLED;
  assert(sourcePowerSettled(status, 20));
  assert(!sourcePowerSettled(status, 201));                    // outside the freshness window
  assert(!sourcePowerSettled(status, 19));                     // not yet valid
  const auto stale = status;
  assert(sourcePowerSettled(stale, 150));
  status.version--;
  assert(!sourcePowerSettled(status, 20));                     // a foreign version never counts
  status.version++;

  // The settle flag rides the same observation the permit does: the ticket chain is
  // settled flag fresh -> permit requested -> permit committed -> loan. Nothing begins while unsettled.
  status.host_flags |= PIANO_USBC_HOST_SOURCE_LEASE;
  status.source_ticket = 7;
  status.source_expires_ms = 100;
  assert(sourcePowerSettled(status, 20) && piano_usbc_source_valid(&status, 7, 20));

  // (b) the Mac plugged at boot: a DFP that powers the bus. The role decision is device, we sink (vbus 0),
  // needsSource is false — no ticket is ever begun, CP/MiPPS charging is untouched by the host stack.
  PianoUsbcObservation mac{};
  mac.version = PIANO_USBC_OBSERVATION_VERSION;
  mac.owned = mac.ready = mac.valid = 1;
  mac.connector = 1;
  mac.generation = 5;
  mac.updated_ms = 20;
  mac.expires_ms = 200;
  mac.ucsi_version = kV1_2;
  mac.status_bytes = 9;
  mac.status[2] = kModeDefault | (1u << 3) | (kPartnerFlagUsb << 5);   // connected, the partner provides (we sink)
  mac.status[3] = kPartnerDfp << 5;
  PortWitnesses w;
  w.gpioRead = true;
  assert(observePort(w, mac, 20));
  const PortView v = portView(w);
  assert(v.known && v.connected && v.vbus == 0);
  assert(v.role.role == Role::device);
  assert(!hostGate(true, v, false) && !hostGate(true, v, true));   // a DFP never opens the host gate
  const bool realAppleLoan = true;
  const bool needsSource = realAppleLoan && v.vbus == 1;
  assert(!needsSource);                                            // no source loan while we sink
  assert(!sourcePowerSettled(mac, 20));                            // PianoPower never publishes it here (reverseVbus=0)
}

// 12-06 20:xx, pad2 image A (piano-usbhost-qmp-init=1): the no-PAN loan claimed its own USB3 route (lease 0x1) before the gadget
// release; the arbiter then withheld USB2HOST ("not while a USB3 route holds the PIPE") and the re-check after the release refused
// the loan it had just begun (role-witness-changed). Our own bits do not count against us; anyone else's still do. And a failed
// admission that came back to device mode may begin again on the same cable (the RoleSwitch retry), a completed loan may not.
static void testCancelledRelease()
{
  using namespace pianousb;
  for (auto state : {kHoStarting, kHoReclaiming, kHoReleasing}) {
    assert(handoffDecide(state, kAskRelease) == HandoffDo::nothing);
    assert(RoleSwitch::deviceBusy(state) && !handoffCoreFree(true, state));
  }
  assert(!RoleSwitch::deviceBusy(kHoDevice));
  RoleSwitch rs;
  rs.enabled = true;
  ControllerLoan loan;
  rs.step(Role::host, true, 0);
  uint64_t now = 1000;
  for (unsigned i = 0; i < 4; ++i) {
    assert(rs.step(Role::host, true, now) == SwitchAction::toHost && loan.begin(now, 60000, false));
    // Release was withdrawn before the gadget claimed it, or it was reclaimed after a late halt.
    assert(loan.returning());
    loan.returned(true, true, true);
    rs.admission(false, false, loan.phase == LoanPhase::device, now);
    if (!rs.failedThisConnection) loan.retryAdmission();
    assert(rs.deadline() == now + 2000 && rs.connectionFailures == 0);
    assert(rs.deadline() > now && !rs.failedThisConnection && loan.canBegin());
    now = rs.deadline();
    assert(rs.step(Role::host, true, now - 1) == SwitchAction::none);
  }
  assert(rs.step(Role::device, true, now) == SwitchAction::none && !rs.deadline());
  rs.admission(false, false, false, now);
  rs.admission(false, true, true, now);
  rs.admission(false, true, true, now);
  assert(rs.failedThisConnection && rs.connectionFailures == 3);
  rs.detached(now);
  assert(!rs.failedThisConnection && !rs.connectionFailures);
}

static void testOwnLeaseAndRetry()
{
  using pianousbc::admit;
  PianoUsbcPlan plan{};
  plan.version = PIANO_USBC_PLAN_VERSION;
  plan.valid = plan.connected = 1;
  plan.generation = 5;
  plan.epoch = 6;
  plan.partner = kPartnerUfp;
  plan.power = 1;
  plan.lease = 0;
  plan.admitted = admit(plan, 0);
  assert(plan.admitted & PIANO_USBC_FN_USB2HOST);
  plan.lease = 1;                              // our USB3 claim, normal orientation (the live "lease 0x1")
  plan.admitted = admit(plan, 0);
  assert(!(plan.admitted & PIANO_USBC_FN_USB2HOST));   // the arbiter's view: the 20:xx failure
  assert(planWithoutOwnLease(plan, 1).admitted & PIANO_USBC_FN_USB2HOST);   // our own claim does not count
  assert(!(planWithoutOwnLease(plan, 0).admitted & PIANO_USBC_FN_USB2HOST)); // we hold nothing: unchanged
  assert(!(planWithoutOwnLease(plan, 2).admitted & PIANO_USBC_FN_USB2HOST)); // a reverse claim of ours, the word says normal: not ours
  plan.lease = 1 | 4;                          // ours + someone's DP lease: DP4 never beside USB3, USB2HOST is still ours to keep
  plan.admitted = admit(plan, 0);
  assert(planWithoutOwnLease(plan, 1).admitted & PIANO_USBC_FN_USB2HOST);
  plan.lease = 8;                              // our USB2HOST claim (qmp-init=0): the arbiter never withheld for it
  plan.admitted = admit(plan, 0);
  assert(plan.admitted & PIANO_USBC_FN_USB2HOST && planWithoutOwnLease(plan, 8).admitted == plan.admitted);
  plan.lease = 1;
  plan.held = PIANO_USBC_FN_USB2HOST;          // a held controller (boot guard) stays withheld
  plan.admitted = admit(plan, 0);
  assert(!(planWithoutOwnLease(plan, 1).admitted & PIANO_USBC_FN_USB2HOST));
  plan.held = 0;
  plan.partner = kPartnerDfp;                  // the Mac: never admitted, with or without our bits
  plan.admitted = admit(plan, 0);
  assert(!(planWithoutOwnLease(plan, 1).admitted & PIANO_USBC_FN_USB2HOST));
  // the strict gate's no-PAN branch on the live 20:xx state passes with our bits removed
  plan.partner = kPartnerUfp;
  plan.admitted = admit(plan, 0);
  PortWitnesses w;
  w.ucsiReady = true;
  w.ucsiVersion = kV1_2;
  w.ucsi.valid = w.ucsi.connected = w.ucsi.provider = true;
  w.ucsi.partnerType = kPartnerUfp;
  w.ucsi.orientation = -1;
  w.gpioRead = true;
  HostRoute r1, r2;
  assert(!strictHostGate(true, w, false, {}, 5, 20, 0, &r1, false, false, 6, true, &plan));
  const PianoUsbcPlan mine = planWithoutOwnLease(plan, 1);
  assert(strictHostGate(true, w, false, {}, 5, 20, 0, &r1, false, false, 6, true, &mine));
  assert(strictHostGate(true, w, false, {}, 5, 21, 0, &r2, true, false, 6, true, &mine) && r1.matches(r2));

  // the retry latch
  ControllerLoan loan;
  assert(loan.begin(100, 3600000, false));
  loan.returning();
  loan.returned(true, true, true);             // the failed admission came back to device mode
  assert(loan.phase == LoanPhase::device && !loan.begin(200, 3600000, false));   // latched: the old rule
  loan.retryAdmission();
  assert(loan.begin(5200, 3600000, false));    // the RoleSwitch retry may begin
  loan.returning();
  loan.returned(false, false, false);          // held for the boot guard
  loan.retryAdmission();
  assert(loan.phase == LoanPhase::held && !loan.begin(10000, 3600000, false));   // a held controller never retries
}

// pad1 S36p28b 2026-12-13: a return deferred by the DP claim re-ran the END pass ~10 times a second, each with two lines (865 in
// 9 s). One line per loan and reason, the deferral once, a count when it goes through, a new loan logs again.
static void testLoanEndLog()
{
  LoanEndLog log;
  unsigned lines = 0;
  assert(log.admit(LoanEnd::role));
  ++lines;
  assert(log.deferred());
  ++lines;
  for (unsigned pass = 0; pass < 600; ++pass) {
    if (log.admit(LoanEnd::unplug) || pass == 0) ++lines;   // the reason changes once: role -> unplug
    assert(!log.deferred());
  }
  assert(lines == 3 && log.quiet == 599);
  assert(log.settle() == 599 && log.last == LoanEnd::none && !log.deferralNoted);
  // The next loan's same reason is logged again.
  assert(log.admit(LoanEnd::unplug) && !log.admit(LoanEnd::unplug) && log.settle() == 1);
}

static void testStartDetachAndReadmission()
{
  AppleStartWait starting{25000};
  assert(starting.pending(100, true) && starting.until == 25000);
  assert(starting.pending(150, false) && starting.until == 2150);
  assert(starting.pending(1000, true) && starting.until == 2150);
  assert(!starting.pending(2150, true));
  ControllerLoan loan;
  assert(loan.begin(100, 25000, false) && loan.returning());
  loan.returned(false, false, false);
  assert(!loan.canBegin());
  loan.returned(true, true, true);   // the Apple worker completed and could finally be stopped
  loan.retryAdmission();
  assert(loan.canBegin());

  RoleSwitch rs;
  rs.enabled = true;
  assert(rs.step(Role::host, true, 100) == SwitchAction::none);
  assert(rs.step(Role::host, true, 1100) == SwitchAction::toHost);
  rs.rearm(1200);
  assert(rs.step(Role::host, true, 2199) == SwitchAction::none);
  assert(rs.step(Role::host, true, 2200) == SwitchAction::toHost);

  PianoUsbcPlan plan{};
  plan.version = PIANO_USBC_PLAN_VERSION;
  plan.valid = plan.connected = 1;
  plan.generation = 5;
  plan.epoch = 12;
  PanWitness old;
  old.generation = 5;
  old.receivedMs = 125;
  old.port.full = true;
  old.port.mux = kMuxDp4;
  assert(!selectHostPan(plan, old, 5, 0).port.full); // same DSP generation, previous connector epoch
  plan.pan = 1;
  assert(selectHostPan(plan, old, 5, 0).port.full);
}

// Run the port worker's checkpoint progression against the existing Apple
// completion, IRQ gate, connector lease and DWC3 handoff models.
struct ReturnFixture {
  ControllerLoan loan;
  ControllerReturn job;
  RoleSwitch roles;
  ActiveEndpoints apple;
  PianoUsbComboLease combo;
  QmpLoanLease lease;
  ServiceRetirement nub{false, true, true}, controller{false, true, true};
  TerminateResult result = TerminateResult::pending;
  volatile uint32_t dwc3State = pianousb::kHoReleased;
  uint64_t now = 100;
  unsigned terminateCalls = 0, phyDown = 0, roleStores = 0;
  bool hostDma = true, sourceRetired = false, stopOK = true;
  bool superSpeed;

  explicit ReturnFixture(bool ss = false) : superSpeed(ss)
  {
    assert(loan.begin(now, 60000, false));
    claim();
    roles.enabled = true;
    roles.done(SwitchAction::toHost, true);
    loan.started();
  }

  void claim()
  {
    if (superSpeed) {
      assert(lease.claimUsb3(combo, true));
      assert(combo.publishUsb3(true));
    } else assert(lease.claimUsb2Host(combo));
  }

  void unplug()
  {
    loan.disconnected();
    assert(loan.returning());
    job.begin(now, LoanEnd::unplug, false, true, true);
    pass(now);
  }

  void finishApple()
  {
    assert(terminateCalls == 1 && apple.pending == 1);
    assert(apple.irq.enter());
    apple.pending--;
    apple.completed++;
    apple.erdp += 16;
    apple.irq.leave();
    result = TerminateResult::accepted;
  }

  ReturnStep step(ReturnCheckpoint checkpoint)
  {
    using namespace pianousb;
    constexpr auto pending = ReturnStep::pending, passed = ReturnStep::passed, held = ReturnStep::held;
    switch (checkpoint) {
    case ReturnCheckpoint::dp:
      return !lease.usb3 || combo.retireUsb3(true) ? passed : pending;
    case ReturnCheckpoint::launch:
      assert(++terminateCalls == 1 && !apple.irq.quiescing() && hostDma && combo.word());
      apple.pending++;
      return passed;
    case ReturnCheckpoint::terminate:
      if (result == TerminateResult::pending) return pending;
      return result == TerminateResult::accepted ? passed : held;
    case ReturnCheckpoint::retired:
      return nub.retired() && controller.retired() ? passed : pending;
    case ReturnCheckpoint::drain:
      return apple.irq.teardownDrained([] {}) ? passed : pending;
    case ReturnCheckpoint::stop:
      assert(!apple.pending && apple.irq.quiescing() && !apple.irq.inFlight);
      if (!stopOK) return held;
      apple.resets++;
      hostDma = false;
      return passed;
    case ReturnCheckpoint::phy:
      assert(!hostDma && !(combo.word() & PianoUsbComboLease::kDp));
      phyDown += superSpeed;
      return passed;
    case ReturnCheckpoint::role:
      assert(!hostDma && phyDown == unsigned(superSpeed));
      roleStores++;
      return passed;
    case ReturnCheckpoint::source:
      return sourceRetired ? passed : pending;
    case ReturnCheckpoint::reclaim:
      assert(roleStores == 1 && sourceRetired && combo.word());
      assert(handoffClaimReclaim(dwc3State, dwc3State, kAskReclaimFault));
      apple.reclaims++;
      return passed;
    case ReturnCheckpoint::waitReclaim:
      if (dwc3State == kHoReclaiming) return pending;
      return dwc3State == kHoDevice ? passed : held;
    case ReturnCheckpoint::lease:
      assert(dwc3State == kHoDevice);
      lease.releaseUsb2Host(combo);
      return lease.releaseUsb3(combo) ? passed : pending;
    default:
      return passed;
    }
  }

  void pass(uint64_t at)
  {
    now = at;
    if (!job.pending()) return;
    job.advance([this](ReturnCheckpoint cp) { return step(cp); });
    if (job.pending()) {
      assert(loan.phase == LoanPhase::returning && !loan.canBegin() && roles.current == Role::host);
      return;
    }
    const bool done = job.outcome == ReturnStep::passed;
    loan.returned(done, done, done);
    roles.done(SwitchAction::toDevice, done);
  }

  void checkPinned() const
  {
    assert(hostDma && combo.word() && roles.toDevice == 0);
    assert(!apple.resets && !phyDown && !roleStores && !apple.reclaims && dwc3State == pianousb::kHoReleased);
  }
};

static void testResumableReturn()
{
  using namespace pianousb;
  // USB-only detach and USB+DP detach. The dock must drop the pin before
  // Apple retirement is even attempted. USB3 stays changing until reclaim.
  for (const bool dock : {false, true}) {
    ReturnFixture f(dock);
    if (dock) assert(f.combo.claimDp(true, true));
    f.unplug();
    if (dock) {
      assert(f.combo.word() == 0x16 && f.job.checkpoint == ReturnCheckpoint::dp && f.terminateCalls == 0);
      f.pass(300);
      assert(f.job.checkpoint == ReturnCheckpoint::dp && !f.combo.claimDp(true, true));
      f.combo.releaseDp();
      f.pass(400);
      assert(f.combo.word() == 0x12 && !f.combo.claimDp(true, true));
    }
    assert(f.job.checkpoint == ReturnCheckpoint::terminate && f.terminateCalls == 1);
    f.pass(2600);
    f.checkPinned();
    assert(f.apple.irq.enabled() && !f.apple.irq.quiescing());
    // Another attach is processed during the old job; it cannot borrow it.
    f.roles.detached(2600);
    assert(f.roles.step(Role::host, true, 2700) == SwitchAction::none);
    assert(!f.loan.begin(4000, 60000, false));
    const uint64_t originalJob = f.job.began;
    const uint64_t delay = dock ? 3000 : 0;
    if (dock) {
      f.pass(6000);
      f.checkPinned();
      assert(f.terminateCalls == 1 && !f.loan.canBegin());
    }
    f.finishApple();
    f.pass(4100 + delay);
    assert(f.job.began == originalJob && f.job.checkpoint == ReturnCheckpoint::retired);
    // Each of the three retirement predicates independently keeps DMA pinned.
    for (const ServiceRetirement partial : {ServiceRetirement{false, false, false},
                                            ServiceRetirement{true, true, false}, ServiceRetirement{true, false, true}}) {
      f.nub = partial;
      f.controller = {};
      f.pass(f.now + 1);
      f.checkPinned();
      f.nub = {};
      f.controller = partial;
      f.pass(f.now + 1);
      f.checkPinned();
    }
    assert(f.apple.irq.enter());
    f.controller = {};
    f.pass(4200 + delay);
    assert(f.job.checkpoint == ReturnCheckpoint::drain && f.apple.irq.quiescing() && !f.apple.irq.enable([] {}));
    f.checkPinned();
    f.apple.irq.leave();
    f.pass(4300 + delay);
    assert(f.job.checkpoint == ReturnCheckpoint::source && f.apple.resets == 1 && f.roleStores == 1 && f.combo.word());
    f.sourceRetired = true;
    f.pass(4500 + delay);
    assert(f.job.checkpoint == ReturnCheckpoint::waitReclaim && f.dwc3State == kHoReclaiming && f.combo.word());
    f.pass(11000);
    assert(f.terminateCalls == 1 && f.apple.resets == 1 && f.apple.reclaims == 1 && !f.loan.canBegin());
    f.dwc3State = kHoDevice;
    f.pass(12000);
    assert(f.job.checkpoint == ReturnCheckpoint::complete && f.loan.phase == LoanPhase::device && !f.combo.word());
    assert(f.roles.current == Role::device && f.roles.toDevice == 1 && f.roles.step(Role::host, true, 12000) == SwitchAction::toHost);
    assert(f.loan.begin(12000, 60000, false));
    f.claim();
  }

  // A wedged Apple worker leaves the controller usable for its own outstanding
  // completions, and the port worker still handles cable events. The evidence
  // timers run independently of completion and do not replay the launch.
  ReturnFixture never(true);
  never.unplug();
  ReturnMilestones jobMarks, appleMarks;
  for (const auto ms : kTerminateMilestonesMs) {
    never.pass(never.job.began + ms);
    assert(appleMarks.due(ms - 1, kTerminateMilestonesMs) == 0);
    assert(appleMarks.due(ms, kTerminateMilestonesMs) == ms);
  }
  for (const auto ms : kReturnMilestonesMs) {
    never.roles.step(Role::device, false, never.job.began + ms - 1);
    never.loan.disconnected();
    never.pass(never.job.began + ms);
    assert(jobMarks.deadline(never.job.began, kReturnMilestonesMs) == never.job.began + ms);
    assert(jobMarks.due(ms - 1, kReturnMilestonesMs) == 0);
    assert(jobMarks.due(ms, kReturnMilestonesMs) == ms && jobMarks.due(ms, kReturnMilestonesMs) == 0);
    never.checkPinned();
    assert(never.job.checkpoint == ReturnCheckpoint::terminate && never.terminateCalls == 1 && !never.loan.canBegin());
    assert(never.apple.irq.enter());
    never.apple.irq.leave();
  }
  assert(!jobMarks.deadline(never.job.began, kReturnMilestonesMs) && never.combo.word() == 0x12);

  ReturnFixture refused;
  refused.unplug();
  refused.result = TerminateResult::refused;
  refused.pass(200);
  refused.checkPinned();
  assert(refused.loan.phase == LoanPhase::held && refused.roles.current == Role::host && refused.roles.failures == 1);

  ReturnFixture stopFailed;
  stopFailed.unplug();
  stopFailed.finishApple();
  stopFailed.nub = stopFailed.controller = {};
  stopFailed.stopOK = false;
  stopFailed.pass(200);
  stopFailed.checkPinned();
  assert(stopFailed.job.checkpoint == ReturnCheckpoint::stop && stopFailed.loan.phase == LoanPhase::held);
  std::puts("resumable return: 5 scenarios passed (USB-only, USB+DP, never complete, refused, xHCI stop failed)");
}

// ------------------------------------------------------------------ the host session at a UCSI-confirmed detach (PortSession)
// The port manager's pass (PianoUsbHost.cpp portManager) reduced to its session terms: the presence word from committed status,
// PortSession, loanView, the loan's end, the return's bar and the switch. Adapted scenario from onepluspad-2pro-macos 6414644
// host_session.cpp (BSD-2-Clause-Patent).
static unsigned sessionChecks;
#define SCHECK(c) do { ++sessionChecks; if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); std::abort(); } } while (0)

struct HostSessionModel {
  PortSession session;
  RoleSwitch rs;
  ControllerLoan loan;
  pianousb::UsbcPresenceTracker presence;
  HostRoute loanRoute{5, 0, 0, 0, 12};
  uint64_t epoch = 12;
  bool live = false;
  LoanEnd lastEnd = LoanEnd::none;

  HostSessionModel() { rs.enabled = true; }
  // One pass. fresh: the status is fresh (held: PianoPower holds the prior one: fresh for the session, not committed for the word);
  // connected/hostGate: what it says; sourceOK: the source permit (a fresh, verified lease; true for a sink-side loan).
  SwitchAction pass(uint64_t now, bool fresh, bool connected, bool hostGate, bool held = false, bool sourceOK = true)
  {
    const uint32_t word = presence.step(fresh && !held, connected, now);
    const bool hostWitness = fresh && hostGate;   // the switch's witness: fresh only (hostGate(fresh, ...))
    const bool presenceDetach = session.follow(fresh, hostWitness, connected, &word, now);
    if (presenceDetach) rs.detached(now);
    const bool detached = (fresh && !connected) || presenceDetach;
    SwitchAction a = rs.step(hostWitness ? Role::host : Role::device, !detached, now);
    if (detached) loan.disconnected();
    LoanEnd ending = LoanEnd::none;
    if (live) {
      const LoanView lv = loanView(session, fresh, hostWitness, loanRoute.epoch == epoch, presenceDetach, now);
      ending = loan.end(now, lv.relay, lv.connected, lv.hostRole && sourceOK, true, false, true, {}, LoanEnd::none);
      a = ending != LoanEnd::none ? SwitchAction::toDevice : SwitchAction::none;
    }
    if (a == SwitchAction::toHost && loan.canBegin() && loan.begin(now, 60000, false)) {
      loan.started();
      live = true;
      rs.done(a, true, now);
    } else if (a == SwitchAction::toDevice && loan.returning()) {
      loan.returned(true, true, true);
      live = false;
      lastEnd = ending;
      rs.done(a, true);
      rs.failedThisConnection = loanEndBars(ending, loan.diagnostic) && !detached;
      if (ending == LoanEnd::role || ending == LoanEnd::relay) {
        rs.rearm(now);
        loan.retryAdmission();
      }
    }
    return a;
  }
  // A hub (UFP, the partner powers the bus: a sink-side loan) admitted after the debounce.
  void admit(uint64_t &now)
  {
    pass(now, true, true, true);
    now += rs.debounceMs;
    SCHECK(pass(now, true, true, true) == SwitchAction::toHost && live);
  }
};

static void testHostSession()
{
  using P = pianousb::UsbcPresence;
  // (a) A UCSI indication pending past PianoPower's grace (no fresh status) no longer tears a live loan down: the committed view
  // stands for PortSession::kHoldMs; fresh again, the loan goes on (mounted storage stays mounted).
  {
    HostSessionModel m;
    uint64_t now = 1000;
    m.admit(now);
    for (uint64_t t = 100; t <= PortSession::kHoldMs; t += 100) SCHECK(m.pass(now + t, false, false, false) == SwitchAction::none && m.live);
    now += PortSession::kHoldMs;
    SCHECK(m.pass(now + 50, true, true, true) == SwitchAction::none && m.live && m.rs.toDevice == 0);
    // and with PianoPower holding the prior status (fresh, HELD): the same, the word is not touched
    for (unsigned i = 0; i < 20; ++i) SCHECK(m.pass(now += 100, true, true, true, true) == SwitchAction::none && m.live);
    SCHECK(P::detaches(m.presence.word()) == 0);
  }
  // (b) UCSI gone for good: after kHoldMs the loan ends as before ("relay"), the controller back to the debug cable, re-armed.
  {
    HostSessionModel m;
    uint64_t now = 1000;
    m.admit(now);
    const uint64_t last = now;
    while (m.live && now < last + 10000) m.pass(now += 250, false, false, false);
    SCHECK(!m.live && m.lastEnd == LoanEnd::relay && now > last + PortSession::kHoldMs && now <= last + PortSession::kHoldMs + 250);
    SCHECK(!m.rs.failedThisConnection && m.loan.canBegin());
  }
  // (c) A confirmed detach: a fresh empty status ends the loan as an unplug (as before), the connection is not barred, the next
  // partner is admitted after its own debounce; the presence word counts the detach once the empty port stood kConfirmMs.
  {
    HostSessionModel m;
    uint64_t now = 1000;
    m.admit(now);
    SCHECK(m.pass(now += 100, true, false, false) == SwitchAction::toDevice && !m.live && m.lastEnd == LoanEnd::unplug);
    SCHECK(!loanEndBars(LoanEnd::unplug) && loanEndBars(LoanEnd::unplug, true) && loanEndBars(LoanEnd::role) &&
           loanEndBars(LoanEnd::relay) && loanEndBars(LoanEnd::timeout));
    SCHECK(!m.rs.failedThisConnection && m.loan.canBegin());
    m.pass(now += pianousb::UsbcPresenceTracker::kConfirmMs, true, false, false);
    SCHECK(P::empty(m.presence.word()) && P::detaches(m.presence.word()) == 1);
    m.admit(now);
  }
  // (d) A detach the passes never saw as empty (plugged in again within one status read, while UCSI was away): the presence word's
  // count ends the connection all the same; a host decision standing at once waits its own debounce (RoleSwitch::detached).
  {
    HostSessionModel m;
    uint64_t now = 1000;
    m.admit(now);
    m.pass(now += 100, false, false, false);        // UCSI away (held view)
    m.presence.step(true, false, now);              // the tracker saw it empty, committed, long enough (its own passes)
    m.presence.step(true, false, now + pianousb::UsbcPresenceTracker::kConfirmMs);
    now += pianousb::UsbcPresenceTracker::kConfirmMs;
    m.presence.step(false, false, now);             // and away again
    SCHECK(P::detaches(m.presence.word()) == 1);
    SCHECK(m.pass(now += 10, false, false, false) == SwitchAction::toDevice && m.lastEnd == LoanEnd::unplug);
    SCHECK(!m.rs.failedThisConnection && !m.session.connected && !m.session.host);
    const uint64_t back = now += 10;                // the same hub, fresh, at once
    SCHECK(m.pass(back, true, true, true) == SwitchAction::none && !m.live);
    SCHECK(m.pass(back + m.rs.debounceMs - 1, true, true, true) == SwitchAction::none);
    SCHECK(m.pass(back + m.rs.debounceMs, true, true, true) == SwitchAction::toHost && m.live);
  }
  // (e) The arbiter's epoch moves during the hold (a channel loss, a committed partner change): the loan ends (role) whatever the
  // view; a source loan's permit needs a fresh status: no hold for it (the reverse-VBUS invariant), it ends at once.
  {
    HostSessionModel m;
    uint64_t now = 1000;
    m.admit(now);
    m.epoch = 13;
    SCHECK(m.pass(now += 100, false, false, false) == SwitchAction::toDevice && m.lastEnd == LoanEnd::role);
    HostSessionModel s;
    now = 1000;
    s.admit(now);
    SCHECK(s.pass(now += 100, false, false, false, false, false) == SwitchAction::toDevice && s.lastEnd == LoanEnd::role);
  }
  // (f) A stale role report never starts a loan (the gadget's NCM session stays): entering host mode needs a fresh status of a
  // UFP; the held view (or one fresh pass long ago) never admits one, however long it stands.
  {
    HostSessionModel m;
    uint64_t now = 1000;
    m.rs.enabled = false;                            // the switch off while the view said host
    m.pass(now, true, true, true);
    m.rs.enabled = true;
    for (unsigned i = 0; i < 100; ++i) SCHECK(m.pass(now += 100, false, false, false) == SwitchAction::none && !m.live);
    SCHECK(m.session.host && m.loan.canBegin() && m.rs.toHost == 0);   // the view says host, nothing acted on it
    PortView v{};
    v.known = v.connected = true;
    v.role.role = Role::host;
    v.vbus = 0;
    SCHECK(!hostGate(false, v, true) && hostGate(true, v, true));
    PortSession fresh;
    SCHECK(!loanView(fresh, false, true, true, false, 5).hostRole && !loanView(fresh, false, true, true, false, 5).relay);
  }
}

int main()
{
  assert(portStatusChanged(kPortPp, kPortPp | kPortCcs | kPortCsc));
  assert(portStatusChanged(kPortPp | kPortCcs, kPortPp | kPortCsc));
  assert(portStatusChanged(kPortPp, kPortPp | kPortOcc));
  assert(!portStatusChanged(kPortPp | kPortCsc, kPortPp | kPortCsc));
  assert(!portStatusChanged(kPortPp | kPortCsc, kPortPp));
  assert(!portStatusChanged(kPortPp, ~0u));
  assert(returnWatchdogMs(ReturnCheckpoint::terminate, 10) == 100);
  assert(returnWatchdogMs(ReturnCheckpoint::retired, 1999) == 10);
  assert(returnWatchdogMs(ReturnCheckpoint::drain, 2000) == 100);
  assert(returnWatchdogMs(ReturnCheckpoint::waitReclaim, 60000) == 1000);
  testActiveEndpoints();
  testStorageAndSleep();
  testStrictGate();
  testDockCapture();
  testFaultReturn();
  testRepeater();
  testRepeaterTune();
  testSourceSettleAndDfp();
  testCancelledRelease();
  testOwnLeaseAndRetry();
  testLoanEndLog();
  testStartDetachAndReadmission();
  testResumableReturn();
  testHostSession();
  std::printf("b7_loan_host: host session at a UCSI-confirmed detach: %u checks\n", sessionChecks);
  std::puts("b7_loan_host: PASS");
}
