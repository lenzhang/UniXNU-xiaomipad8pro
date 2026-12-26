// SPDX-License-Identifier: GPL-2.0-or-later
// PianoUsbHost levels 3 and 4 (docs/drivers/usb-host.md H3/H4): what the port's witnesses say together, and the role switch between
// PianoDwc3's device mode and our host mode. Portable, no I/O (host tests in tests/ucsi_host.cpp).
//   witnesses  UCSI's GET_CONNECTOR_STATUS (PianoPower snapshot: connected, partner type, power direction, the 2.x orientation bit), the
//              DSP's port notification (owner 0x800c: orientation and mux state), gpio61 (pmic-glink's orientation line, read at each
//              status as ucsi_glink reads it: high = reverse, meaningful only with a cable in), the PMIC's Type-C block when SPMI is
//              ours (not with PianoPower running: one observer channel serves one reader). The role is decideRole()'s
//              (UsbHostSurvey.h): UCSI's partner type first, a UFP (or a powered cable + UFP) -> host, a DFP -> device, nothing ->
//              device (the debug cable always finds PianoDwc3 armed).
//   switch     piano-usbhost-handoff=0: the decision is published and logged as "would switch", nothing is written).
//              On: host once the decision has read host for the debounce (1 s: a dock's data-role swap settles first), device at
//              once when it reads anything else (an unplug gives the port back to the debug cable without delay); a failed host
//              admission is tried again after kHostRetryMs, at most kHostRetries times per connection, then not until the partner
//              goes away (12-06 pad2: one missed permit left the keyboard dead until a replug).
//   session    what a live loan's end acts on (PortSession): the committed view, held for at most kHoldMs while no status is fresh;
//              a detach UCSI confirmed (UsbcPresence.h, PianoDwc3's word, which the port manager publishes) ends the connection.
//              Entering host mode still needs a fresh status (the switch's witness), never the held view.
#pragma once
#include "UsbHostSurvey.h"
#include "Ucsi.h"
#include "../PianoDwc3/UsbHandoff.h"
#include "UsbcPresence.h"   // package/PianoDwc3: the USB-C presence word (this kext writes it, PianoDwc3 reads it)
#include "../include/PianoUsbcContract.h"
#include "../include/PianoUsbcArbiter.h"

namespace pianousbhost {

struct PortWitnesses {
  bool ucsiReady = false;            // the UCSI client is ready and its status valid
  uint16_t ucsiVersion = 0;
  pianoucsi::ConnectorStatus ucsi;
  bool panSeen = false;              // a port notification for port 0 since the generation began
  pianoucsi::PortNotification pan;
  bool gpioRead = false, gpioHigh = false;
  bool typecValid = false;
  TypecView typec;
};

// Use only the owner's committed snapshot; expired/invalid data cannot leave
// an old host-role witness armed. UCSI 1.x does not report orientation.
inline bool observePort(PortWitnesses &w, const PianoUsbcObservation &s, uint64_t now)
{
  w.ucsiReady = piano_usbc_observation_fresh(&s, now);
  w.ucsiVersion = s.ucsi_version;
  w.ucsi = w.ucsiReady ? pianoucsi::decodeStatus(s.status, s.status_bytes, s.ucsi_version)
                       : pianoucsi::ConnectorStatus();
  return w.ucsiReady;
}

struct PortView {
  RoleDecision role;
  bool known = false;                // some witness says whether a cable is in
  bool connected = false;
  int vbus = -1;                     // 1 we source VBUS (UCSI: provider; PMIC: source mode), 0 we sink, -1 unknown
  unsigned ucsiO = 0, panO = 0, gpioO = 0, pmicO = 0;   // each witness: 0 unknown, 1 normal, 2 reverse
  unsigned orientation = 0;          // the first known of UCSI (2.x), the port notification, gpio61, the PMIC
  bool orientationKnown = false, agree = true;
};

inline unsigned witness(int o) { return o == 0 ? 1 : o == 1 ? 2 : 0; }

inline PortView portView(const PortWitnesses &w)
{
  PortView v;
  RoleInput in;
  in.ucsiValid = w.ucsiReady && w.ucsi.valid;
  in.ucsiConnected = w.ucsi.connected;
  in.ucsiPartner = w.ucsi.partnerType;
  in.typecValid = w.typecValid;
  in.typec = w.typec;
  v.role = decideRole(in);
  if (in.ucsiValid) {
    v.known = true;
    v.connected = w.ucsi.connected;
    if (v.connected) v.vbus = w.ucsi.provider ? 1 : 0;
  } else if (w.typecValid) {
    v.known = true;
    v.connected = w.typec.attached;
    if (v.connected) v.vbus = w.typec.sourceMode ? 1 : 0;
  } else if (w.panSeen) {
    v.known = true;
    v.connected = w.pan.mux != pianoucsi::kMuxNone;
  }
  if (!v.connected) return v;
  v.ucsiO = in.ucsiValid ? witness(w.ucsi.orientation) : 0;
  v.panO = w.panSeen && w.pan.mux != pianoucsi::kMuxNone ? witness(pianoucsi::portOrientation(w.pan.orientation)) : 0;
  v.gpioO = w.gpioRead ? (w.gpioHigh ? 2 : 1) : 0;
  v.pmicO = w.typecValid && w.typec.attached ? w.typec.cc : 0;
  const unsigned seen[4] = {v.ucsiO, v.panO, v.gpioO, v.pmicO};
  for (unsigned s : seen) {
    if (!s) continue;
    if (!v.orientation) v.orientation = s;
    else if (s != v.orientation) v.agree = false;
  }
  v.orientationKnown = v.orientation != 0;
  return v;
}

// The real path's host gate (U1, the first real-device session; the port manager in PianoUsbHost.cpp): a fresh owner snapshot, a cable in, the decision host
// (UCSI: the partner is a UFP, or a powered cable + UFP) and a known power direction. By default only while we source VBUS (an OTG
// adapter, a bus-powered device: usb-host.md section 6.4); sinkHost (piano-usbhost-sinkhost=1) also while the partner powers the bus
// (a hub or dock with PD pass-through after its data-role swap, section 6.1). The Mac is a DFP: its decision is device either way.
inline bool hostGate(bool fresh, const PortView &v, bool sinkHost)
{
  if (!fresh || !v.known || !v.connected || v.role.role != Role::host) return false;
  return v.vbus == 1 || (sinkHost && v.vbus == 0);
}

// The command owner must have finished this generation's OTG board setup
// and armed its charging guard. These flags carry no electrical readback.
inline bool observedHostPowerReady(const PianoUsbcObservation &s, uint64_t now)
{
  constexpr uint32_t required = PIANO_USBC_HOST_OWN_BUS_GUARD | PIANO_USBC_HOST_BOARD_ACKED;
  return s.generation && piano_usbc_observation_fresh(&s, now) && (s.host_flags & required) == required;
}

// G3 (P7): a reverse-VBUS source loan may ask for or hold its permit only while PianoPower publishes the
// charging-settled flag: the daily CP/MiPPS stack has quiesced (no pump session holding the source, no MiPPS
// work in flight, no codec write pending) and the reverse gate may arm the boost. Without it the loan waits
// — charging keeps running until the settle completes, then the loan proceeds; nothing is ever refused.
inline bool sourcePowerSettled(const PianoUsbcObservation &s, uint64_t now)
{
  return piano_usbc_observation_fresh(&s, now) && (s.host_flags & PIANO_USBC_HOST_POWER_SETTLED) != 0;
}

// PAN is event-driven. Its own receipt time and generation bound how long a report
// can authorize host mode, even if the UCSI status continues to refresh.
constexpr uint64_t kPanFreshMs = 30000;
struct PanWitness {
  pianoucsi::PortNotification port;
  uint32_t generation = 0;
  uint64_t receivedMs = 0;
};

inline PanWitness receivePan(const uint8_t *data, uint32_t length, uint32_t generation, uint64_t now)
{
  using namespace pianoucsi;
  // The pmic_glink header type is 1 or 2: the SM8750 firmware sends PMIC_GLINK_NOTIFY (2) for PANs (dock capture 2026-12-13);
  // Linux dispatches by owner only (pmic_glink_altmode_callback). The arbiter and PianoDp take both as well.
  if (!data || length < 21) return {}; // through the route byte, before any load
  const uint32_t type = get32(data + 4);
  if (type != kTypeRequest && type != kTypeNotify) return {};
  const auto port = decodePort(data, length);
  if (!port.full || port.port != 0) return {};
  return {port, generation, now};
}

// A live loan's route. Stage C0 (G6): the mux is NOT part of it. A dock that enters DP after the USB start moves the PAN mux among
// USB3 / DP4 / USB3+DP2, which only re-plans the SS lanes; the UTMI host keeps its D+/D- pair. The route is the owner generation, the
// arbiter's connector epoch (a committed detach, partner or power-direction change bumps it), the power direction and the orientation.
struct HostRoute {
  uint32_t generation = 0;
  int vbus = -1;
  unsigned orientation = 0, mux = 0;   // mux: logged only
  uint64_t epoch = 0;                  // the arbiter's connector epoch (0: no plan)

  bool matches(const HostRoute &other) const
  {
    return generation == other.generation && epoch == other.epoch && vbus == other.vbus && orientation == other.orientation;
  }
};

// The PAN the arbiter committed to the current connector epoch (PianoUsbcArbiter.h): the same generation, mux and orientation as
// this driver's own PAN witness. Such a PAN admits a host without the 30 s receipt age (G7): a dock that was plugged long before the
// host switch was turned on, or a host re-admitted on the same connection, need no fresh PAN (the DSP sends PANs only on changes).
inline bool planCommitsPan(const PianoUsbcPlan &plan, const PanWitness &pan, uint32_t generation)
{
  const unsigned orientation = pan.port.orientation <= 1 ? pan.port.orientation : 2;
  return plan.version == PIANO_USBC_PLAN_VERSION && plan.valid && plan.pan && plan.connected && generation &&
         plan.generation == generation && pan.generation == generation && plan.mux == pan.port.mux &&
         plan.orientation == orientation;
}

inline PanWitness selectHostPan(const PianoUsbcPlan &plan, const PanWitness &pan,
                                uint32_t generation, uint64_t panAfter)
{
  const bool noPanThisEpoch = plan.version == PIANO_USBC_PLAN_VERSION && plan.valid && plan.epoch &&
                             plan.generation == generation && !plan.pan;
  if (noPanThisEpoch || (!plan.pan && (pan.generation != generation || pan.receivedMs < panAfter))) return {};
  return pan;
}

// The UTMI host's mux values: USB3 only, DP 4 lanes (pin C/E: the SS lanes go to DP, D+/D- stay), USB3 + DP 2 lanes (C0, G5).
inline bool hostMuxAllowed(uint8_t mux)
{
  using namespace pianoucsi;
  return mux == kMuxUsb3 || mux == kMuxDp4 || mux == kMuxUsb3Dp;
}

// This loan's own claim on the lease word is not a competitor. The arbiter withholds USB2HOST while a USB3 route holds the PIPE
// (PianoUsbcArbiter.h admit); with piano-usbhost-qmp-init=1 that route is this loan's own SuperSpeed claim, taken just before the
// gadget release. Without this the no-PAN re-check after the release refused its own loan (12-06 20:xx, pad2 image A: "usb-a2d loan
// FAIL step=role-witness-changed" 1 ms after "hand-off: release: released", lease 0x1). OWN: the bits this worker holds; a word that
// lacks any of them (not ours any more) changes nothing. Only the USB2HOST admission is recomputed; DP and the held marks stay.
inline PianoUsbcPlan planWithoutOwnLease(PianoUsbcPlan plan, uint32_t own)
{
  if (!own || (plan.lease & own) != own) return plan;
  PianoUsbcPlan mine = plan;
  mine.lease &= ~own;
  plan.admitted = uint8_t(plan.admitted | (pianousbc::admit(mine, 0) & PIANO_USBC_FN_USB2HOST));
  return plan;
}

// The strict host gate. With a full PAN of this generation: exactly the old path (the mux from the PAN, the USB partner flag, the
// PAN's orientation plus one independent witness). Without any PAN (nopan, the USBHOST-GATE fix): this firmware sends PANs only on
// altmode events (USBHOST-GATE.md §2/§3), so a plain non-PD OTG UFP gets none — admit it on the arbiter's committed plan instead,
// which for the current epoch already means a UFP partner, a known power direction, no PAN of the epoch and no USB3 route holding
// the PIPE (PianoUsbcArbiter.h admit). The route carries the plan's epoch, so any committed detach, partner or power change ends
// the loan at once. A DFP, a debug or an audio accessory never passes (the plan does not admit USB2HOST for them, and the legacy
// role decision keeps them in device mode). gpio61 is required specifically: with UCSI 1.10 and the PMIC gone it is the only
// independent orientation witness left. noPanAdmit (optional) reports that this admission took the no-PAN branch.
inline bool strictHostGate(bool fresh, PortWitnesses w, bool sinkHost, const PanWitness &pan,
                           uint32_t generation, uint64_t now, uint64_t panAfter, HostRoute *route = nullptr,
                           bool loanActive = false, bool epochCommitted = false, uint64_t epoch = 0,
                           bool nopan = false, const PianoUsbcPlan *plan = nullptr, bool *noPanAdmit = nullptr)
{
  using namespace pianoucsi;
  uint64_t routeEpoch = epoch;
  uint8_t routeMux = 0;
  bool noPan = false;
  if (pan.port.full) {
    // PAN reports changes, so a quiet cable may outlive the admission age.
    // A live loan still requires the same connector epoch and fresh UCSI. A PAN the arbiter committed to this epoch needs no age.
    if (!generation || pan.generation != generation || pan.receivedMs < panAfter ||
        now < pan.receivedMs || (!loanActive && !epochCommitted && now - pan.receivedMs >= kPanFreshMs)) return false;
    if (!hostMuxAllowed(pan.port.mux)) return false;
    // The USB data witness, as in the no-PAN branch below: the partner's USB flag, else the partner type itself (Linux
    // ucsi_partner_change hosts a UFP / powered cable + UFP on the type alone; this firmware's flags byte is unreliable).
    if (!w.ucsiReady || !w.ucsi.valid ||
        (!(w.ucsi.partnerFlags & kPartnerFlagUsb) && w.ucsi.partnerType != kPartnerUfp && w.ucsi.partnerType != kPartnerCableUfp))
      return false;
    w.pan = pan.port;
    w.panSeen = true;
    routeMux = pan.port.mux;
  } else {
    // The no-PAN branch: the driver holds no PAN of this generation (it never weakens a PAN path) and the switch asks for the
    // fallback. The arbiter's committed plan, version-current and of this generation, must admit USB2HOST for an epoch that has
    // truly never seen a PAN, and carry the USB data witness: the partner's USB flag, else the partner type itself (UFP or a
    // powered cable + UFP — the single witness Linux and Android host this plug on, ucsi_partner_change).
    if (!nopan || !plan || !generation || plan->version != PIANO_USBC_PLAN_VERSION || !plan->valid || !plan->connected ||
        plan->generation != generation || plan->epoch == 0 || plan->epoch != epoch || plan->pan ||
        !(plan->admitted & PIANO_USBC_FN_USB2HOST) ||
        (!plan->usb_partner && plan->partner != kPartnerUfp && plan->partner != kPartnerCableUfp))
      return false;
    routeEpoch = plan->epoch;
    noPan = true;
  }
  const PortView v = portView(w);
  if (!hostGate(fresh, v, sinkHost) || !v.orientationKnown || !v.agree) return false;
  if (pan.port.full) {
    if (!v.panO || !(v.gpioO || v.ucsiO || v.pmicO)) return false;
  } else if (!v.gpioO) {
    return false;  // no PAN: gpio61 is the one independent witness (UCSI 1.10 gives no orientation, the PMIC is PianoPower's)
  }
  if (route) *route = {generation, v.vbus, v.orientation, routeMux, routeEpoch};
  if (noPan && noPanAdmit) *noPanAdmit = true;
  return true;
}

// ------------------------------------------------------------------------------------------------------------ the session
// The port as a live host loan follows it (adapted from onepluspad-2pro-macos 6414644 PortSession, BSD-2-Clause-Patent). Linux sets
// the USB role only from a connector status read after a connector change (ucsi.c ucsi_handle_connector_change ->
// ucsi_partner_change) or at UCSI's registration; a command's completion, a failed read or the PPM going away leave it. So a fresh
// status replaces the committed view and one that is not fresh (PianoPower holding a status while an indication resolves past its
// grace, a stale contract) leaves it standing, here for at most kHoldMs: a UCSI that stays away gives the port back to the debug
// cable as before (LoanEnd::relay). The presence word's detach count (UsbcPresence.h) ends the connection, also when no pass saw the
// port empty. Only the end of a live loan reads the held view; entering host mode needs the switch's fresh witness.
struct PortSession {
  static constexpr uint64_t kHoldMs = 3000;
  bool host = false;                 // the last fresh pass's host witness (the loan's own: route and gate)
  bool connected = false;            // and whether a partner was in
  bool seenFresh = false;
  uint64_t freshMs = 0;              // that pass
  bool counted = false;              // the presence word was read
  uint32_t detaches = 0;             // its detach count then

  // One pass. fresh: this pass's status is fresh; hostNow/connectedNow: what it says (ignored when not fresh). presence: the word
  // as published this pass (nullptr: none). Whether a confirmed detach came since the last pass.
  bool follow(bool fresh, bool hostNow, bool connectedNow, const uint32_t *presence, uint64_t now)
  {
    if (fresh) {
      host = hostNow;
      connected = connectedNow;
      seenFresh = true;
      freshMs = now;
    }
    if (!presence) return false;
    const uint32_t n = pianousb::UsbcPresence::detaches(*presence);
    const bool detached = counted && n != detaches;
    counted = true;
    detaches = n;
    if (detached) host = connected = false;   // the partner the view described is gone
    return detached;
  }
  // The held view still stands (a fresh pass within kHoldMs).
  bool standing(uint64_t now) const { return seenFresh && now >= freshMs && now - freshMs <= kHoldMs; }
};

// What a live loan's end (ControllerLoan::end) is given this pass. fresh: the status is fresh; liveHost: the loan's full witness
// this pass (the gate, the same route); epochSame: the arbiter's connector epoch and the owner generation are still the loan's (an
// epoch change ends the loan whatever the view: a committed detach, partner or power change, a channel loss); detached: a detach
// UCSI confirmed this pass. The source permit and the lanes stay the caller's, checked every pass.
struct LoanView {
  bool relay, connected, hostRole;
};
inline LoanView loanView(const PortSession &s, bool fresh, bool liveHost, bool epochSame, bool detached, uint64_t now)
{
  if (fresh) return {true, s.connected && !detached, liveHost && !detached};
  const bool standing = s.standing(now);
  return {standing, standing && s.connected && !detached, standing && s.host && epochSame && !detached};
}

inline const char *powerName(int vbus)
{
  return vbus == 1 ? "we source VBUS" : vbus == 0 ? "we sink (the partner powers the bus)" : "power direction unknown";
}

// ------------------------------------------------------------------------------------------------------------ the switch
enum class SwitchAction : uint8_t { none, toHost, toDevice };
inline const char *actionName(SwitchAction a)
{
  return a == SwitchAction::toHost ? "to host" : a == SwitchAction::toDevice ? "to device" : "none";
}

struct RoleSwitch {
  static constexpr uint32_t kHostRetries = 2;      // a failed host admission is tried again this often per connection
  static constexpr uint64_t kHostRetryMs = 5000;   // after this backoff (the source permit's settle, a slow firmware reading)
  bool enabled = false;
  uint32_t debounceMs = 1000;
  Role current = Role::device;       // the controller's role as we left it (device: PianoDwc3's or the firmware's)
  Role wanted = Role::device;
  uint64_t wantedSince = 0;
  bool failedThisConnection = false; // host attempts failed past the retries: not again until the partner goes away
  uint32_t connectionFailures = 0;   // failed host attempts on this connection
  bool deferred = false;             // the device side asked us to wait (PianoDwc3 still starting): retry at deferUntil
  uint64_t deferUntil = 0;
  uint32_t toHost = 0, toDevice = 0, failures = 0, wouldSwitch = 0;

  // The decision of this moment (none: device mode stays armed, as device), whether a cable is in. Returns what to do now.
  SwitchAction step(Role decided, bool connected, uint64_t now)
  {
    const Role want = connected && decided == Role::host ? Role::host : Role::device;
    if (want != wanted) {
      wanted = want;
      wantedSince = now;
      deferred = false;
      if (want == Role::host && current == Role::device && !enabled) wouldSwitch++;
    }
    if (!connected) {
      failedThisConnection = false;
      connectionFailures = 0;
    }
    if (current == Role::host && wanted != Role::host) return SwitchAction::toDevice;
    if (current == Role::device && wanted == Role::host && enabled && !failedThisConnection && now - wantedSince >= debounceMs &&
        (!deferred || now >= deferUntil))
      return SwitchAction::toHost;
    return SwitchAction::none;
  }
  // The action's outcome. A host attempt that failed leaves the controller in device mode (the kext returned it); it is tried
  // again at now + kHostRetryMs while retries are left on this connection.
  void done(SwitchAction a, bool ok, uint64_t now = 0)
  {
    deferred = false;
    if (a == SwitchAction::toHost) {
      if (ok) {
        current = Role::host;
        toHost++;
        connectionFailures = 0;
      } else {
        failures++;
        if (++connectionFailures > kHostRetries) {
          failedThisConnection = true;
        } else {
          deferred = true;
          deferUntil = now + kHostRetryMs;
        }
      }
    } else if (a == SwitchAction::toDevice) {
      if (ok) {
        current = Role::device;
        toDevice++;
      } else failures++;
    }
  }
  // Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4
  // drivers/soc/usb/host/Sm8750UsbHost/PortRole.h (BSD-2-Clause-Patent)
  // Copyright (c) 2026 Leo Zhang
  // No loan took place. Only a proven device return qualifies. A real
  // start failure still spends the existing per-connection budget.
  static bool deviceBusy(uint32_t state)
  {
    return state == pianousb::kHoStarting || state == pianousb::kHoReclaiming || state == pianousb::kHoReleasing;
  }

  void admission(bool started, bool lent, bool deviceReturned, uint64_t now)
  {
    if (!started && !lent && deviceReturned) defer(now + 2000);
    else done(SwitchAction::toHost, started, now);
  }

  // The device side is not ready to hand over yet: ask again later.
  void defer(uint64_t until)
  {
    deferred = true;
    deferUntil = until;
  }
  void rearm(uint64_t now)
  {
    wantedSince = now;
    failedThisConnection = false;
    connectionFailures = 0;
    deferred = false;
  }
  // A detach UCSI confirmed (PortSession): the next connection starts clean, and a host decision standing at once (a partner plugged
  // in again within one status read) waits its own debounce (onepluspad-2pro-macos 6414644 RoleSwitch::detached).
  void detached(uint64_t now) { rearm(now); }
  // When step() must run again on its own (the debounce's end, a deferred retry); 0 none.
  uint64_t deadline() const
  {
    if (!enabled || current != Role::device || wanted != Role::host || failedThisConnection) return 0;
    const uint64_t t = wantedSince + debounceMs;
    return deferred && deferUntil > t ? deferUntil : t;
  }
};

}  // namespace pianousbhost
