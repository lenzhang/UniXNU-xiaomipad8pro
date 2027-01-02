// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// The charger worker's transport glue as it ships: portcharge_source.py cuts serviceMca, pumpMca and their helpers out of
// PianoPower.cpp, this file gives them a clock, a channel and a model of the charger firmware. Everything the worker calls outside
// the transport (policy, publication, the pump's bus) is a counted stand-in. The firmware's latencies are the model's own numbers.
#include <algorithm>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <vector>
#include "ChargerPmic.h"
#include "ChargerEnable.h"
#include "ChargerFix.h"
#include "ChargePumpImpl.h"
#define private public            // the gate of an open loan, without its I2C transaction
#include "ReverseVbus.h"
#undef private
#include "FirmwareSource.h"
#include "PenCharger/PenPower.h"
#include "ChargePumpMca.h"
#include "ChargeMipps.h"
#include "ChargeLink.h"
#include "ChargeHistory.h"
#include "ChargeLog.h"
#include "BatteryTelemetry.h"
#include "GaugeAlerts.h"
#include "UsbcObservation.h"
#include "UsbcRelay.h"
#include <PianoDarkIdle.h>
extern "C" {
#include "PianoAdsp.h"
#include "Servreg.h"
#include "PianoFwSets.h"
#include "PortEvents.h"
}

namespace {
unsigned gFailed, gChecks;
const char *gCase = "";
}
#define CHECK(x) do {++gChecks; if (!(x)) {++gFailed; std::printf("FAIL %s: line %d: %s\n", gCase, __LINE__, #x);}} while (0)

#include "ChargeBench.h"
namespace pianolog {bool piano_log_verbose() {return false;}}   // the kernel side of PianoLogVerbose.h
using namespace pianopower;

// ---- the kernel's side
struct IOLock {};
struct OSNumber {uint64_t v; static OSNumber *withNumber(uint64_t v, unsigned) {return new OSNumber{v};} void release() {delete this;}};
struct OSString {std::string v; static OSString *withCString(const char *v) {return new OSString{v};} void release() {delete this;}};
struct OSDictionary {
  std::map<std::string, uint64_t> number;
  std::map<std::string, std::string> text;
  void setObject(const char *k, const OSNumber *v) {number[k] = v->v;}
  void setObject(const char *k, const OSString *v) {text[k] = v->v;}
};
struct IOSimpleLock {};
typedef void *event_t;
#define IOLockLock(l) ((void)(l))
#define IOLockUnlock(l) ((void)(l))
#define IOSimpleLockLock(l) ((void)(l))
#define IOSimpleLockUnlock(l) ((void)(l))
namespace {
uint64_t gNow = 1000;
uint64_t nowMs() {return gNow;}
[[maybe_unused]] uint64_t sessionTimeMs() {return gNow;}
void thread_wakeup(event_t) {}
bool gVerbose = std::getenv("PORTCHARGE_LOG") != nullptr;
unsigned gNotes, gPanNotes;
__attribute__((format(printf, 1, 2))) void note(const char *fmt, ...)
{
  char line[512];
  va_list ap;
  va_start(ap, fmt);
  std::vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  ++gNotes;
  gPanNotes += !std::strncmp(line, "PAN ", 4);
  if (gVerbose) std::printf("%8llu %s\n", (unsigned long long)gNow, line);
}

static unsigned batteryInvalidations;
static void pianoBatteryInvalidate(void *) { ++batteryInvalidations; }
struct Args {bool ps = true, mipps = true, reverseVbus = false, sourceLease = false; uint32_t ucsi = 0, writeMs = 3000;} gArgs;
[[maybe_unused]] char gMippsText[200];
[[maybe_unused]] PianoMippsKeys gMippsKeys;
PianoMipps gMipps;
bool gMippsActive;
uint64_t gMippsDoneMs;
[[maybe_unused]] uint64_t gMippsAttachMs;
Sc8541 *gCpHook;
void *gIo;
IOLock gLock;
PortState gPort;
PortState readPort(void *, const ChargerLayout &) {return gPort;}
uint32_t gPdUps = 1;
bool gPdUp = true;
void put32(uint8_t *p, uint32_t v) {for (unsigned i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i));}
uint32_t get32(const uint8_t *p) {return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;}

// ---- the charger firmware
struct Sent {uint64_t at; std::vector<uint8_t> data; bool accepted;};
struct Reply {uint64_t at; std::vector<uint8_t> data;};
struct Firmware {
  std::vector<Sent> sent;
  std::vector<Reply> replies;
  std::map<uint32_t, uint32_t> value;      // property -> first word
  uint32_t offerMv = 11000, offerMa = 5000;
  uint32_t portLatency = 40, readLatency = 20, writeLatency = 60;
  bool ports = true;                       // the port owner answers
  uint8_t mutedPorts = 0;                  // ... but not these ports' acknowledgements
  unsigned full = 0;                       // this many sends find the queue full
  std::function<bool(const uint8_t *)> refuse;
  uint32_t icl = 0;
  uint64_t iclAt = 0;

  int take(const void *bytes, uint32_t size)
  {
    const uint8_t *p = static_cast<const uint8_t *>(bytes);
    const bool ok = !full && !(refuse && refuse(p));
    sent.push_back({gNow, {p, p + size}, ok});
    if (!ok) {if (full) --full; return -1;}
    const uint32_t owner = get32(p);
    if (owner == PIANO_MCA_OWNER_PAN) {
      if (ports && !(get32(p + 12) == PIANO_MCA_PAN_ACK && (mutedPorts >> p[16] & 1))) {
        std::vector<uint8_t> r(24);
        put32(r.data(), PIANO_MCA_OWNER_PAN); put32(&r[4], 1); put32(&r[8], PIANO_MCA_PAN_WRITE);
        replies.push_back({gNow + portLatency, r});
      }
      return 0;
    }
    if (owner != PIANO_MCA_OWNER) return 0;
    const bool write = get32(p + 8) == PIANO_MCA_OP_WRITE;
    std::vector<uint8_t> r(PIANO_MCA_RESPONSE_BYTES);
    std::memcpy(r.data(), p, 16);
    std::memcpy(&r[20], p + 16, 4);
    const uint32_t property = get32(p + 12), word = get32(p + 20);
    if (write) {
      value[property] = word;
      if (property == PIANO_MCA_ICL) {icl = word; iclAt = gNow + writeLatency;}
    } else if (property == PIANO_MCA_PDOS) {
      const uint32_t list[2][3] = {{5000, 5000, 3000}, {5000, offerMv, offerMa}};
      for (unsigned i = 0; i < 2; ++i) for (unsigned k = 0; k < 3; ++k) put32(&r[24 + 12 * i + 4 * k], list[i][k]);
    } else put32(&r[24], value[property]);
    replies.push_back({gNow + (write ? writeLatency : readLatency), r});
    return 0;
  }
};
Firmware gFw;
}  // namespace
struct PianoAdspChannel {};
extern "C" {
int piano_adsp_send(PianoAdspChannel *, const void *data, uint32_t length) {return gFw.take(data, length);}
uint32_t piano_qrtr_charger_pd(uint32_t *ups) {*ups = gPdUps; return gPdUp ? SERVREG_STATE_UP : 0;}
void piano_adsp_wake() {}
int piano_usbc_arbiter_pan(const uint8_t *, uint32_t) {return 0;}
int piano_usbc_relay_receive(const uint8_t *, uint32_t) {return 0;}
int piano_usbc_relay_attached() {return 0;}
}
namespace {
#include "portcharge_types.inc"
}  // namespace

// ---- the worker
class PianoPower {
 public:
  PianoMca fMca{};
  PianoChargeContract fContract{};
  ChargeLink fLink;
  ChargeLog fLog;
  SleepHandover fHandover;
  ChargeHistory fHistory{};
  GaugeAlerts fAlerts;
  ChargerLayout fCharger;
  ChargerEnable fChgEn;
  ChargerFix fFix;
  bool fLinkLost = false;
  PianoAdspChannel channel, *fChannel = &channel;
  IOSimpleLock lock, *fRingLock = &lock;
  static constexpr unsigned kRing = 8;
  struct McaRing {struct {uint32_t length; uint8_t data[PIANO_ADSP_MAX_MESSAGE]; uint64_t receivedMs; uint32_t panEpoch;} entries[kRing];};
  McaRing ring{}, *fRing = &ring;
  unsigned fRingHead = 0, fRingCount = 0;
  uint32_t fDropped = 0, fLinkUp = 0, fLinkChanged = 0, fDarkOn = 0;
  bool fPanLost = false, fSpmi = false, fPolicyOn = true, fShutdownSeen = false, fPolicyEnded = false;
  uint32_t fPanEpoch = 0, fPanDrained = 0, fPanSleep = 0;
  uint32_t fPanSeq[PIANO_MCA_PAN_PORTS]{}, fPanSentSeq = 0;
  uint64_t fPanAt[PIANO_MCA_PAN_PORTS]{}, fPanSentAt = 0, fRouteDue = 0, fPanRetry = 0;
  bool fWasUp = false, fChannelUp = false, fGateTimedOut = false;
  uint64_t fChannelSinceMs = 0, fContractRefresh = 0;
  uint32_t fPdUpsLinked = 0;
  uint64_t fCycleStarted = 0;
  uint64_t fRequestDue = 0, fPanDue = 0, fUcsiDue = 0, fCycleDue = 0, fStartMs = 0;
  uint32_t fUcsiNotesLogged = 0, fIgnoredSeen = 0, fIgnoredLogged = 0, fContractLogCount = 0;
  uint8_t fContractLoggedStage = 0xff;
  uint32_t fSendRefusals = 0;
  uint32_t fPanAnswerMs = 0, fPanAnswerMaxMs = 0;

  unsigned decisions = 0;
  std::function<void(uint64_t)> onPolicy;
  bool authenticated = false, standard = false;

  void cancelPan();
  void requeuePan(bool enable);
  void panUnanswered(uint64_t now);
  void serviceMca(uint64_t now);
  void pumpMca(uint64_t now);
  void pumpCharger(uint64_t now);
  bool cpAnswered(uint64_t now);
  void filterCpWrites(uint64_t now);
  void relinkMca(uint64_t now, const char *why);
  void sourceSettleView(bool &settled, bool &forward) const;
  void publishVotes(OSDictionary *d);
  static void channelReceive(void *context, const uint8_t *data, uint32_t length);

  void serviceSource(uint64_t) {}
#ifdef PORTCHARGE_PEN              // PenCharger/tests/pen_worker_host.cpp: the shipping servicePen with the pen's own code
  uint32_t fShutdownAsk = 0;
  void servicePen(uint64_t now);
#else
  void servicePen(uint64_t) {}
#endif
  bool portHeld() const {return fMca.source_blocks_writes || pianopen::penPowerDirty();}
  void stepPolicy(uint64_t now) {++decisions; if (onPolicy) onPolicy(now);}
  void stepQuiet(uint64_t) {}
  void logMcaEvents() {fMca.events = 0;}
  void logMcaNotification(const uint8_t *, uint32_t) {}
  void logFirmwareContract() {}
  void offerFirmwarePdos(bool) {}
  void mcaLine(char *line, size_t) {*line = 0;}
  void diagLine(char *line, size_t) {*line = 0;}
  void diagPortLine(char *line, size_t, bool) {*line = 0;}
  bool mippsExchangeCurrent() const {return authenticated;}
  bool mippsFailedCurrent() const {return false;}
  bool cpMcaAuthCurrent() const {return authenticated;}
  bool cpStandardCurrent(uint64_t, bool * = nullptr, bool = false, bool = false) const {return standard;}
  bool buckStandardCurrent(uint64_t) const {return standard;}
};
#ifndef PORTCHARGE_PEN
bool pianopen::penPowerDirty() {return false;}
#endif
#include "portcharge_code.inc"
#include "portcharge_votes.inc"

namespace {
// The worker's loop: it runs for a message, for the deadlines run() computes, and never otherwise; the offer watch runs on the DSP
// thread, so it keeps going while the worker is held.
struct Bench {
  PianoPower p;
  CpSession session;
  uint64_t offerDue = 0, held = 0, next = 0;
  unsigned passes = 0;
  bool woken = false;   // the port owner's answer wakes the worker

  explicit Bench(bool policy = true)
  {
    gNow = 1000; gFw = {}; gArgs = {}; gSourcePower = {}; gOffer = {}; gCpSess = nullptr; gWatching = 0;
    gPdUp = true; gPdUps = 1; gPort = {}; gNotes = gPanNotes = 0; gMipps = {}; gMippsActive = false;
    gOfferLock = &gLock;
    piano_port_reset_for_test();
    piano_port_route_cancel();
    piano_port_route_init([](void *bench) {static_cast<Bench *>(bench)->woken = true;}, this);
    piano_mca_init(&p.fMca, 1, 1);
    piano_mca_use_external_policy(&p.fMca, 1, 1, 0);
    piano_mca_allow_icl(&p.fMca, 3000);
    piano_contract_init(&p.fContract);
    p.fPolicyOn = policy;
    gFw.value[PIANO_MCA_PD_STATE] = 2;
    p.fLinkUp = 1;
    p.fLinkChanged = 1;
  }
  void deliver(const std::vector<uint8_t> &m) {PianoPower::channelReceive(&p, m.data(), uint32_t(m.size()));}
  void notify(unsigned port)
  {
    std::vector<uint8_t> m(32);
    put32(m.data(), PIANO_MCA_OWNER_PAN); put32(&m[4], 2); put32(&m[8], 0xff010000u | PIANO_MCA_PAN_NOTIFY);
    m[12] = uint8_t(port); m[13] = 1; m[14] = 3; m[20] = 0x44;
    deliver(m);
  }
  uint64_t deadline()
  {
    uint64_t now = gNow, next = now + 30000;
    PianoPower &w = p;
    auto &fCycleDue = w.fCycleDue; auto &fRequestDue = w.fRequestDue; auto &fPanDue = w.fPanDue; [[maybe_unused]] auto &fRouteDue = w.fRouteDue;
    auto &fMca = w.fMca; auto &fLink = w.fLink; auto &fDarkOn = w.fDarkOn; auto &fPolicyOn = w.fPolicyOn;
    auto &fHandover = w.fHandover; auto &fShutdownSeen = w.fShutdownSeen; auto &fPolicyEnded = w.fPolicyEnded;
    [[maybe_unused]] auto &fPanRetry = w.fPanRetry; (void)fMca;
    if (w.fChannel && w.fWasUp) {
#include "portcharge_next.inc"
    }
    return next;
  }
  void pass() {++passes; woken = false; p.serviceMca(gNow); next = deadline();}
  void run(uint64_t ms)
  {
    for (const uint64_t end = gNow + ms; gNow < end; ++gNow) {
      for (size_t i = 0; i < gFw.replies.size();) {
        if (gFw.replies[i].at > gNow) {++i; continue;}
        const auto m = gFw.replies[i].data;
        gFw.replies.erase(gFw.replies.begin() + long(i));
        deliver(m);
        offerDue = 0;                                 // adspThread polls the watch after every doorbell
      }
      if (gNow >= offerDue) if (const uint32_t d = piano_power_offer_poll()) offerDue = gNow + d;
      if (gNow >= held && (p.fRingCount || p.fLinkChanged || woken || gNow >= next)) pass();
    }
  }
  void settle() {run(1500); gFw.sent.clear();}
};

std::vector<uint64_t> sentPan(uint32_t command, uint32_t port, bool acceptedOnly = true)
{
  std::vector<uint64_t> at;
  for (const auto &s : gFw.sent)
    if ((s.accepted || !acceptedOnly) && get32(s.data.data()) == PIANO_MCA_OWNER_PAN && get32(&s.data[12]) == command && get32(&s.data[16]) == port)
      at.push_back(s.at);
  return at;
}
std::vector<uint32_t> writes(uint32_t property)
{
  std::vector<uint32_t> v;
  for (const auto &s : gFw.sent)
    if (s.accepted && get32(s.data.data()) == PIANO_MCA_OWNER && get32(&s.data[8]) == PIANO_MCA_OP_WRITE && get32(&s.data[12]) == property)
      v.push_back(get32(&s.data[20]));
  return v;
}

#include "full-stats/notifications.h"

void unansweredPort()
{
  gCase = "an unanswered acknowledgement";
  Bench b;
  b.settle();
  gFw.mutedPorts = 1;
  const unsigned quiet = [&] {const unsigned n = b.passes; b.run(20000); return b.passes - n;}();
  b.notify(0);
  const unsigned before = b.passes;
  const uint64_t start = gNow;
  b.run(20000);
  const unsigned waiting = b.passes - before;
  const auto at = sentPan(PIANO_MCA_PAN_ACK, 0);
  uint64_t gap = 0, least = ~0ull;
  for (size_t i = 1; i < at.size(); ++i) {gap = std::max(gap, at[i] - at[i - 1]); least = std::min(least, at[i] - at[i - 1]);}
  std::printf("  unanswered port 0, 20 s: %zu acknowledgements, longest gap %llu ms, worker passes %u (%u without it), %u PAN lines\n",
              at.size(), (unsigned long long)gap, waiting, quiet, gPanNotes);
  CHECK(!at.empty() && at[0] - start <= 1);
  CHECK(at.size() >= 19 && at.size() <= 21 && gap <= 1001 && least >= 1000);
  CHECK(waiting <= quiet + 25);                       // the 200 ms policy floor carries it
  // It answers again: the next replay ends it.
  gFw.mutedPorts = 0;
  const uint64_t back = gNow;
  gFw.sent.clear();
  b.run(3000);
  const auto again = sentPan(PIANO_MCA_PAN_ACK, 0);
  CHECK(again.size() == 1 && again[0] - back <= 1000 && !b.p.fMca.pan_pending && !b.p.fMca.pan_in_flight);
  // Hours without an owner: one request a second, and the log does not follow each of them.
  gFw.mutedPorts = 1;
  b.notify(0);
  gFw.sent.clear();
  gPanNotes = 0;
  b.run(600000);
  std::printf("  ten minutes: %zu acknowledgements, %u PAN lines\n", sentPan(PIANO_MCA_PAN_ACK, 0).size(), gPanNotes);
  CHECK(sentPan(PIANO_MCA_PAN_ACK, 0).size() >= 595 && gPanNotes < 60);
}

// The port's owner has switches to set first: the firmware gets its acknowledgement when they stand, not after a time of ours, and the
// charger and the other ports go on meanwhile.
void switchesFirst()
{
  gCase = "an acknowledgement waits for the switches";
  static uint32_t claimed;
  static const PianoPortClient owner = {[](void *, const PianoPortEvent *e) {if (!e->data[12]) piano_port_route_claim(claimed = e->sequence);}};
  for (const bool set : {true, false}) {
    Bench b;
    b.settle();
    CHECK(piano_port_events(&owner, nullptr) >= 0);
    b.notify(0);
    b.run(1700);
    b.notify(1);
    const size_t asked = gFw.sent.size();
    b.run(5000);
    CHECK(sentPan(PIANO_MCA_PAN_ACK, 0).empty() && sentPan(PIANO_MCA_PAN_ACK, 1).size() == 1 && gFw.sent.size() > asked + 1);
    const uint64_t done = gNow;
    piano_port_route_done(claimed, set);
    b.run(100);
    const auto at = sentPan(PIANO_MCA_PAN_ACK, 0);
    CHECK(at.size() == 1 && at[0] - done <= 1);
    // A second notification takes the place of one still held: its answer counts, the first one's does not.
    b.notify(0);
    b.run(10);
    const uint32_t first = claimed;
    b.notify(0);
    b.run(10);
    gFw.sent.clear();
    piano_port_route_done(first, 1);
    b.run(1000);
    CHECK(sentPan(PIANO_MCA_PAN_ACK, 0).empty());
    piano_port_route_done(claimed, 1);
    b.run(10);
    CHECK(sentPan(PIANO_MCA_PAN_ACK, 0).size() == 1);
  }
}

void otherPorts()
{
  gCase = "one silent port beside live ones";
  Bench b;
  b.settle();
  gFw.mutedPorts = 1;
  b.notify(0);
  b.run(10);
  // Port 1's acknowledgement is lost once (the queue is full), so it is a replay beside port 0's.
  gFw.refuse = [](const uint8_t *p) {return get32(p) == PIANO_MCA_OWNER_PAN && get32(p + 12) == PIANO_MCA_PAN_ACK && p[16] == 1;};
  b.notify(1);
  b.run(1500);
  CHECK(!sentPan(PIANO_MCA_PAN_ACK, 1, false).empty() && sentPan(PIANO_MCA_PAN_ACK, 1).empty());
  gFw.refuse = nullptr;
  const uint64_t start = gNow;
  b.run(8000);
  const auto one = sentPan(PIANO_MCA_PAN_ACK, 1);
  std::printf("  port 1 beside a silent port 0: %s\n", one.empty() ? "never acknowledged in 8 s"
              : (std::to_string(one[0] - start) + " ms").c_str());
  CHECK(one.size() == 1 && one[0] - start <= 2000);
  CHECK(sentPan(PIANO_MCA_PAN_ACK, 0).size() >= 6);
  // The enable is owed after a lost message; a silent port must not hold it back either.
  gFw.sent.clear();
  b.p.fPanLost = true;
  b.run(3000);
  CHECK(!sentPan(PIANO_MCA_PAN_ENABLE, 0).empty());
}

// The pump holds a 9 V APDO, the offer folds back while the worker has a PPS word or a limit raise ready to go: neither may leave, the
// zero limit goes out from the DSP thread, and the port notification of the same moment is acknowledged in the same pass.
void foldback(uint32_t property, uint32_t value, bool lost = false)
{
  gCase = lost ? "a withdrawn offer beside a PAN" : property == PIANO_MCA_PPS ? "foldback beside a PPS word and a PAN" : "foldback beside a limit raise and a PAN";
  Bench b;
  b.settle();
  b.p.fMca.valid = ~0u;
  gCpSess = &b.session;
  b.p.fMca.pump = 1;
  const uint32_t word = (9000u / 20) << 16 | 3000u / 50;
  watchOffer(b.p.fChannel, word);
  b.run(500);
  CHECK(!gOffer.folded);
  if (lost) gFw.offerMv = 5000;                       // the list no longer has an object above 5 V
  else gFw.offerMa = 2950;                            // 3000 mA was requested
  b.held = gNow + 400;                                // the worker is held
  const uint64_t folded = gNow;
  b.run(400);
  CHECK(gOffer.folded && gFw.icl == 0 && gFw.iclAt);
  uint64_t zero = 0;
  for (const auto &s : gFw.sent)
    if (!zero && get32(&s.data[0]) == PIANO_MCA_OWNER && get32(&s.data[8]) == PIANO_MCA_OP_WRITE && get32(&s.data[12]) == PIANO_MCA_ICL) zero = s.at;
  std::printf("  model: foldback -> zero limit issued %llu ms, in effect %llu ms, the worker held 400 ms\n",
              (unsigned long long)(zero - folded), (unsigned long long)(gFw.iclAt - folded));
  CHECK(zero && zero - folded <= 200);
  CHECK(piano_mca_queue(&b.p.fMca, property, value, 4) == 0);
  const int slot = piano_charge_write_slot(property);
  b.p.fLink.st.pending = uint8_t(1u << slot);
  b.p.fMca.cursor = 0xff;                             // between two cycles, where writes go
  b.p.fMca.in_flight = 0;
  b.p.fRequestDue = 0;
  gFw.replies.clear();
  gFw.sent.clear();
  b.notify(0);
  const uint32_t failed = b.p.fMca.writes_failed;
  b.pass();
  CHECK(writes(property).empty());                    // never on the wire
  CHECK(sentPan(PIANO_MCA_PAN_ACK, 0).size() == 1);   // in this very pass
  bool settled = false, forward = false;
  b.p.sourceSettleView(settled, forward);
  std::printf("  revoked %s: late answer awaited %u, settled %u, counted failed %u, policy slot pending %u\n",
              piano_mca_property_name(property), b.p.fMca.late_pending, settled, b.p.fMca.writes_failed - failed, b.p.fLink.st.pending);
  CHECK(!b.p.fMca.late_pending && settled && b.p.fMca.writes_failed == failed && !b.p.fMca.source_uncertain);
  CHECK(!b.p.fLink.st.pending);                       // the policy may plan it afresh
  CHECK(!b.p.fMca.queued && !b.p.fMca.sent_write);
  // The next session: an answer the last one's watch still had on the way says nothing about this offer.
  gFw.replies.clear();
  gFw.offerMv = 11000; gFw.offerMa = 5000;
  watchOffer(nullptr, 0);
  watchOffer(b.p.fChannel, word);
  std::vector<uint8_t> stale(PIANO_MCA_RESPONSE_BYTES);
  put32(&stale[0], PIANO_MCA_OWNER); put32(&stale[4], 1); put32(&stale[8], PIANO_MCA_OP_READ); put32(&stale[12], PIANO_MCA_PDOS);
  put32(&stale[20], gOffer.seq);
  b.deliver(stale);
  CHECK(!gOffer.folded);
  b.run(500);
  CHECK(!gOffer.folded);
  watchOffer(nullptr, 0);
  gCpSess = nullptr;
}

// The writes are withdrawn before their turn (a source loan, a lost contract): neither leaves, and the port is acknowledged.
void cancelled()
{
  gCase = "cancelled writes beside a PAN";
  for (const bool loan : {true, false}) {
    Bench b;
    b.settle();
    b.p.fMca.cursor = 0xff;
    b.p.fMca.in_flight = 0;
    b.p.fRequestDue = 0;
    gFw.replies.clear();
    CHECK(piano_mca_queue(&b.p.fMca, PIANO_MCA_ICL, 1500, 4) == 0);
    b.p.fLink.st.pending = 1u << PIANO_CHG_S_ICL;
    if (loan) b.p.fMca.source_blocks_writes = 1;
    else {
      ++b.p.fContract.generation;                     // another contract than the one the write was planned for
      gArgs.ucsi = 0;
    }
    b.notify(2);
    b.pass();
    CHECK(writes(PIANO_MCA_ICL).empty() && !b.p.fLink.st.pending && !b.p.fMca.queued);
    CHECK(sentPan(PIANO_MCA_PAN_ACK, 2).size() == 1);
  }
}

void queueFull()
{
  gCase = "a full send queue";
  Bench b;
  b.settle();
  b.run(5000);
  b.p.fMca.cursor = 0xff;
  b.p.fMca.in_flight = 0;
  b.p.fRequestDue = 0;
  gFw.replies.clear();
  gFw.sent.clear();
  CHECK(piano_mca_queue(&b.p.fMca, PIANO_MCA_ICL, 1500, 4) == 0);
  gFw.full = 2;
  const uint64_t start = gNow;
  const uint32_t failed = b.p.fMca.writes_failed;
  b.next = gNow;
  b.run(5000);
  uint64_t at = 0;
  for (const auto &s : gFw.sent)
    if (!at && s.accepted && get32(s.data.data()) == PIANO_MCA_OWNER && get32(&s.data[8]) == PIANO_MCA_OP_WRITE) at = s.at;
  const auto w = writes(PIANO_MCA_ICL);
  std::printf("  the limit write behind a full queue: %s, failures counted %u\n",
              at ? (std::to_string(at - start) + " ms").c_str() : "lost", b.p.fMca.writes_failed - failed);
  CHECK(w.size() == 1 && w[0] == 1500 && at - start <= 500);
  CHECK(b.p.fMca.writes_failed == failed && !b.p.fMca.late_pending && !b.p.fMca.last_result);
}

// Our own manual-gate loan is open and the codec has been linked again: the charger waits, the port does not.
void reverseHold()
{
  gCase = "a reverse supply beside a PAN";
  Bench b;
  b.settle();
  gArgs.reverseVbus = true;
  gSourcePower.gate.owned_ = true;
  gSourcePower.link = b.p.fMca.links + 1;
  CHECK(gSourcePower.gate.ownsHardware());
  b.p.fRequestDue = 0;
  b.p.fMca.in_flight = 0;
  gFw.replies.clear();
  gFw.sent.clear();
  CHECK(piano_mca_queue(&b.p.fMca, PIANO_MCA_ICL, 1500, 4) == 0);
  b.notify(0);
  b.pass();
  CHECK(writes(PIANO_MCA_ICL).empty());
  CHECK(sentPan(PIANO_MCA_PAN_ACK, 0).size() == 1);
}

void lifecycle()
{
  gCase = "lifecycle";
  Bench b;
  b.settle();
  gFw.mutedPorts = 7;
  // The charger service goes away with an acknowledgement owed: nothing is sent, and nothing survives into the next generation.
  b.notify(1);
  b.run(2500);
  CHECK(sentPan(PIANO_MCA_PAN_ACK, 1).size() == 3);
  batteryInvalidations = 0;
  gPdUp = false;
  b.p.fLinkChanged = 1;
  b.run(50);
  gFw.sent.clear();
  b.run(5000);
  CHECK(gFw.sent.empty());
  CHECK(batteryInvalidations == 1);
  gPdUp = true; ++gPdUps;
  gFw.mutedPorts = 0;
  b.p.fLinkChanged = 1;
  b.run(3000);
  CHECK(sentPan(PIANO_MCA_PAN_ACK, 1).empty() && sentPan(PIANO_MCA_PAN_ENABLE, 0).size() == 1);
  // A detach's own notification is the last one owed: one acknowledgement, not one per event.
  gFw.sent.clear();
  gFw.portLatency = 400;
  b.notify(0); b.run(100); b.notify(0); b.run(100); b.notify(0);
  b.run(3000);
  CHECK(sentPan(PIANO_MCA_PAN_ACK, 0).size() == 2 && !b.p.fMca.pan_pending);
  // Sleep: nothing leaves while the handover is asked for, and what was owed goes out after the wake, once.
  gFw.sent.clear();
  gFw.portLatency = 40;
  gFw.mutedPorts = 1;
  b.notify(0);
  b.run(100);
  b.p.fHandover.request(true);
  b.run(3000);
  CHECK(sentPan(PIANO_MCA_PAN_ACK, 0).size() == 1);
  gFw.mutedPorts = 0;
  b.p.fHandover.request(false);
  b.run(3000);
  CHECK(sentPan(PIANO_MCA_PAN_ACK, 0).size() == 2 && !b.p.fMca.pan_pending);
  // A stale frame of the previous link never becomes an acknowledgement on this one.
  gFw.sent.clear();
  b.notify(0);
  ++b.p.fPanEpoch;
  b.run(1500);
  CHECK(sentPan(PIANO_MCA_PAN_ACK, 0).empty());
  // The overflowed ring asks for the port again.
  gFw.sent.clear();
  b.p.fPanLost = true;
  b.run(1500);
  CHECK(sentPan(PIANO_MCA_PAN_ENABLE, 0).size() == 1);
  // The codec linked again by a wake: the enable once, no old acknowledgement.
  gFw.mutedPorts = 1;
  b.notify(0);
  b.run(100);
  gFw.mutedPorts = 0;
  gFw.sent.clear();
  batteryInvalidations = 0;
  b.p.relinkMca(gNow, "test");
  CHECK(batteryInvalidations == 1);
  b.run(1500);
  CHECK(sentPan(PIANO_MCA_PAN_ENABLE, 0).size() == 1 && sentPan(PIANO_MCA_PAN_ACK, 0).empty());
}

// The model's distance from the source folding back to the zero limit, over the poll's phase and the firmware's read time, with the
// worker held all along. These are the model's milliseconds, not the tablet's.
void foldTiming()
{
  gCase = "foldback timing";
  uint64_t first = ~0ull, last = 0, effect = 0;
  for (const unsigned read : {5u, 20u, 80u, 150u}) {
    for (unsigned phase = 0; phase < 100; phase += 5) {
      Bench b;
      b.settle();
      gFw.readLatency = read;
      watchOffer(b.p.fChannel, (9000u / 20) << 16 | 3000u / 50);
      b.run(400 + phase);
      gFw.offerMa = 2950;
      gFw.sent.clear();
      gFw.iclAt = 0;
      b.held = gNow + 1000;
      const uint64_t folded = gNow;
      b.run(1000);
      uint64_t zero = 0;
      for (const auto &s : gFw.sent)
        if (!zero && get32(&s.data[8]) == PIANO_MCA_OP_WRITE && get32(&s.data[12]) == PIANO_MCA_ICL) zero = s.at;
      CHECK(zero && gFw.iclAt && zero - folded <= 200 + read);
      first = std::min(first, zero - folded);
      last = std::max(last, zero - folded);
      effect = std::max(effect, gFw.iclAt - folded);
#ifdef PORTCHARGE_VOTES
      CHECK(gTimes.folds && gTimes.zeroAt == zero && gTimes.offerMs == read && gTimes.ackAt == gFw.iclAt);
#endif
      watchOffer(nullptr, 0);
    }
  }
  std::printf("  model: zero limit issued %llu to %llu ms after the foldback, in effect by %llu ms, the worker held throughout\n",
              (unsigned long long)first, (unsigned long long)last, (unsigned long long)effect);
}

#ifdef PORTCHARGE_VOTES
void votes()
{
  gCase = "published votes";
  gTimes = {};
  Bench b;
  gFw.portLatency = 70;
  b.settle();
  const auto shown = [&] {OSDictionary d; b.p.publishVotes(&d); return d;};
  b.p.fLink.plan.icl_why = PIANO_CHG_ICL_CONN;
  OSDictionary d = shown();
  CHECK(d.text["ICLVote"] == "connector hot" && !d.text.count("PumpInputVote"));
  CHECK(d.number["PortAnswerMs"] == 70 && d.number["PortAnswerMaxMs"] == 70 && !d.number["PortOwed"]);
  CHECK(d.number["OfferZeroSentMs"] == ~0u && d.number["OfferZeroAckMs"] == ~0u && d.number["OfferZeroReadMs"] == ~0u);
  gFw.mutedPorts = 4;
  b.notify(2);
  b.run(3500);
  d = shown();
  CHECK(d.number["PortUnanswered"] == 3);
  CpSession &s = b.session;
  gCpSess = &s;
  const struct {unsigned budget, apdo, mv, ma; const char *vote;} rows[] = {
    {4100, 5000, 9000, 4100, "standard source"}, {5000, 6000, 9000, 5000, "verified, read again due"},
    {6000, 6100, 9000, 6000, "verified source"}, {6000, 3000, 9000, 3000, "source offer"}, {6000, 6100, 11400, 5877, "67 W"}};
  for (const auto &r : rows) {
    s.st.state = PIANO_CPS_CC;
    s.st.req_mv = r.mv;
    s.sys.apdo_ma = r.apdo;
    s.drv.source_budget_ma = r.budget;
    s.plan.out.req_valid = PIANO_CP_REQ_BUCK;
    d = shown();
    CHECK(d.text["PumpInputVote"] == r.vote && d.number["PumpInputVoteMA"] == r.ma && d.text["ICLVote"] == "pump session");
  }
  s.st.state = PIANO_CPS_IDLE;
  s.attachMs = 2000; s.sessionStartMs = 5500; s.stopProofMs = 90;
  gMippsAttachMs = 2000; gMippsDoneMs = 4000;
  d = shown();
  CHECK(d.text["PumpInputVote"] == "none" && !d.number["PumpInputVoteMA"]);
  CHECK(d.number["PumpStartMs"] == 3500 && d.number["PumpStopProofMs"] == 90 && d.number["MiPPSProofMs"] == 2000);
  s.attachMs = 9000;                                  // another attach: the old session's start says nothing about it
  CHECK(!shown().number["PumpStartMs"]);
  // The fold's own times, down to the worker's read-back.
  watchOffer(b.p.fChannel, (9000u / 20) << 16 | 3000u / 50);
  b.run(300);
  gFw.offerMa = 2950;
  b.run(300);
  b.p.fCycleDue = gNow;
  b.next = gNow;
  b.run(1500);
  d = shown();
  std::printf("  model: zero limit sent %llu, answered %llu, read back %llu ms after the fold was seen\n",
              (unsigned long long)d.number["OfferZeroSentMs"], (unsigned long long)d.number["OfferZeroAckMs"],
              (unsigned long long)d.number["OfferZeroReadMs"]);
  CHECK(d.number["OfferFolds"] == 1 && d.number["OfferZeroSentMs"] <= 1 && d.number["OfferZeroAckMs"] <= 61);
  CHECK(d.number["OfferZeroReadMs"] >= d.number["OfferZeroAckMs"] && d.number["OfferZeroReadMs"] < 1500);
  for (const auto &t : d.text) for (const char *no : {"dapter", "erial", "key"}) CHECK(t.second.find(no) == std::string::npos);
  gCpSess = nullptr;
  gMippsAttachMs = gMippsDoneMs = 0;
}
#endif

// A supply swapped while the system sleeps, shorter than any poll of ours: only the port controller's latched change tells.
void sleepSwap()
{
  gCase = "a supply change inside a sleep";
  struct {bool change, gone; uint64_t closed;} rows[] = {{false, false, 0}, {true, false, 1}, {false, true, 1}};
  for (const auto &r : rows) {
    Bench b;
    b.settle();
    auto &h = b.p.fHistory;
    h.observe(1000, true, false, 1);
    h.connector(true, false);
    b.p.fHandover.request(true);
    b.p.fHandover.update(b.p.fHandover.snapshot(), gNow);
    CHECK(b.p.fHandover.active());
    // The UCSI status answer as it arrives during the handover, through the worker's own receive path.
    auto status = [&](bool connected, bool change) {
      auto &c = b.p.fContract;
      piano_contract_init(&c);
      piano_contract_link(&c, 1);
      c.initialized = c.enabled = 1;
      uint8_t request[PIANO_CONTRACT_REQUEST_MAX];
      const uint32_t seq = c.seq;
      uint64_t control = 0;
      for (unsigned i = 0; i < 200 && c.seq == seq; ++i) {
        const uint32_t n = piano_contract_next(&c, gNow, request);
        if (!n) {gNow += 200; continue;}
        const uint32_t op = get32(request + 8);
        std::vector<uint8_t> m(op == PIANO_CONTRACT_WRITE ? 16 : 64);
        put32(&m[0], PIANO_CONTRACT_OWNER); put32(&m[4], 1); put32(&m[8], op);
        if (op == PIANO_CONTRACT_WRITE) control = get32(request + 20);
        else {
          m[12] = 0x10; m[13] = 1;
          const unsigned command = control & 255;
          if (command == 0x12) c.connector_event = change;   // the CCI named the connector (contract_host.cpp has that path)
          uint32_t cci = c.stage == PianoContractProbe ? 0 : command == 1 ? 1u << 27 : command == 4 ? 1u << 29 : 1u << 31;
          if (command == 6) {cci |= 16u << 8; put32(&m[28], 0x4046); m[32] = 1;}
          else if (command == 0x12) {
            cci |= 9u << 8;
            put32(&m[28], (connected ? 1u << 19 | 3u << 16 : 0) | (change ? 1u << 14 : 0));
            put32(&m[32], connected ? test::fixedRdo(1, 3000) : 0);
          }
          put32(&m[16], cci);
        }
        gNow += 20;
        b.deliver(m);
        b.p.serviceMca(gNow);
      }
      CHECK(c.seq != seq && c.status_valid);
    };
    if (r.gone) status(false, true);
    else status(true, r.change);
    b.p.fHandover.request(false);
    b.p.fHandover.update(b.p.fHandover.snapshot(), gNow);
    h.resume(gNow);
    h.observe(gNow + 100, true, false, 1);              // the same pin, the same Rp
    std::printf("  change bit %u, disconnect %u during the sleep: sessions closed %llu\n", r.change, r.gone, (unsigned long long)h.count);
    CHECK(h.count == r.closed && h.active);
  }
}

// ---- admission: what the firmware set and the source say, never a name
void admissionArgs()
{
#include "portcharge_fwset.inc"
}

void admission()
{
  gCase = "admission by capability";
  struct {bool mipps; unsigned keys; bool pump, required;} rows[] = {
    {true, 2, true, true}, {true, 2, false, true}, {true, 0, true, true},     // unchanged: the exchange, or the pump's fresh proof
    {true, 0, false, false}, {false, 0, false, false}, {false, 0, true, false}};
  for (const auto &r : rows) {
    CpSession session;
    alignas(Sc8541) uint8_t driver[sizeof(Sc8541)];
    gCpSess = r.pump ? &session : nullptr;
    gCpHook = r.pump ? reinterpret_cast<Sc8541 *>(driver) : nullptr;   // only its presence is asked
    struct {bool mippsRequired;} o{};
    gArgs.mipps = r.mipps;
    gMippsKeys.count = r.keys;
#include "portcharge_admission.inc"
    if (o.mippsRequired != r.required) std::printf("  MiPPS ids %u, keys %u, pump %u: vendor proof required %u\n", r.mipps, r.keys, r.pump, o.mippsRequired);
    CHECK(o.mippsRequired == r.required);
  }
  gCpSess = nullptr; gCpHook = nullptr;
  // What the answer means to a plain charger: the shipping policy against the model charger, no vendor exchange at all.
  for (const auto &charger : {test::fixedOnly(), test::ppsBank()}) {
    for (const bool required : {true, false}) {
      test::Options opt;
      opt.hv = charger.fixed9Object ? 1 : 2; opt.order = opt.caps = opt.stockTable = true;
      test::Bench plain(charger, opt);
      plain.link.cfg.mipps_required = required;
      plain.m.pd_mipps = required;
      const bool on = plain.untilOn();
      std::printf("  plain %s, vendor proof %s: %s\n", charger.fixed9Object ? "9 V PD" : "PPS", required ? "awaited" : "not awaited", on ? "9 V" : "5 V");
      CHECK(on == !required);
    }
  }
  // A plain source that refuses the PPS word still has its fixed 9 V object.
  {
    test::Options opt;
    opt.hv = 2; opt.order = opt.caps = opt.stockTable = true;
    test::Bench plain(test::thirdParty65(0), opt);
    for (unsigned ma = 500; ma <= 5000; ma += 50) plain.refuse.insert(test::key(PIANO_CHG_PPS, (9000 / 20) << 16 | ma / 50));
    CHECK(plain.untilOn(40) && plain.bus == 9000 && plain.count(PIANO_CHG_PPS) == 1);
  }
  for (const char *name : {"os3", "noid"}) {
    piano_fwset_use(name);
    gArgs.mipps = true;
    admissionArgs();
    CHECK(gArgs.mipps == (piano_fwset_mipps(piano_fwset_active()) != 0));
  }
  piano_fwset_use("os3");
  gMippsKeys.count = 0;
}
}  // namespace

int main(int argc, char **argv)
{
  const std::string only = argc > 1 ? argv[1] : "";
  const struct {const char *name; void (*run)();} cases[] = {
    {"battery-notify", batteryNotifications},
    {"unanswered", unansweredPort}, {"switches-first", switchesFirst}, {"ports", otherPorts}, {"foldback-pps", [] {foldback(PIANO_MCA_PPS, (9000u / 20) << 16 | 3000u / 50);}},
    {"foldback-icl", [] {foldback(PIANO_MCA_ICL, 1500);}}, {"foldback-lost", [] {foldback(PIANO_MCA_ICL, 1500, true);}}, {"cancelled", cancelled},
    {"queue", queueFull}, {"reverse", reverseHold},
    {"fold-timing", foldTiming},
#ifdef PORTCHARGE_VOTES
    {"votes", votes},
#endif
    {"sleep-swap", sleepSwap}, {"lifecycle", lifecycle}, {"admission", admission}};
  for (const auto &c : cases) {
    if (!only.empty() && only != c.name) continue;
    const unsigned failed = gFailed;
    std::printf("%s\n", c.name);
    c.run();
    std::printf("  %s\n", gFailed == failed ? "ok" : "FAILED");
  }
  std::printf("portcharge_host: %u checks, %u failures\n", gChecks, gFailed);
  return gFailed != 0;
}
