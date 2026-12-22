// SPDX-License-Identifier: GPL-2.0-or-later
// Host tests of the UCSI codec, shared connector observations and role switch.
#include "PortRole.h"
#include "ControllerLoan.h"
#include "UsbHostLog.h"
#include "../../PianoPower/UsbcObservation.h"
#include <cstdio>
#include <cstring>
#include <deque>
#include <vector>

using namespace pianoucsi;
using pianousbhost::PortView;
using pianousbhost::PortWitnesses;
using pianousbhost::Role;
using pianousbhost::RoleSwitch;
using pianousbhost::SwitchAction;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

// ----------------------------------------------------------------------------------------------------------- the PPM model
struct Ppm {
  uint16_t version = kV1_1;     // tonight's PPM answered version 1.10 with a 48-byte buffer
  uint32_t buffer = kBufferV1;
  uint32_t cci = 0;
  uint8_t messageIn[256] = {};
  uint64_t lastControl = 0;
  uint64_t ntfy = 0;            // the notifications enabled
  bool resetLatched = false;    // RESET_COMPLETE latched from before (a PPM reset nobody acknowledged)
  // behaviour switches
  bool notifyCommands = true;   // notify command/ack completions when enabled (the DSP may not: the client polls then)
  unsigned busyReads = 0;       // the next N reads show BUSY
  unsigned resetReads = 0;      // RESET_COMPLETE only after N reads following PPM_RESET
  bool dropWrites = false;      // answer no write (a stuck PPM)
  bool refuseWrites = false;    // answer writes with return code 1
  bool uorRejected = false;     // SET_UOR ends with ERROR, GET_ERROR_STATUS: swap rejected
  bool uorUnsupported = false;
  unsigned statusLength = 0;   // override CCI length while leaving the mailbox contents intact
  // the connector
  struct Con {
    bool connected = false, provider = false;
    uint8_t partner = 0, flags = 0, mode = 0;
    uint16_t change = 0;        // bits accumulated since the last acknowledgement
    bool pending = false;       // a change to report in the CCI
    int orientation = 0;        // 2.x only
  } con;
  uint16_t error = 0;
  unsigned connectorsReported = 1;
  // traffic
  std::deque<std::vector<uint8_t>> out;   // to PianoPower
  std::vector<uint8_t> commands;          // every command written, in order
  std::vector<uint64_t> controls;
  unsigned reads = 0, writes = 0, resetsSeen = 0, notifies = 0;
  bool inReset = false;
  unsigned readsSinceReset = 0;

  void notify()
  {
    std::vector<uint8_t> m(kHeader + 12, 0);
    put32(&m[0], kOwner);
    put32(&m[4], kTypeRequest);
    put32(&m[8], kOpNotify);
    put32(&m[12], cci);
    out.push_back(m);
    notifies++;
  }
  // The CCI's connector field: a pending change, shown while no command is being reported over it.
  void showChange()
  {
    cci &= ~0xfeu;
    if (con.pending) cci |= 1u << 1;
  }
  void handleRead()
  {
    reads++;
    if (inReset) {
      readsSinceReset++;
      if (readsSinceReset > resetReads) {
        inReset = false;
        cci = kCciResetComplete;
      }
    }
    std::vector<uint8_t> m(kHeader + buffer + 4, 0);
    put32(&m[0], kOwner);
    put32(&m[4], kTypeRequest);
    put32(&m[8], kOpRead);
    m[kHeader + 0] = uint8_t(version);
    m[kHeader + 1] = uint8_t(version >> 8);
    uint32_t c = cci;
    if (busyReads) {
      busyReads--;
      c = kCciBusy | 0x00ffff00u;   // the rest is bogus while busy
    }
    put32(&m[kHeader + kMbCci], c);
    put32(&m[kHeader + kMbControl], uint32_t(lastControl));
    put32(&m[kHeader + kMbControl + 4], uint32_t(lastControl >> 32));
    const uint32_t in = messageInBytes(version);
    for (uint32_t i = 0; i < in && kMbMessageIn + i < buffer; ++i) m[kHeader + kMbMessageIn + i] = messageIn[i];
    out.push_back(m);
  }
  void complete(uint32_t bits, uint32_t length)
  {
    cci = bits | length << 8;
    showChange();
    if (notifyCommands && (ntfy & kNtfyCommandComplete)) notify();
  }
  void statusBytes()
  {
    std::memset(messageIn, 0, sizeof messageIn);
    uint32_t w = con.change | uint32_t(con.mode & 7u) << 16 | uint32_t(con.connected) << 19 | uint32_t(con.provider) << 20 |
                 uint32_t(con.flags) << 21 | uint32_t(con.partner & 7u) << 29;
    put32(messageIn, w);
    put32(messageIn + 4, 0x12345678u);   // an RDO
    messageIn[8] = 1;                    // nominal charging
    if (version >= kV2_0 && con.orientation) messageIn[10] |= 1u << 6;   // bit 86
  }
  void handleWrite(const uint8_t *d, uint32_t length)
  {
    writes++;
    if (dropWrites) return;
    std::vector<uint8_t> a(kHeader + 4, 0);
    put32(&a[0], kOwner);
    put32(&a[4], kTypeRequest);
    put32(&a[8], kOpWrite);
    if (length != kHeader + buffer + 4) {
      put32(&a[12], 2);   // the wrong image size
      out.push_back(a);
      return;
    }
    if (refuseWrites) {
      put32(&a[12], 1);
      out.push_back(a);
      return;
    }
    out.push_back(a);
    const uint64_t control = uint64_t(get32(d + kHeader + kMbControl)) | uint64_t(get32(d + kHeader + kMbControl + 4)) << 32;
    lastControl = control;
    const uint8_t command = commandOf(control);
    commands.push_back(command);
    controls.push_back(control);
    switch (command) {
      case kPpmReset:
        resetsSeen++;
        ntfy = 0;
        cci = 0;
        inReset = true;
        readsSinceReset = 0;
        resetLatched = false;
        return;   // no notification: the enable is gone
      case kSetNotificationEnable:
        if (resetLatched || (cci & kCciResetComplete)) resetLatched = false;
        ntfy = control & 0xffffffff0000ull;
        complete(kCciCommandComplete, 0);
        return;
      case kGetCapability:
        std::memset(messageIn, 0, sizeof messageIn);
        put32(messageIn, kAttrBatteryCharging | kAttrUsbPd);
        messageIn[4] = uint8_t(connectorsReported);
        messageIn[5] = uint8_t(kFeatAltModeDetails);   // alternate mode details, nothing else
        messageIn[8] = 1;
        messageIn[10] = 0x20; messageIn[11] = 0x01;   // BC 1.2
        messageIn[12] = 0x00; messageIn[13] = 0x03;   // PD 3.0
        messageIn[14] = 0x00; messageIn[15] = 0x02;   // Type-C 2.0
        complete(kCciCommandComplete, 16);
        return;
      case kGetConnectorCapability:
        std::memset(messageIn, 0, sizeof messageIn);
        messageIn[0] = uint8_t(kOpDrp | kOpUsb2 | kOpUsb3 | kOpAltMode);
        messageIn[1] = uint8_t((kCapProvider | kCapConsumer | kCapSwapToDfp | kCapSwapToUfp) >> 8);
        complete(kCciCommandComplete, 2);
        return;
      case kGetConnectorStatus:
        if (((control >> 16) & 0x7fu) != 1) {
          error = 1u << 1;
          complete(kCciCommandComplete | kCciError, 0);
          return;
        }
        statusBytes();
        complete(kCciCommandComplete, statusLength ? statusLength : version >= kV2_0 ? 19 : 9);
        return;
      case kAckCcCi: {
        if (control & kAckConnectorChange) {
          con.change = 0;
          con.pending = false;
        }
        cci = kCciAckComplete;
        showChange();
        if (notifyCommands && (ntfy & kNtfyCommandComplete)) notify();
        return;
      }
      case kSetUor:
        if (uorUnsupported) {
          complete(kCciCommandComplete | kCciNotSupported, 0);
          return;
        }
        if (uorRejected) {
          error = 1u << 12;
          complete(kCciCommandComplete | kCciError, 0);
          return;
        }
        complete(kCciCommandComplete, 0);
        return;
      case kGetErrorStatus:
        std::memset(messageIn, 0, sizeof messageIn);
        messageIn[0] = uint8_t(error);
        messageIn[1] = uint8_t(error >> 8);
        complete(kCciCommandComplete, 2);
        return;
      default:
        complete(kCciCommandComplete | kCciNotSupported, 0);
        return;
    }
  }
  void receive(const uint8_t *d, uint32_t length)
  {
    if (length < kHeader || get32(d) != kOwner) return;
    const uint32_t op = get32(d + 8);
    if (op == kOpRead && length == kHeader) handleRead();
    else if (op == kOpWrite) handleWrite(d, length);
  }
  // The partner changes (plug, unplug, a data-role swap): the PPM shows the change and notifies if that is enabled.
  void event(uint16_t changeBits)
  {
    con.change |= changeBits;
    con.pending = true;
    if (!(cci & (kCciCommandComplete | kCciAckComplete))) cci = 0;
    showChange();
    const uint64_t wanted = (changeBits & kChangeConnect ? kNtfyConnect : 0) | (changeBits & kChangePartner ? kNtfyPartner : 0) |
                            (changeBits & kChangePowerDirection ? kNtfyPowerDirection : 0);
    if (ntfy & wanted) notify();
  }
  void plug(uint8_t partner, bool provider, uint8_t mode = kModeDefault, int orientation = 0)
  {
    con.connected = true;
    con.partner = partner;
    con.provider = provider;
    con.flags = kPartnerFlagUsb;
    con.mode = mode;
    con.orientation = orientation;
    event(kChangeConnect | kChangePowerDirection);
  }
  void unplug()
  {
    con.connected = false;
    con.partner = 0;
    con.flags = 0;
    con.mode = 0;
    event(kChangeConnect);
  }
};

static void testCodec()
{
  // GET_CAPABILITY's layout.
  uint8_t m[16] = {0x06, 0, 0, 0, 0x81, 0x14, 0x00, 0, 2, 0, 0x20, 0x01, 0x00, 0x03, 0x00, 0x02};
  const Capability c = decodeCapability(m);
  CHECK(c.connectors == 1 && c.reservedBit && c.features == 0x14 && c.altModes == 2 && c.bcVersion == 0x120 && c.pdVersion == 0x300 &&
        c.typecVersion == 0x200 && (c.attributes & kAttrUsbPd));
  // The notifications: 1.x without PDO details or a PD reset notification, then 2.0's sink path.
  const uint64_t n = supportedNotifications(kV1_1, kFeatAltModeDetails);
  CHECK(n == (kNtfyAll & ~(kNtfyPowerLevel | kNtfyCapabilities | kNtfyExternalSupply | kNtfyPdReset)));
  CHECK((n & kNtfyConnect) && (n & kNtfyPartner) && (n & kNtfyCommandComplete) && (n & kNtfyCam));
  CHECK(!(supportedNotifications(kV1_1, 0) & kNtfyCam));
  CHECK(supportedNotifications(kV2_0, 0) & kNtfySinkPath);
  CHECK(!(supportedNotifications(kV1_2, 0) & kNtfySinkPath));
  // GET_CONNECTOR_STATUS: connected, provider, UFP, USB; orientation only from 2.0.
  uint8_t s[16] = {};
  put32(s, uint32_t(kChangeConnect) | 1u << 16 | 1u << 19 | 1u << 20 | 1u << 21 | 2u << 29);
  s[10] = 1u << 6;
  ConnectorStatus st = decodeStatus(s, 16, kV1_1);
  CHECK(st.connected && st.provider && st.partnerType == kPartnerUfp && (st.partnerFlags & kPartnerFlagUsb) && st.powerMode == kModeDefault &&
        (st.change & kChangeConnect) && st.orientation == -1);
  st = decodeStatus(s, 16, kV2_0);
  CHECK(st.orientation == 1);
  // CONTROL words.
  CHECK(setUor(1, true, false) == (0x09ull | 1ull << 16 | 1ull << 23));
  CHECK(setUor(1, false, true) == (0x09ull | 1ull << 16 | 1ull << 24 | 1ull << 25));
  CHECK(setPdr(1, true, false) == (0x0bull | 1ull << 16 | 1ull << 23));
  uint8_t w[kMaxRequest];
  CHECK(writeRequest(w, kBufferV1, kGetConnectorStatus | connectorNumber(1)) == 64);
  CHECK(get32(w) == 0x800b && get32(w + 4) == 1 && get32(w + 8) == 0x12 && get32(w + 12 + 8) == 0x10012 && get32(w + 12 + 12) == 0);
  CHECK(writeRequest(w, kBufferV2, kPpmReset) == 544);
  CHECK(readRequest(w) == 12 && get32(w + 8) == 0x11);
  CHECK(cciConnector(1u << 1 | kCciCommandComplete) == 1 && cciLength(9u << 8) == 9);
  // The port notification: reverse, USB3 only, the DP SVID in the opcode's high half.
  uint8_t p[32] = {};
  put32(p, 0x800c);
  put32(p + 4, 1);
  put32(p + 8, 0x16 | 0xff01u << 16);
  p[12] = 0;
  p[13] = 1;
  p[14] = kMuxUsb3;
  p[16] = 0xd1; p[17] = 0x2d;
  p[20] = 0x43;
  PortNotification pn = decodePort(p, 32);
  CHECK(pn.ok && pn.full && pn.port == 0 && pn.orientation == 1 && pn.mux == kMuxUsb3 && pn.svid == kSvidDp && pn.vid == 0x2dd1 &&
        pn.dp == 0x43);
  CHECK(portOrientation(0) == 0 && portOrientation(1) == 1 && portOrientation(2) == -1);
  CHECK(decodePort(p, 14).ok == false);
  put32(p + 8, 0x15);
  CHECK(!decodePort(p, 32).ok);
  CHECK(std::strcmp(errorName(1u << 12), "swap rejected") == 0);
}

// The role switch: off by default ("would switch"), the debounce, device at once, bounded retries after a failure, the deferral.
static void testRoleSwitch()
{
  RoleSwitch off;
  CHECK(off.step(Role::host, true, 0) == SwitchAction::none);
  CHECK(off.step(Role::host, true, 5000) == SwitchAction::none && off.wouldSwitch == 1 && off.deadline() == 0);
  RoleSwitch s;
  s.enabled = true;
  CHECK(s.step(Role::device, true, 0) == SwitchAction::none);
  CHECK(s.step(Role::host, true, 100) == SwitchAction::none);
  CHECK(s.deadline() == 1100);
  CHECK(s.step(Role::host, true, 1099) == SwitchAction::none);
  CHECK(s.step(Role::host, true, 1100) == SwitchAction::toHost);
  s.done(SwitchAction::toHost, true);
  CHECK(s.current == Role::host && s.deadline() == 0);
  CHECK(s.step(Role::host, true, 2000) == SwitchAction::none);
  CHECK(s.step(Role::device, false, 2001) == SwitchAction::toDevice);   // the unplug: at once
  s.done(SwitchAction::toDevice, true);
  CHECK(s.current == Role::device && s.toHost == 1 && s.toDevice == 1);
  CHECK(s.step(Role::none, true, 2100) == SwitchAction::none);   // an audio accessory: device mode stays armed
  // A dock: DFP first, then a UFP: the debounce runs from the swap.
  RoleSwitch d;
  d.enabled = true;
  d.step(Role::device, true, 0);
  d.step(Role::host, true, 300);
  CHECK(d.step(Role::device, true, 800) == SwitchAction::none);   // flapping back: the debounce restarts
  CHECK(d.step(Role::host, true, 900) == SwitchAction::none && d.deadline() == 1900);
  CHECK(d.step(Role::host, true, 1900) == SwitchAction::toHost);
  // A failed host attempt (12-06 pad2: the source permit never came within the 10 s budget): tried again after 5 s, twice per
  // connection; then not again until the partner goes away.
  d.done(SwitchAction::toHost, false, 2000);
  CHECK(d.current == Role::device && !d.failedThisConnection && d.connectionFailures == 1 && d.deadline() == 7000);
  CHECK(d.step(Role::host, true, 6999) == SwitchAction::none);
  CHECK(d.step(Role::host, true, 7000) == SwitchAction::toHost);   // the first retry, no unplug needed
  d.done(SwitchAction::toHost, false, 7100);
  CHECK(!d.failedThisConnection && d.connectionFailures == 2 && d.deadline() == 12100);
  CHECK(d.step(Role::host, true, 12100) == SwitchAction::toHost);  // the second retry
  d.done(SwitchAction::toHost, false, 12200);
  CHECK(d.failedThisConnection && d.connectionFailures == 3 && d.failures == 3 && d.deadline() == 0);
  CHECK(d.step(Role::host, true, 30000) == SwitchAction::none);    // retries spent: not again on this connection
  d.step(Role::device, false, 31000);
  CHECK(!d.failedThisConnection && d.connectionFailures == 0);
  d.step(Role::host, true, 32000);
  CHECK(d.step(Role::host, true, 33000) == SwitchAction::toHost);
  // A retry that succeeds resets the connection's count; a later loan end on the same cable is still final (the kext's rule).
  RoleSwitch g;
  g.enabled = true;
  g.step(Role::host, true, 0);
  CHECK(g.step(Role::host, true, 1000) == SwitchAction::toHost);
  g.done(SwitchAction::toHost, false, 1000);
  CHECK(g.step(Role::host, true, 6000) == SwitchAction::toHost);
  g.done(SwitchAction::toHost, true, 6000);
  CHECK(g.current == Role::host && g.connectionFailures == 0 && g.failures == 1 && g.toHost == 1);
  // The witness dropping during the backoff: a new host decision runs the plain debounce (still counted on this connection).
  RoleSwitch f;
  f.enabled = true;
  f.step(Role::host, true, 0);
  f.step(Role::host, true, 1000);
  f.done(SwitchAction::toHost, false, 1000);
  CHECK(f.step(Role::device, true, 2000) == SwitchAction::none && f.deadline() == 0);
  CHECK(f.step(Role::host, true, 2500) == SwitchAction::none && f.deadline() == 3500);
  CHECK(f.step(Role::host, true, 3500) == SwitchAction::toHost && f.connectionFailures == 1);
  // Deferred (PianoDwc3 still starting): asked again at the deferral's end.
  d.defer(40000);
  CHECK(d.deadline() == 40000);
  CHECK(d.step(Role::host, true, 39000) == SwitchAction::none);
  CHECK(d.step(Role::host, true, 40000) == SwitchAction::toHost);
}

static void sharedConnector() {
  PianoUsbcObservation s = {};
  s.version=PIANO_USBC_OBSERVATION_VERSION; s.owned=s.ready=s.valid=1;
  s.connector=1; s.seq=1; s.ucsi_version=0x110; s.status_bytes=9;
  s.updated_ms=100; s.expires_ms=15100;
  put32(s.status,0x202d5804); // a2b's confirmed non-PD DFP/sink status
  PortWitnesses w;
  CHECK(pianousbhost::observePort(w,s,100));
  auto v=pianousbhost::portView(w);
  CHECK(v.known && v.connected && v.vbus==0 && v.role.role==Role::device);
  CHECK(!v.orientationKnown && w.ucsi.orientation==-1);
  w.gpioRead=true; w.gpioHigh=false;
  CHECK(pianousbhost::portView(w).orientation==1);
  // UFP/provider is the normal automatic host witness; the diagnostic uses
  // this same fresh snapshot without inventing a provider or role swap.
  put32(s.status,1u<<19 | 1u<<20 | 2u<<29);
  CHECK(pianousbhost::observePort(w,s,200));
  v=pianousbhost::portView(w); CHECK(v.vbus==1 && v.role.role==Role::host);
  pianousbhost::ControllerLoan loan;
  CHECK(loan.begin(200,60000,true)); loan.started();
  CHECK(loan.end(60199,false,false,false,false)==pianousbhost::LoanEnd::none);
  CHECK(loan.end(60200,false,false,false,false)==pianousbhost::LoanEnd::timeout);
  put32(s.status,0); CHECK(pianousbhost::observePort(w,s,300));
  v=pianousbhost::portView(w); CHECK(v.known && !v.connected && !v.orientationKnown);
  CHECK(v.role.role == Role::device && v.vbus == -1);
  CHECK(!pianousbhost::hostGate(true, v, false) && !pianousbhost::hostGate(true, v, true));
  put32(s.status,0x202d5804); s.ucsi_version=0x200; s.status_bytes=11;
  w.gpioRead=false;
  for(unsigned reverse=0;reverse<2;++reverse) {
    s.status[10]=uint8_t(reverse<<6);
    CHECK(pianousbhost::observePort(w,s,400));
    CHECK(pianousbhost::portView(w).orientation==reverse+1);
  }
  for(unsigned bad=0;bad<7;++bad) {
    auto b=s;
    switch(bad) {case 0:b.valid=0;break;case 1:b.ready=0;break;case 2:b.owned=0;break;
      case 3:b.connector=2;break;case 4:b.status_bytes=8;break;
      case 5:b.version=PIANO_USBC_OBSERVATION_VERSION-1;break;case 6:b.expires_ms=399;break;}
    CHECK(!pianousbhost::observePort(w,b,400));
    v=pianousbhost::portView(w);
    CHECK(!v.known && v.role.role!=Role::host && !w.ucsi.valid);
  }
}
// The real path's host gate (U1, the first real-device session) on PianoPower's shared snapshot: the Mac (DFP, we sink) stays device; a UFP while we source
// is host either way; a UFP while we sink (a PD hub after its swap) only with sinkHost; nothing, a stale or an invalid snapshot never.
// Then the loan the kext runs on it: the debounce, BEGIN, and each way back (unplug, role, relay, deadline), and no re-entry after.
static void hostGateCases()
{
  PianoUsbcObservation s = {};
  s.version = PIANO_USBC_OBSERVATION_VERSION; s.owned = s.ready = s.valid = 1;
  s.connector = 1; s.seq = 1; s.ucsi_version = 0x110; s.status_bytes = 9;
  s.updated_ms = 100; s.expires_ms = 15100;
  struct Case { uint32_t status; bool fresh, def, sink; const char *what; };
  const Case cases[] = {
    {0x202d5804, true, false, false, "the Mac: DFP, we sink"},
    {1u << 19 | 1u << 20 | 2u << 29, true, true, true, "OTG: UFP, we source"},
    {1u << 19 | 1u << 20 | 4u << 29, true, true, true, "a powered cable + UFP, we source"},
    {1u << 19 | 2u << 29, true, false, true, "a PD hub after its swap: UFP, we sink"},
    {1u << 19 | 4u << 29, true, false, true, "a powered cable + UFP, we sink"},
    {1u << 19 | 1u << 20 | 1u << 29, true, false, false, "a DFP while we source (a host on an OTG cable)"},
    {1u << 19 | 6u << 29, true, false, false, "an audio accessory"},
    {1u << 19 | 5u << 29, true, false, false, "a debug accessory"},
    {1u << 20 | 2u << 29, true, false, false, "not connected (stale partner bits)"},
    {0, true, false, false, "nothing"},
  };
  for (const Case &k : cases) {
    put32(s.status, k.status);
    PortWitnesses w;
    const bool fresh = pianousbhost::observePort(w, s, 200);
    const PortView v = pianousbhost::portView(w);
    if (fresh != k.fresh || pianousbhost::hostGate(fresh, v, false) != k.def || pianousbhost::hostGate(fresh, v, true) != k.sink) {
      std::printf("hostGate: %s: fresh %d default %d sinkhost %d\n", k.what, fresh, pianousbhost::hostGate(fresh, v, false),
                  pianousbhost::hostGate(fresh, v, true));
      ++failures;
    }
  }
  // A stale or invalid snapshot never opens the gate, whatever its bits say.
  put32(s.status, 1u << 19 | 2u << 29);
  for (unsigned bad = 0; bad < 3; ++bad) {
    auto b = s;
    if (bad == 0) b.expires_ms = 199;
    if (bad == 1) b.valid = 0;
    if (bad == 2) b.ready = 0;
    PortWitnesses w;
    const bool fresh = pianousbhost::observePort(w, b, 200);
    CHECK(!fresh && !pianousbhost::hostGate(fresh, pianousbhost::portView(w), true));
  }
  CHECK(!strcmp(pianousbhost::powerName(0), "we sink (the partner powers the bus)") && !strcmp(pianousbhost::powerName(1), "we source VBUS"));
  CHECK(pianousbhost::loanDomainReady(true, false, false, false));
  CHECK(!pianousbhost::loanDomainReady(false, false, true, true));
  CHECK(!pianousbhost::loanDomainReady(true, true, false, false));
  CHECK(!pianousbhost::loanDomainReady(true, true, true, false));
  CHECK(pianousbhost::loanDomainReady(true, true, true, true));
  // The kext's sequence on a PD hub (sinkHost): DFP first, the swap, host after the debounce; each end returns to device mode.
  for (int end = 0; end < 4; ++end) {
    RoleSwitch rs;
    rs.enabled = true;
    pianousbhost::ControllerLoan loan;
    uint64_t now = 1000;
    auto gate = [&](uint32_t status, bool valid) {
      auto b = s;
      put32(b.status, status);
      b.updated_ms = now; b.expires_ms = now + 15000; b.valid = valid;
      PortWitnesses w;
      const bool fresh = pianousbhost::observePort(w, b, now);
      const PortView v = pianousbhost::portView(w);
      return std::pair<bool, PortView>(pianousbhost::hostGate(fresh, v, true), v);
    };
    auto [g0, v0] = gate(1u << 19 | 1u << 29, true);   // the hub before its swap: a DFP
    CHECK(!g0 && rs.step(Role::device, v0.connected, now) == SwitchAction::none);
    now += 300;
    auto [g1, v1] = gate(1u << 19 | 2u << 29, true);   // after the swap: a UFP, we sink
    CHECK(g1 && rs.step(Role::host, v1.connected, now) == SwitchAction::none);
    now += 1000;
    CHECK(rs.step(Role::host, v1.connected, now) == SwitchAction::toHost);
    CHECK(loan.begin(now, 240000, false));
    loan.started();
    rs.done(SwitchAction::toHost, true);
    using pianousbhost::LoanEnd;
    CHECK(loan.end(now + 1000, true, true, true, true) == LoanEnd::none);
    uint64_t t = now + 5000;
    LoanEnd want = LoanEnd::none;
    bool connected = true, host = true, relay = true;
    if (end == 0) { connected = false; host = false; want = LoanEnd::unplug; }
    if (end == 1) { host = false; want = LoanEnd::role; }       // the partner became a DFP (a swap back)
    if (end == 2) { relay = false; want = LoanEnd::relay; }     // the owner's snapshot went stale
    if (end == 3) { t = now + 240000; want = LoanEnd::timeout; } // the deadline
    CHECK(loan.end(t, relay, connected, host, end != 0) == want);
    CHECK(rs.step(host ? Role::host : Role::device, connected, t) == (host ? SwitchAction::none : SwitchAction::toDevice));
    CHECK(loan.returning());
    loan.returned(true, true, true);
    rs.done(SwitchAction::toDevice, true);
    rs.failedThisConnection = true;   // as the kext: no re-entry on the same cable
    CHECK(loan.phase == pianousbhost::LoanPhase::device && rs.current == Role::device);
    // the same cable: no second loan; a replug (disconnected, then a UFP again) may begin one
    CHECK(rs.step(Role::host, true, t + 5000) == SwitchAction::none && !loan.begin(t + 5000, 240000, false));
    rs.step(Role::device, false, t + 6000);
    loan.disconnected();
    rs.step(Role::host, true, t + 7000);
    CHECK(rs.step(Role::host, true, t + 8000) == SwitchAction::toHost && loan.begin(t + 8000, 240000, false));
  }
}

static void testIncompleteWitnesses()
{
  RoleSwitch rs;
  rs.enabled = true;
  rs.debounceMs = 0;
  CHECK(rs.step(Role::host, false, 1000) == SwitchAction::none && rs.deadline() == 0);
  CHECK(rs.step(Role::host, true, 1001) == SwitchAction::toHost);
  rs.done(SwitchAction::toHost, true);
  CHECK(rs.step(Role::host, false, 1002) == SwitchAction::toDevice);
}

static void testSharedVbusHandoff()
{
  const uint64_t now = 1000;
  PianoChargeContract contract = {};
  contract.linked = contract.initialized = contract.status_valid = contract.connected = 1;
  contract.updated_ms = now;
  contract.version = kV1_1;
  contract.connector = 1;
  contract.status_bytes = 9;
  const uint32_t ufp = 1u << 19 | uint32_t(kPartnerUfp) << 29;
  PortWitnesses w;
  auto gate = [&](uint64_t at, bool allowSinkHost) {
    const auto snapshot = piano_usbc_observe(&contract, 1, 1, at);
    const bool fresh = pianousbhost::observePort(w, snapshot, at);
    return pianousbhost::hostGate(fresh, pianousbhost::portView(w), allowSinkHost);
  };
  // The owner publishes provider status while sourcing VBUS for the UFP.
  put32(contract.status_raw, ufp | 1u << 20);
  CHECK(gate(now, false));
  // A confirmed connector change withdraws that witness even with an attached port notification.
  w.panSeen = true;
  w.pan.mux = kMuxUsb3;
  piano_contract_revoke_port(&contract);
  piano_contract_invalidate(&contract, PIANO_CONTRACT_CHANGED, 1);
  CHECK(!gate(now, true) && pianousbhost::portView(w).connected && !w.ucsi.valid);
  contract.port_revoked = 0;
  contract.status_valid = 1;
  contract.sink = 1;
  put32(contract.status_raw, ufp);
  CHECK(!gate(now, false) && gate(now, true));
  const auto snapshot = piano_usbc_observe(&contract, 1, 1, now);
  CHECK(pianousbhost::observePort(w, snapshot, snapshot.expires_ms));
  CHECK(!pianousbhost::observePort(w, snapshot, snapshot.expires_ms + 1));
  CHECK(!pianousbhost::hostGate(w.ucsiReady, pianousbhost::portView(w), true));
}

static void testSharedLoanNotify()
{
  using pianousbhost::ControllerLoan;
  using pianousbhost::LoanEnd;
  using pianousbhost::LoanPhase;
  auto exchange = [](PianoChargeContract &c, Ppm &ppm, uint64_t at) {
    uint8_t request[PIANO_CONTRACT_REQUEST_MAX];
    if (const auto length = piano_contract_next(&c, at, request)) ppm.receive(request, length);
    while (!ppm.out.empty()) {
      const auto &message = ppm.out.front();
      CHECK(piano_contract_receive(&c, at, message.data(), uint32_t(message.size())) > 0);
      ppm.out.pop_front();
    }
  };
  auto sample = [](ControllerLoan &loan, const PianoUsbcObservation &snapshot, uint64_t at) {
    PortWitnesses witnesses;
    const bool fresh = pianousbhost::observePort(witnesses, snapshot, at);
    const auto view = pianousbhost::portView(witnesses);
    return loan.end(at, fresh, view.connected, pianousbhost::hostGate(fresh, view, false), true);
  };
  PianoChargeContract contract;
  piano_contract_init(&contract);
  piano_contract_link(&contract, 1);
  Ppm ppm;
  ppm.plug(kPartnerUfp, true);
  const uint64_t start = 1000;
  for (uint64_t at = 20; !contract.status_valid && at < start; at += 20) exchange(contract, ppm, at);
  CHECK(contract.status_valid && !contract.connector_event);
  ControllerLoan loan;
  CHECK(loan.begin(start, 30000, false));
  loan.started();
  for (uint64_t elapsed = 0; elapsed <= 26000; elapsed += 1000) {
    const uint64_t poll = start + elapsed;
    const bool refresh = elapsed != 0 && elapsed % 5000 == 0;
    const auto seq = contract.seq;
    if (refresh) {
      piano_contract_refresh(&contract);
      exchange(contract, ppm, poll - 20);
      CHECK(ppm.lastControl == 0x10012 && contract.notify_pending && !contract.connector_event);
    }
    CHECK(sample(loan, piano_usbc_observe(&contract, 1, 1, poll), poll) == LoanEnd::none);
    if (refresh) {
      exchange(contract, ppm, poll + 20); // CCI resolves the 40 ms NOTIFY window
      CHECK(!contract.notify_pending);
      exchange(contract, ppm, poll + 40); // ACK write and its completion NOTIFY
      exchange(contract, ppm, poll + 60); // ACK read commits refreshed status
      CHECK(contract.seq == seq + 1 && !contract.notify_pending);
    }
  }

  const uint64_t at = start + 27000;
  for (const bool stalled : {false, true}) {
    auto interrupted = loan;
    auto owner = contract;
    auto wire = ppm;
    if (stalled) {
      piano_contract_refresh(&owner);
      exchange(owner, wire, at);
    } else {
      wire.unplug();
      exchange(owner, wire, at); // deliver the unplug NOTIFY before reading CCI
    }
    CHECK(owner.notify_pending && !owner.connector_event);
    const auto last = piano_usbc_observe(&owner, 1, 1, at);
    CHECK(sample(interrupted, last, at) == LoanEnd::none);
    if (stalled) {
      CHECK(sample(interrupted, last, last.expires_ms) == LoanEnd::none);
      CHECK(sample(interrupted, last, last.expires_ms + 1) == LoanEnd::relay);
    } else {
      exchange(owner, wire, at + 40);
      CHECK(owner.connector_event && !owner.status_valid);
      const auto held = piano_usbc_observe(&owner, 1, 1, at + 40);
      CHECK((held.host_flags & PIANO_USBC_HOST_STATUS_HELD) && sample(interrupted, held, at + 40) == LoanEnd::none);
      uint64_t checked = at + 60;
      while (!owner.port_revoked && checked < held.expires_ms) {
        exchange(owner, wire, checked);
        checked += 20;
      }
      CHECK(owner.port_revoked && owner.port_generation != last.generation);
      CHECK(sample(interrupted, piano_usbc_observe(&owner, 1, 1, checked), checked) == LoanEnd::relay);
    }
    CHECK(interrupted.returning());
    interrupted.returned(true, true, true);
    CHECK(interrupted.phase == LoanPhase::device && !interrupted.canBegin());
  }
  for (uint64_t poll = at; poll < loan.deadline; poll += 1000)
    CHECK(sample(loan, piano_usbc_observe(&contract, 1, 1, poll), poll) == LoanEnd::none);
  CHECK(loan.phase == LoanPhase::host);
  CHECK(sample(loan, piano_usbc_observe(&contract, 1, 1, loan.deadline - 1), loan.deadline - 1) == LoanEnd::none);
  CHECK(sample(loan, piano_usbc_observe(&contract, 1, 1, loan.deadline), loan.deadline) == LoanEnd::timeout);
}

static void testRealLoanArmedLog()
{
  using namespace pianousbhost;
  for (const unsigned sinkHost : {0u, 1u}) {
    char body[kUsbHostLogLimit + 1];
    const int formatted = std::snprintf(body, sizeof body, kRealLoanArmedFormat, unsigned(UINT32_MAX), sinkHost);
    CHECK(formatted > 0 && formatted < int(sizeof body));
    char line[sizeof kUsbHostLogPrefix + sizeof body];
    const int bytes = std::snprintf(line, sizeof line, "%s%s\n", kUsbHostLogPrefix, body);
    CHECK(bytes > 0 && bytes <= 220);
    CHECK(std::strstr(line, "PianoUsbHost: usb-host2: real loan armed: ") == line);
    CHECK(std::strstr(line, "piano-usbhost-back=4294967295 s"));
    CHECK(std::strstr(line, sinkHost ? "piano-usbhost-sinkhost=1" : "piano-usbhost-sinkhost=0"));
    CHECK(std::strstr(line, "no VBUS write [PianoUsbHost2V1]\n"));
  }
}

int main()
{
  testSharedVbusHandoff();
  testSharedLoanNotify();
  testRealLoanArmedLog();
  testIncompleteWitnesses();
  hostGateCases();
  sharedConnector();
  testCodec();
  testRoleSwitch();
  if (failures) {
    std::printf("ucsi_host: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("ucsi_host: all UCSI codec, witness and role switch tests passed\n");
  return 0;
}
