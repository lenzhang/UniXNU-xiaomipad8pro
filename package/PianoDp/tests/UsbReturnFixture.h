// SPDX-License-Identifier: GPL-2.0-or-later
// The connect-retry fixture compiles these USB worker methods from PianoUsbHost.cpp.
// IOKit and hardware acknowledgements are supplied by the test clock.
#pragma once

using namespace pianousbhost;
using namespace pianousb;

struct PianoUsbHostNub : IOService {
  unsigned refs = 1;
  bool *destroyed = nullptr;
  void retain() { ++refs; }
  void release() { if (!--refs && destroyed) { *destroyed = true; delete this; } }
  bool terminate(unsigned) { CHECK(refs && (!destroyed || refs == 1)); return true; }
};
PianoUsbHostNub *gNub, *gAppleXhci;
using IOOptionBits = unsigned;
using wait_result_t = int;
using thread_t = void *;
constexpr unsigned kIOServiceSynchronous = 1, kIOServiceRequired = 2, KERN_SUCCESS = 0;
void (*terminateWorker)(void *, wait_result_t);
void *terminateContext;
unsigned terminateLaunches, workerKicks;
int kernel_thread_start(decltype(terminateWorker) fn, void *context, thread_t *thread)
{
  CHECK(!terminateWorker);
  ++terminateLaunches;
  terminateWorker = fn;
  terminateContext = context;
  *thread = context;
  return KERN_SUCCESS;
}
void runTerminate()
{
  CHECK(terminateWorker);
  const auto fn = terminateWorker;
  terminateWorker = nullptr;
  void *context = terminateContext;
  terminateContext = nullptr;
  fn(context, 0);
}
thread_t current_thread() { return nullptr; }
void thread_set_thread_name(thread_t, const char *) {}
void thread_deallocate(thread_t) {}
void kickPortWorker() { ++workerKicks; }
void portHoldEnd() {}
bool loanMediaPresent() { return false; }
void note(const char *, ...) {}

ControllerLoan gLoan;
uint64_t gReleaseState;
uint32_t gAppleStarted;
struct { NubIrqGate gate; unsigned overcurrent = 0; } gNubIrq;
bool spiCallbackInFlight;
void nubSyncLine() {}
bool nubRouteDrained() { return !spiCallbackInFlight; }
struct { bool glueClocked() const { return true; } } gHal;
struct QmpSession { bool tried = true, locked = true, flipped = false; };
struct LiveHost {
  QmpSession qmp;
  int x = 0, pr = 0, sw = 0;
  bool appleStartPending = false, active = true;
} gLive;
bool sleeping, sleepAtReclaim;
bool hostSleeping() { return sleeping; }
unsigned stops, reclaims;
volatile uint32_t dwc3State = kHoDevice;
void (*reclaimWake)();
bool appleStop(int)
{
  CHECK(gNub->inactive && gAppleXhci->inactive && gNubIrq.gate.quiescing() && !gNubIrq.gate.inFlight);
  CHECK(!spiCallbackInFlight);
  ++stops;
  return true;
}
bool stopProbe(int *) { CHECK(false); return false; }
void qmpDownLogged(QmpSession &qmp) { CHECK(stops == 1 && !gLive.active); qmp.tried = qmp.locked = false; }
bool hostEnd(void *, int, bool) { CHECK(!gLive.qmp.tried); return true; }
bool liveRestoreRepeater(LiveHost &) { return true; }
struct SourceLease {
  unsigned ticket = 0;
  void revoke() {}
  bool check() const { return true; }
  bool confirmRetired() const { if (sleepAtReclaim) sleeping = true; return true; }
};
uint32_t dwc3Ask(uint32_t ask, unsigned, void (*wake)() = nullptr)
{
  if (handoffIsReclaim(ask)) {
    CHECK(!sleeping && !gLive.active && piano_usbc_combo_lease.usb3Changing());
    CHECK(handoffClaimReclaim(dwc3State, dwc3State, ask));
    CHECK(wake && !reclaimWake);
    reclaimWake = wake;
    ++reclaims;
  }
  return dwc3State;
}
struct ReturnDiagnostics {
  uint32_t serial = 1, dwc3State = kHoReleased;
  uint64_t terminateAt = 0;
  ReturnCheckpoint last = ReturnCheckpoint::complete;
};
void reportReturnWait(IOService *, ControllerReturn &, ReturnDiagnostics &, SourceLease &, bool) {}
void publishReturn(IOService *, ControllerReturn &, ReturnDiagnostics &, SourceLease &, const char *) {}
void publishReturnApple(IOService *, uint32_t, bool) {}
void publishReturnHardware(IOService *, ControllerReturn &, ReturnDiagnostics &, bool) {}

#include "UsbReturnMethods.inc"

struct UsbPort {
  PianoUsbHostNub nub, xhci;
  ControllerReturn job;
  ReturnDiagnostics diagnostics;
  SourceLease source;
  QmpLoanLease lease;
  RoleSwitch role;
  HostRoute loanRoute;
  PanWitness pan;
  pianousbc::Arbiter arbiter;
  bool connected = true;

  UsbPort()
  {
    gNub = &nub;
    gAppleXhci = &xhci;
    role.enabled = true;
    CHECK(gNubIrq.gate.enable([] {}));
  }

  void sample(uint64_t at)
  {
    clockMs = at;
    // Model the ordinary successful UCSI status refreshes, with no extra PAN.
    auto &s = dpSample.ucsi;
    s.version = PIANO_USBC_OBSERVATION_VERSION;
    s.owned = s.ready = s.valid = s.generation = s.connector = 1;
    s.ucsi_version = pianoucsi::kV2_0;
    s.status_bytes = 11;
    s.updated_ms = at;
    s.expires_ms = at + 10000;
    s.host_flags = PIANO_USBC_HOST_OWN_BUS_GUARD | PIANO_USBC_HOST_BOARD_ACKED;
    s.status[2] = connected ? 0x28 : 0; // UFP partner, USB, we sink VBUS.
    s.status[3] = connected ? pianoucsi::kPartnerUfp << 5 : 0;
    arbiter.ucsi(s, at);
    dpSample.epoch = dpSample.pending_epoch = arbiter.epoch();
    dpSample.committed_status_request = ++dpSample.status_request;
  }

  void notify(PianoDp &dp, const uint8_t (&data)[32])
  {
    CHECK(arbiter.pan(data, sizeof data, clockMs));
    pan = receivePan(data, sizeof data, dpSample.ucsi.generation, clockMs);
    PianoPortEvent event{.sequence = arbiter.plan().pans, .length = sizeof data, .data = {}};
    std::memcpy(event.data, data, sizeof data);
    dp.portEvent(&dp, &event);
  }

  void pass()
  {
    const auto &status = dpSample.ucsi;
    PortWitnesses witness;
    witness.gpioRead = true;
    CHECK(observePort(witness, status, clockMs));
    arbiter.refresh(piano_usbc_combo_lease.word(), {});
    const auto plan = arbiter.plan();
    HostRoute route;
    const auto candidate = selectHostPan(plan, pan, status.generation, 0);
    const bool host = observedHostPowerReady(status, clockMs) &&
        strictHostGate(true, witness, true, candidate, status.generation, clockMs, 0, &route, gLive.active,
                       planCommitsPan(plan, candidate, status.generation), plan.epoch);
    const auto action = role.step(host ? Role::host : Role::device, connected, clockMs);
    if (!connected) gLoan.disconnected();
    if (action == SwitchAction::toHost && gLoan.canBegin()) {
      CHECK(lease.claimUsb3(piano_usbc_combo_lease, route.orientation == 2));
      CHECK(gLoan.begin(clockMs, 60000, false));
      CHECK(handoffDecide(dwc3State, kAskRelease) == HandoffDo::release);
      dwc3State = kHoReleased;
      CHECK(handoffCoreFree(true, dwc3State));
      CHECK(piano_usbc_combo_lease.publishUsb3(route.orientation == 2));
      loanRoute = route;
      gLive.active = true;
      gLoan.started();
      role.done(action, true);
    } else if (action == SwitchAction::toDevice && gLoan.returning()) {
      job.begin(clockMs, LoanEnd::unplug, false, !connected, true);
    }
    if (job.pending()) advanceReturn(nullptr, job, diagnostics, source, lease, role, !connected, loanRoute, route);
  }
};
