// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Charging from a computer or through a dock without touching its USB data (ChargeSource.h), as it ships: the wire of a model charger
// firmware and UCSI PPM -> serviceMca, pumpMca, stepPolicy and publishBattery cut from PianoPower.cpp -> ChargeLink, ChargePolicy and
// PianoMca -> the writes on the wire, the adapter shown to macOS and the power assertions. Beside it the tablet's own USB side: the
// shipping gadget core enumerated by a model host, the presence follower and the connector arbiter.
// The computer cases follow yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4 drivers/soc/power/tests/charge.cpp
// ("Computer port", "A dock that charges the tablet"), rewritten for Piano's firmware. All currents and latencies are the model's.
//   charge_source.sh [tree [case]]
#include <algorithm>
#include <cstdarg>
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
#include "ReverseVbus.h"
#include "FirmwareSource.h"
#include "ChargePumpMca.h"
#include "ChargePumpStatus.h"
#include "ChargeMipps.h"
#include "ChargeLink.h"
#include "ChargeHistory.h"
#include "ChargeLog.h"
#if __has_include("ChargeOffer.h")   // W-644
#include "ChargeOffer.h"
#define FOLLOW_OFFERS 1
#endif
#include "ChargerData.h"
#include "AcDebounce.h"
#include "AdspHealth.h"
#include "BatteryMap.h"
#include "GaugeAlerts.h"
#include "UsbcObservation.h"
#include "UsbcRelay.h"
#include "WakeOnPlug.h"
#include "BatteryReserve.h"
#include "PenCharger/PenPower.h"
#include <PianoDarkIdle.h>
#include <PianoUsbcArbiter.h>
extern "C" {
#include "PianoAdsp.h"
#include "Servreg.h"
#include "PianoFwSets.h"
#include "PortEvents.h"
}
#include "../../PianoDwc3/tests/Dwc3FakeHal.h"
#include "../../PianoDwc3/UsbcPresence.h"

namespace pianolog {bool piano_log_verbose() {return false;}}   // the kernel side of PianoLogVerbose.h
namespace pianopen {bool penPowerDirty() {return false;}}       // no pen on this bench (servicePen is a stand-in below)

namespace {
unsigned gFailed, gChecks;
std::string gCase;
}
#define CHECK(x) do {++gChecks; if (!(x)) {++gFailed; std::printf("FAIL %s: line %d: %s\n", gCase.c_str(), __LINE__, #x);}} while (0)
using namespace pianopower;

// What PianoAudio and PianoSensors read (piano_adsp_quiet): a raise stops a speaker that plays.
namespace {
uint32_t gQuiet;
unsigned gQuietRaises;
}
extern "C" void piano_adsp_quiet_set(uint32_t bits, int on)
{
  gQuietRaises += on && !(gQuiet & bits);
  gQuiet = on ? gQuiet | bits : gQuiet & ~bits;
}

// ---- the kernel's side
struct IOLock {};
struct IOSimpleLock {};
struct OSNumber {static OSNumber *withNumber(uint64_t, unsigned) {static OSNumber n; return &n;} void release() {}};
struct OSString {static OSString *withCString(const char *) {static OSString s; return &s;} void release() {}};
struct OSDictionary {template<class T> void setObject(const char *, const T *) {}};
typedef void *event_t;
#define IOLockLock(l) ((void)(l))
#define IOLockUnlock(l) ((void)(l))
#define IOSimpleLockLock(l) ((void)(l))
#define IOSimpleLockUnlock(l) ((void)(l))
typedef int IOReturn;
constexpr IOReturn kIOReturnSuccess = 0;
typedef uint64_t IOPMDriverAssertionID;
constexpr unsigned kIOPMDriverAssertionCPUBit = 1, kIOPMDriverAssertionPreventSystemIdleSleepBit = 0x100;
constexpr unsigned kIOPMDriverAssertionLevelOff = 0, kIOPMDriverAssertionLevelOn = 255;
struct IOPMrootDomain {
  std::map<uint64_t, std::pair<unsigned, bool>> assertion;
  template<class T> IOPMDriverAssertionID createPMAssertion(unsigned bits, unsigned level, T *, const char *)
  {
    assertion[assertion.size() + 1] = {bits, level == kIOPMDriverAssertionLevelOn};
    return assertion.size();
  }
  void setPMAssertionLevel(IOPMDriverAssertionID id, unsigned level) {assertion.at(id).second = level == kIOPMDriverAssertionLevelOn;}
  void releasePMAssertion(IOPMDriverAssertionID id) {assertion.at(id).second = false;}
  bool on(unsigned bits) const {for (auto &a : assertion) if (a.second.first == bits && a.second.second) return true; return false;}
} gRoot;
struct IOService {static IOPMrootDomain *getPMRootDomain() {return &gRoot;}};
namespace pianopower {IOReturn cancelSystemSleep(const char *, const char *) {return kIOReturnSuccess;}}
typedef uint64_t clock_sec_t;
typedef uint32_t clock_usec_t;
void clock_get_calendar_microtime(clock_sec_t *s, clock_usec_t *u) {*s = 1800000000; *u = 0;}
const char *gWakeReason = "power-key";
extern "C" int piano_s2idle_last_reason(void) {return 0;}
extern "C" const char *piano_s2idle_reason_name(int) {return gWakeReason;}

namespace {
uint64_t gNow = 1000;
pianopower::GaugeOwner gGaugeOwner;
pianopower::ChargingShown gChargingShown;
pianopower::GaugeShown gGaugeShown;
uint32_t gPackCalendarSec;
uint64_t nowMs() {return gNow;}
uint64_t sessionTimeMs() {return gNow;}
void thread_wakeup(event_t) {}
bool gVerbose = std::getenv("CHARGE_SOURCE_LOG") != nullptr;
std::vector<std::string> *gNotes = nullptr;   // where a case keeps the log
__attribute__((format(printf, 1, 2))) void note(const char *fmt, ...)
{
  va_list ap;
  if (gNotes) {
    char line[512];
    va_start(ap, fmt);
    std::vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    gNotes->push_back(line);
  }
  va_start(ap, fmt);
  if (gVerbose) {std::printf("%8llu ", (unsigned long long)gNow); std::vprintf(fmt, ap); std::printf("\n");}
  va_end(ap);
}
// PianoPower.cpp parseArgs's defaults, without the pump and the MiPPS exchange (no SC8541, no keys: a computer has neither).
struct Args {
  bool dpLive = false, mipps = false, reverseVbus = false, sourceLease = false, ownBus = true, write = true;
  uint32_t ucsi = 1, writeMs = 3000, ps = 1, psFloor = 0, psInject = 0;
  bool psGuard = true, psFields = true, psHealth = true, psAcSync = true, psAcDebounce = true;
} gArgs;
[[maybe_unused]] char gMippsText[200];
[[maybe_unused]] PianoMippsKeys gMippsKeys;
PianoMipps gMipps;
bool gMippsActive, gCpFirst;
uint64_t gMippsDoneMs;
[[maybe_unused]] uint64_t gMippsAttachMs;
[[maybe_unused]] uint32_t gMippsTriedSeq, gMippsAttachSeq;
#ifdef MIPPS_ATTACH
bool gMippsWasAttached;
uint8_t gMippsExhausted;
uint32_t gMippsUps, gMippsLink, gMippsReenters, gMippsAttempts, gMippsGone, gMippsTurnSeq, gMippsRuns, gMippsResultSeen, gMippsLastError,
         gMippsLastVerified, gMippsLastAdapter;
uint64_t gMippsWakeMs, gMippsSourceMs, gMippsTurnMs, gMippsStartMs;
constexpr uint64_t kMippsTurnMs = 10000;
int gPdoCanon = 1;
PianoMcaAux gMippsAux;
void read_random(void *p, size_t n) {for (size_t i = 0; i < n; ++i) static_cast<uint8_t *>(p)[i] = uint8_t(rand());}
#endif
#ifdef MIPPS_ATTACH   // the pump's chip for the shipping runCpSession: on and off as told, its ADC from the bench's charger
constexpr size_t kPumpText = 704;
uint32_t gLadderRefusedPps, gCpFaults;
}  // namespace
namespace pianopower {
struct BenchPump {
  std::function<void(piano_cp_adc *)> sense;
  bool on = false, proven = false;
  uint32_t faults = 0;
  uint8_t flag14 = 0;                       // 0x14: IBUS_UCP_FALL
  std::function<bool()> starved;            // its input is not over twice the cells: the stage switches itself off
  uint64_t guardAt = 0;
  unsigned starts = 0;
  bool stopPending() const {return guardAt != 0;}
  bool switching() const {return on;}
  bool lost() const {return false;}
  bool renew(I2cBus &) {return true;}
  uint32_t takeFaults() {const uint32_t f = faults; faults = 0; return f;}
  uint32_t blockRereads() const {return 0;}
  void pollSwitching(I2cBus &) {if (guardAt && gNow >= guardAt) {guardAt = 0; proven = true;}}
  bool readAdc(I2cBus &, piano_cp_adc *adc)
  {
    if (on && starved && starved()) {on = false; faults |= PIANO_CP_FAULT_HW; flag14 = 0x20;}
    sense(adc);
    return true;
  }
  void fill(piano_cp_in *in) const
  {
    in->present = in->ctrl2_valid = in->stat_valid = 1; in->lost = 0; in->switching = on; in->stop_proven = proven;
    for (auto &s : in->stat) s = 0;
    in->stat[1] = flag14;
  }
  bool start(I2cBus &, uint32_t) {on = true; proven = false; flag14 = 0; ++starts; return true;}
  void stop(I2cBus &, uint32_t) {on = false; proven = false; guardAt = gNow + PIANO_CP_GUARD_MS;}
  bool setBusOcp(I2cBus &, uint32_t) {return true;}
  bool idleAdc(I2cBus &) {return true;}
  void disarm(I2cBus &) {}
};
}  // namespace pianopower
#define Sc8541 BenchPump
namespace {
#endif
Sc8541 *gCpHook;
void *gIo;
#if defined MIPPS_ATTACH && defined FOLLOW_OFFERS
pianopower::ChargeOffers gOffers;
#endif
IOLock gLock, *gChargeLogLock;
char gPsText[512];
bool gPortReads = true;            // the charger PMIC's Type-C block answers over SPMI
PortState gPort;
PortState readPort(void *, const ChargerLayout &) {return gPortReads ? gPort : PortState{};}
void put32(uint8_t *p, uint32_t v) {for (unsigned i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i));}
uint32_t get32(const uint8_t *p) {return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;}

// ---- what is on the port, the charger firmware and the UCSI PPM
struct Write {uint64_t at; uint32_t property, value;};
struct Reply {uint64_t at; std::vector<uint8_t> data;};
struct Firmware {
  std::vector<Reply> replies;
  std::vector<Write> writes;
  std::map<uint32_t, uint32_t> value;
  bool plugged = false, display = false, pd = false;
  uint32_t readMs = 20, writeMs = 60;      // the charger firmware's (tablet 1, 2027-01-01: a cycle of 29 reads in 21 ms, a write 2 ms)
  uint32_t ppmMs = 8;                      // the PPM's answer time (measured about 8 ms; a busy one still answers inside 1.5 s)
  int32_t type = 0;
  unsigned partner = 1, mode = 1;          // UCSI: 1 a computer (DFP), 2 a dock (UFP); 1 USB default, 3 PD, 4 1.5 A, 5 3 A
  uint32_t capableMa = 500;                // what the source gives before its voltage drops: AICL settles there
  uint64_t control = 0;
  bool connectChange = false;
  // A PD source beyond the plain 5 V object (mipps_attach_host.cpp); unset, the model is as above.
  std::vector<std::vector<uint32_t>> list;   // 0x21011's triplets
  std::vector<uint32_t> own;                 // the source's own words, as UCSI gives them (GET_PDOS)
  int pdState = -1;                          // 0x2100d
  // OS4.0.6.0's charger firmware: one more property at 0x2100b and each behind it one id higher. What is asked with the ids of HyperOS 3
  // meets the neighbour; the model below goes on with those.
  bool os4 = false;
  std::vector<uint32_t> asked;               // the charger requests' ids on the wire
  uint32_t busUv = 4950000, rdo = 0, changed = 0;   // changed: more UCSI status change bits (6: a new PD contract)
  std::function<bool(bool write, uint32_t property, const uint8_t *in, uint8_t *out, uint32_t *error)> hook;   // true: answered here

  uint32_t limit() const
  {
    const auto it = value.find(PIANO_MCA_ICL);
    const uint32_t set = it == value.end() ? 100 : it->second;
    return std::min(set, capableMa);
  }
  uint32_t read(uint32_t property) const
  {
    switch (property) {
    case PIANO_MCA_USB_TYPE: return plugged;
    case PIANO_MCA_REAL_TYPE: return plugged ? uint32_t(type) : 0;
    case PIANO_MCA_BUS_VOLTAGE: return plugged ? busUv : 0;
    case PIANO_MCA_BUS_CURRENT: return plugged ? limit() * 1000 : 0;
    case PIANO_MCA_AICL_STATUS: return limit();
    case PIANO_MCA_PD_STATE: return !plugged ? 3 : pdState >= 0 ? uint32_t(pdState) : pd ? 2 : 1;   // 3: nothing there (measured)
    case PIANO_MCA_DATA_ROLE: return plugged;
    case PIANO_MCA_TERM_VOLT: {const auto it = value.find(property); return it == value.end() ? 5200 : 2 * it->second - 3600;}
    case PIANO_MCA_CHARGE_ENABLE: {const auto it = value.find(property); return it == value.end() ? 1 : it->second;}
    case PIANO_MCA_ICL: {const auto it = value.find(property); return it == value.end() ? 100 : it->second;}
    case PIANO_MCA_STATUS: return 3;
    case PIANO_MCA_TBAT: return 30;
    default: {const auto it = value.find(property); return it == value.end() ? 0 : it->second;}
    }
  }
  void answer(uint64_t in, std::vector<uint8_t> r) {replies.push_back({gNow + in, std::move(r)});}
  int take(const void *bytes, uint32_t)
  {
    const uint8_t *p = static_cast<const uint8_t *>(bytes);
    const uint32_t owner = get32(p), op = get32(p + 8);
    if (owner == PIANO_MCA_OWNER_PAN) {
      std::vector<uint8_t> r(24);
      put32(r.data(), owner); put32(&r[4], 1); put32(&r[8], PIANO_MCA_PAN_WRITE);
      answer(40, r);
    } else if (owner == PIANO_CONTRACT_OWNER) {
      std::vector<uint8_t> r(op == PIANO_CONTRACT_WRITE ? 16 : 64);
      put32(r.data(), owner); put32(&r[4], 1); put32(&r[8], op);
      if (op == PIANO_CONTRACT_WRITE) control = get32(p + 20) | uint64_t(get32(p + 24)) << 32;
      else {
        r[12] = 0x10; r[13] = 1;                                 // UCSI 1.1, no optional features
        const unsigned command = control & 255;
        uint32_t cci = !command ? 0 : command == 1 ? 1u << 27 : command == 4 ? 1u << 29 : 1u << 31;
        uint8_t *msg = &r[28];
        if (command == 6) {cci |= 16u << 8; put32(msg, 0x4046); msg[4] = 1;}
        else if (command == 0x12) {
          cci |= 9u << 8;
          put32(msg, plugged ? partner << 29 | (display ? 1u << 22 : 0) | 1u << 21 | 1u << 19 | (pd ? 3u : mode) << 16 |
                               (connectChange ? 1u << 14 : 0) | changed : 0);
          put32(msg + 4, !pd || !plugged ? 0 : rdo ? rdo : 1u << 28 | 300u << 10 | 300u);
          connectChange = false;
          changed = 0;
        } else if (command == 0x10 && plugged && !own.empty()) {
          const unsigned from = (control >> 24) & 255, n = from >= own.size() ? 0 : std::min<unsigned>(unsigned(own.size()) - from, ((control >> 32) & 3) + 1);
          cci |= 4 * n << 8;
          for (unsigned i = 0; i < n; ++i) put32(msg + 4 * i, own[from + i]);
        }
        put32(&r[16], cci);
      }
      answer(ppmMs, r);
    } else if (owner == PIANO_MCA_OWNER) {
      std::vector<uint8_t> r(PIANO_MCA_RESPONSE_BYTES);
      std::memcpy(r.data(), p, 16);
      std::memcpy(&r[20], p + 16, 4);
      const uint32_t id = get32(p + 12), word = get32(p + 20);
      if (asked.size() < 64) asked.push_back(id);
      const uint32_t property = !os4 || id < 0x2100b || id > 0x21028 ? id : id == 0x2100b ? 0x2ffff : id - 1;
      uint32_t error = 0;
      if (hook && hook(op == PIANO_MCA_OP_WRITE, property, p + 20, &r[24], &error)) {
        put32(&r[16], error);
      } else if (op == PIANO_MCA_OP_WRITE) {
        value[property] = word;
        writes.push_back({gNow, property, word});
      } else if (property == PIANO_MCA_PDOS) {
        for (size_t i = 0; i < list.size(); ++i) for (unsigned k = 0; k < 3; ++k) put32(&r[24 + 12 * i + 4 * k], list[i][k]);
        if (pd && list.empty() && own.empty()) for (unsigned k = 0; k < 3; ++k) put32(&r[24 + 4 * k], k < 2 ? 5000 : 3000);
      } else put32(&r[24], read(property));
      answer(op == PIANO_MCA_OP_WRITE ? writeMs : readMs, r);
    }
    return 0;
  }
};
Firmware gFw;
}  // namespace
struct PianoAdspChannel {};
extern "C" {
int piano_adsp_send(PianoAdspChannel *, const void *data, uint32_t length) {return gFw.take(data, length);}
uint32_t piano_qrtr_charger_pd(uint32_t *ups) {*ups = 1; return SERVREG_STATE_UP;}
void piano_adsp_wake() {}
void piano_adsp_sleep_monitor() {}
int piano_usbc_arbiter_pan(const uint8_t *, uint32_t) {return 0;}
int piano_usbc_relay_receive(const uint8_t *, uint32_t) {return 0;}
int piano_usbc_relay_attached() {return 0;}
void piano_usbc_dp_revoke() {}
}
namespace {
#include "portcharge_types.inc"
BatteryValues gShown;
Reserve gReserve;
ReserveView gLevel = {true, false, false, kTimeUnknown};
}  // namespace

namespace pianopower {const ReserveView &batteryReserve() {return gLevel;}}
[[maybe_unused]] static void pianoBatteryInvalidate(void *) {}
class PianoPower;
static bool pianoBatteryUpdate(PianoPower *, const BatteryValues &v)
{
  if (!v.known) return true;
  gShown = v;
  gLevel = reserve(gReserve, v, v.sampleMs);   // PianoBattery.cpp's own step, on the captured publication
  return true;
}

// ---- the worker: the members the shipping code names; what is outside charging is counted or empty
class PianoPower : public IOService {
 public:
  PianoMca fMca{};
  PianoChargeContract fContract{};
  ChargeLink fLink;
  SleepHandover fHandover;
  ChargeHistory fHistory{};
  GaugeAlerts fAlerts;
  ChargerLayout fCharger;
  ChargerEnable fChgEn;
  ChargerFix fFix;
  ChargeLog fLog;
  CxSnapshot fCxLast;
  PianoAcDebounce fAcDebounce{};
  PianoAdspChannel channel, *fChannel = &channel;
  IOSimpleLock lock, *fRingLock = &lock;
  static constexpr unsigned kRing = 8;
  struct McaRing {struct {uint32_t length; uint8_t data[PIANO_ADSP_MAX_MESSAGE]; uint64_t dpPan, receivedMs; uint32_t panEpoch;} entries[kRing];};
  McaRing ring{}, *fRing = &ring;
  unsigned fRingHead = 0, fRingCount = 0;
  uint32_t fDropped = 0, fLinkUp = 0, fLinkChanged = 0, fDarkOn = 0;
  bool fDpLinkLost = false, fDpOverflow = false, fPanLost = false, fLinkLost = false, fSpmi = true, fPolicyOn = true;
  bool fShutdownSeen = false;
  uint32_t fPanEpoch = 0, fPanDrained = 0, fPanSleep = 0;
  uint32_t fPanSeq[PIANO_MCA_PAN_PORTS]{}, fPanSentSeq = 0;
  uint64_t fPanAt[PIANO_MCA_PAN_PORTS]{}, fPanSentAt = 0, fRouteDue = 0, fPanRetry = 0;
  uint64_t fDpStatusRequest = 0, fDpStatusCommitted = 0;
  bool fWasUp = false, fChannelUp = false, fGateTimedOut = false;
  uint64_t fChannelSinceMs = 0, fContractRefresh = 0;
  uint32_t fPdUpsLinked = 0;
  uint64_t fCycleStarted = 0;
  uint64_t fRequestDue = 0, fPanDue = 0, fUcsiDue = 0, fCycleDue = 0, fStartMs = 0;
  uint32_t fUcsiNotesLogged = 0, fIgnoredSeen = 0, fIgnoredLogged = 0, fContractLogCount = 0;
  uint8_t fContractLoggedStage = 0xff;
  uint32_t fSendRefusals = 0, fPanAnswerMs = 0, fPanAnswerMaxMs = 0;
  // stepPolicy's and publishBattery's
  GaugeReading fPack[2];
  BatteryHeat fHeat;
  PowerMean fInputMean;
  uint32_t fHeatCycle = 0;
  bool fDesignNoted = false;
  uint64_t fPackContinuousMs = 0;
  PackReading fBattery;
  bool fGauges = true, fPolicyEnded = false, fWopAttachedBeforeSleep = false, fWopPlanConsumer = false, fPdWasUp = false;
  bool fCpCtrlHeld = false, fHandoverFault = false, fHoldOn = false, fHoldFailed = false, fCxHave = false, fUsbInDisagree = false;
  uint32_t fShutdownAsk = 0, fShutdownDone = 0, fPdUpsSeen = 0, fSafetyValid = 1, fConfigRevision = 0, fPsPublishCycles = 0;
  uint64_t fShutdownUntil = 0, fPdUpMs = 0, fPackMs = 0, fCablePoll = 0, fSafetyMs = 0, fChargerEarlyNotedMs = 0, fAcRecheckDue = 0;
  uint8_t fCpCtrl = 0, fCableState = 0xff;
  struct {const pianodark::Block *block() const {return nullptr;}} fDark;   // the display's state is not known here: lit
  struct Thermal {IOReturn callPlatformFunction(const char *, bool, void *, void *, void *, void *) {return 1;}} *fThermal = nullptr;
  IOPMDriverAssertionID fHoldId = 0;
  uint64_t acknowledged = 0;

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
  static void channelReceive(void *context, const uint8_t *data, uint32_t length);
  void stepPolicy(uint64_t now);
  void recordCharge(const LinkView &v, const LinkOutcome &o);
  void setHold(bool on);
  void publishBattery(uint64_t t, const PortState *port);
  void debounceExternal(BatteryValues &v, const PackReading &published, int gone, uint64_t t);
  void heatPacks(GaugeReading *packs, uint64_t now);
  void heatOthers(const piano_board_temps &board, bool ok, uint32_t boardAge, uint64_t now);
  void plugAtSleepEntry(const char *) {}   // tests/sleep/plug_at_entry_host.py

  void serviceSource(uint64_t) {}
  void servicePen(uint64_t) {}
  bool portHeld() const {return fMca.source_blocks_writes || pianopen::penPowerDirty();}
  void stepQuiet(uint64_t now);
  PowerQuiet fQuiet = {};
  static constexpr uint32_t kQuietCapMs = 60000;
  uint32_t fRelinks = 0;
  void publishDpUsbc(uint64_t = 0) {}
  uint32_t events = 0;   // all that were to be logged
  void logMcaEvents() {events |= fMca.events; fMca.events = 0;}
  void logMcaNotification(const uint8_t *, uint32_t) {}
  void logFirmwareContract() {}
#ifdef MIPPS_ATTACH
  void offerFirmwarePdos(bool cycleComplete);
  uint8_t fPdoOfferLoggedN = 0, fPdoOfferLogs = 0;
#else
  void offerFirmwarePdos(bool ready) {piano_contract_sample_pdos(&fContract, fMca.pdo, fMca.pdos, ready, 1);}
#endif
  void mcaLine(char *line, size_t) {*line = 0;}
  void diagLine(char *line, size_t) {*line = 0;}
  void diagPortLine(char *line, size_t, bool) {*line = 0;}
#ifdef MIPPS_ATTACH   // mipps_attach_host.cpp runs the shipping ones
  const char *mippsWait(uint64_t now) const;
  bool mippsEligibleNow(uint64_t now) const;
  bool mippsFirstTurn(uint64_t now) const;
  void mippsText(char *buf, size_t cap, uint64_t now) const;
  bool mippsResultCurrent() const;
  bool mippsExchangeCurrent() const;
  bool mippsFailedCurrent() const;
  void serviceMipps(uint64_t now);
  bool cpMcaAuthCurrent() const;
  bool cpMcaAuthPending(uint64_t now) const;
  bool cpStandardCurrent(uint64_t now, bool *unavailable = nullptr, bool holding = false, bool buck = false) const;
  bool buckStandardCurrent(uint64_t now) const;
  void runCpSession(uint64_t now, I2cBus &bus);
  void pumpText(char *buf, size_t cap) const;
  int32_t pumpInputMw() const;
  struct Pins {struct {struct {bool va = true;} page;} sda, scl;};
  Pins gBuses[2];
  GaugeReading readGauge(I2cBus &) const {return fPack[0];}
  GaugeReading readBus(Pins &) const {return fPack[1];}
#else
  bool mippsExchangeCurrent() const {return false;}
  bool mippsFailedCurrent() const {return false;}
  bool mippsFirstTurn(uint64_t) const {return false;}
  bool cpMcaAuthCurrent() const {return false;}
  bool cpMcaAuthPending(uint64_t) const {return false;}
  bool cpStandardCurrent(uint64_t, bool * = nullptr, bool = false, bool = false) const {return false;}
  bool buckStandardCurrent(uint64_t) const {return false;}
#endif
  void applyChargeRequest(uint64_t) {}
  void sampleSafety(uint64_t now, I2cBus * = nullptr) {fSafetyMs = now;}
  bool boardTemps(piano_board_temps &b, uint64_t)
  {
    b = {};
    b.version = PIANO_BOARD_TEMPS_VERSION; b.valid = 15; b.state = PIANO_BOARD_TEMPS_RUNNING;
    for (unsigned i = 0; i < 4; ++i) b.milli_c[i] = 30000;
    return true;
  }
  void publishLastCharge() {}
#if defined MIPPS_ATTACH && defined FOLLOW_OFFERS
  void followOffers(uint64_t now, int32_t inMw);
  void publishCharge(uint64_t now, const piano_board_temps *) {followOffers(now, 0);}
#else
  void publishCharge(uint64_t, const piano_board_temps *) {}
#endif
  void logPolicy(const LinkOutcome &, uint64_t) {}
  void wakeOnPlug(int) {}
  void critStep(const BatteryValues *) {}
  void setProperty(const char *, bool) {}
  void setProperty(const char *, uint64_t, unsigned) {}
  void acknowledgeSetPowerState() {acknowledged = gNow;}
};
#include "portcharge_code.inc"
#include "charge_source_code.inc"
#ifdef MIPPS_ATTACH
#include "mipps_attach_code.inc"
#endif

namespace {
// ---- the tablet as a USB device: the shipping gadget core, and the computer that enumerates it
struct Computer {
  using Hal = pianousb::test::FakeHal;
  Hal h;
  pianousb::Gadget<Hal> g{};

  bool attach()
  {
    g.bind(&h, 2, 0x0901);
    h.regs[pianousb::dwc3::DSTS] = pianousb::dwc3::DSTS_DEVCTRLHLT;
    uint32_t waited = 0;
    return g.softReset(true, &waited) && g.init() && g.run(10);
  }
  void step() {while (g.poll()) {} g.pump(); g.tick();}
  void control(uint8_t request, uint16_t value)
  {
    h.complete(0, pianousb::test::setupBytes(0, request, value, 0, 0));
    step();
    h.epEvent(1, pianousb::dwc3::EPT_XFER_NOT_READY, pianousb::dwc3::EP0_NOTREADY_STATUS);
    step();
    h.complete(1);
    step();
  }
  void reset()
  {
    using namespace pianousb::dwc3;
    h.devEvent(DEVT_RESET);
    h.regs[DSTS] = SPEED_HS;
    h.devEvent(DEVT_CONNECT_DONE);
    step();
    control(5, 9);
  }
  void configure() {control(9, 1);}
  void suspend() {h.regs[pianousb::dwc3::DSTS] = pianousb::dwc3::SPEED_HS | 3u << 18; step();}
  void resume() {h.regs[pianousb::dwc3::DSTS] = pianousb::dwc3::SPEED_HS; step();}
};

struct Bench {
  PianoPower p;
  pianousbc::Arbiter arbiter;              // who has the port's data: the connector plan's role and epoch
  uint32_t presenceWord = pianousb::UsbcPresence::kUnknown;   // the port's presence word (UsbcPresence::next)
  pianousb::UsbcFollow follow;             // PianoDwc3's own: ends the device session
  bool deviceLive = false;
  unsigned sessionsEnded = 0;
  uint64_t next = 0, felt = 0;

  Bench()
  {
    gNow = 1000; gFw = {}; gArgs = {}; gSourcePower = {}; gOffer = {}; gCpSess = nullptr; gCpHook = nullptr; gPort = {}; gPortReads = true;
    gQuiet = gQuietRaises = 0;
    gMipps = {}; gMippsActive = false; gRoot = {}; gShown = {}; gWakeReason = "power-key";
    gGaugeOwner = {}; gChargingShown = {}; gGaugeShown = GaugeShown::complete;
    gOfferLock = &gLock;
#ifdef KEEP_AWAKE
    gAwakeId = 0; gAwakeOn = false;
#endif
    piano_port_reset_for_test();
    piano_port_route_cancel();
    piano_mca_init(&p.fMca, 1, 1);
    piano_mca_allow_board(&p.fMca, 1);
    piano_contract_init(&p.fContract);
    piano_contract_allow_firmware_pdos(&p.fContract, 1);
    piano_contract_allow_canon(&p.fContract, 1);
    LinkOptions o;                         // startCharger's, at the boot defaults
    o.strictContract = o.sourceMax = o.rp = o.hvOrder = o.hvCaps = o.qc = o.fvHot = o.ownBus = o.stockTable = o.hvParity = o.awake = true;
    o.hv = 2;
    o.rpMax = 3000;
    p.fLink.configure(p.fMca, o);
    p.fCharger.found = true;
    p.fAlerts.sampled(0x1e);
    for (auto &g : p.fPack) {
      g.ok = true; g.socPct = 40; g.tempDeciC = 300; g.voltageMv = 3900; g.currentMa = g.averageMa = 300;
      g.fullMah = 4500; g.remainingMah = 1800; g.designMah = 4600;
    }
    p.fBattery = combinePacks(p.fPack, 2);
    p.fLinkUp = p.fLinkChanged = 1;
  }
  void cable(unsigned rpMa)
  {
    gPort = {};
    gPort.ok = true;
    if (!rpMa) return;
    gPort.attached = gPort.sourceSeen = true;
    gPort.cc = 1;
    gPort.rpBits = rpMa == 3000 ? 2 : rpMa == 1500 ? 4 : 8;
  }
  void plug(int32_t type, unsigned rpMa, unsigned partner = 1, bool display = false)
  {
    gFw.plugged = gFw.connectChange = true;
    gFw.type = type;
    gFw.partner = partner;
    gFw.display = display;
    gFw.mode = rpMa == 3000 ? 5 : rpMa == 1500 ? 4 : 1;
    gFw.capableMa = std::max(rpMa, 500u);
    cable(rpMa);
    notify();
  }
  void unplug() {gFw.plugged = false; gFw.pd = false; cable(0); notify();}
  void deliver(const std::vector<uint8_t> &m) {PianoPower::channelReceive(&p, m.data(), uint32_t(m.size()));}
  // The firmware's "changed" message (type 2): the codec reads everything again, the bus first.
  void notify()
  {
    std::vector<uint8_t> m(PIANO_MCA_RESPONSE_BYTES);
    put32(m.data(), PIANO_MCA_OWNER); put32(&m[4], PIANO_MCA_TYPE_NOTIFY);
    deliver(m);
  }
  void connectorChange(bool connect = true)
  {
    std::vector<uint8_t> m(24);
    put32(m.data(), PIANO_CONTRACT_OWNER); put32(&m[4], 2); put32(&m[8], PIANO_CONTRACT_NOTIFY);
    gFw.connectChange = connect;
    gFw.changed = connect ? 0 : 1u << 6;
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
  void pass()
  {
    p.fPackMs = p.fPackContinuousMs = gNow;
    if (gNow >= felt + 700) {
      felt = gNow;
      for (auto &g : p.fPack) g.tempWord = uint16_t(3032 + gNow / 40000 % 2);   // 30 degC, and no battery stands still
      p.heatPacks(p.fPack, gNow);
    }
    gPackCalendarSec = 1800000000 + uint32_t(gNow / 1000);
    p.serviceMca(gNow);
#ifdef MIPPS_ATTACH
    p.serviceMipps(gNow);
    if (gCpSess && p.fWasUp && piano_contract_status_fresh(&p.fContract, gNow) && (!p.fContract.connected || !p.fContract.sink))
      gCpSess->revokedAuthMs = gNow;       // runCpSession's, without its pump
    // serviceCp's own condition: a list that changed does not wait for the next turn
    if (gCpHook && (gNow >= gCpSess->nextMs ||
                    (gCpSess->plan.owns_volt && gCpSess->st.state < PIANO_CPS_STOPPING && offerFolded()))) {
      const I2cIo io = {};
      I2cBus bus(io);
      p.runCpSession(gNow, bus);
      p.serviceMca(gNow);                  // what it queued leaves in this pass, as in the worker's
    }
    (void)piano_power_offer_poll();
#endif
    next = deadline();
#ifdef MIPPS_ATTACH
    if (gCpHook) next = std::min(next, gCpSess->nextMs);
    if (gMippsWakeMs && gMippsWakeMs < next) next = gMippsWakeMs;
#endif
    const auto seen = piano_usbc_observe(&p.fContract, 1, 1, gNow);
    arbiter.ucsi(seen, gNow);
    const bool known = piano_contract_status_fresh(&p.fContract, gNow);
    presenceWord = pianousb::UsbcPresence::next(presenceWord, known, known && p.fContract.connected,
                                                p.fContract.status_raw[3] >> 5);
    const uint32_t word = presenceWord;
    bool budgets = false;
    const auto what = follow.step(true, word, deviceLive, true, gNow * 1000, &budgets);
    sessionsEnded += what == pianousb::FollowDo::clear;
    follow.done(what, word, true, &budgets);
  }
  void run(uint64_t ms, const std::function<void()> &each = {})
  {
    for (const uint64_t end = gNow + ms; gNow < end; ++gNow) {
      for (size_t i = 0; i < gFw.replies.size();) {
        if (gFw.replies[i].at > gNow) {++i; continue;}
        const auto m = gFw.replies[i].data;
        gFw.replies.erase(gFw.replies.begin() + long(i));
        deliver(m);
      }
      if (p.fRingCount || p.fLinkChanged || gNow >= next) {pass(); if (each) each();}
    }
  }
  uint32_t icl() const {return gFw.read(PIANO_MCA_ICL);}
  size_t mark() const {return gFw.writes.size();}
  size_t count(uint32_t property, size_t from = 0) const
  {
    return size_t(std::count_if(gFw.writes.begin() + long(from), gFw.writes.end(), [&](const Write &w) {return w.property == property;}));
  }
  // Nothing of ours may drive D+/D- or the port's roles.
  size_t dataLineWrites(size_t from = 0) const
  {
    return count(PIANO_MCA_QC_VOLT, from) + count(PIANO_MCA_QC_PULSE, from) + count(PIANO_MCA_DATA_ROLE, from) +
           count(PIANO_MCA_CC_TOGGLE, from) + count(PIANO_MCA_SNK_SRC, from);
  }
  void sleep(uint64_t ms, const char *reason, const std::function<void()> &asleep = {})
  {
    p.fHandover.request(true);
    next = 0;
    run(3000);
    if (asleep) asleep();
    gNow += ms;                            // nothing runs: the firmware's answers wait
    gWakeReason = reason;
    p.fHandover.request(false);
    next = 0;
  }
};

const char *kState[] = {"unconfigured", "configured", "suspended", "re-enumerating"};

// A computer that powers the tablet, in each state its USB side can be in: the data session stays the gadget's, the input keeps what the
// port gives, and macOS is shown that port. While the computer enumerates again the firmware detects the source again and the port has
// no reading for a moment.
void computer(int32_t type, unsigned rpMa, bool display)
{
  const uint32_t give = rpMa > 500 ? rpMa : type == PIANO_CHG_T_CDP ? 900 : 500;
  for (unsigned state = 0; state < 4; ++state) {
    gCase = std::string(type == PIANO_CHG_T_SDP ? "SDP" : "CDP") + " at " + std::to_string(rpMa) + " mA" + (display ? ", display, " : ", ") + kState[state];
    Bench b;
    Computer pc;
    CHECK(pc.attach());
    b.plug(type, rpMa, 1, display);
    gFw.capableMa = give;
    pc.reset();
    if (state) pc.configure();
    if (state == 2) pc.suspend();
    b.deviceLive = pc.g.sessionLive();
    CHECK(b.deviceLive == (state == 1 || state == 3));
    b.run(20000);
    CHECK(b.icl() == give);
    CHECK(b.arbiter.plan().data == 2 && b.arbiter.plan().valid);   // the tablet is the device
    const uint64_t epoch = b.arbiter.epoch();
    const size_t mark = b.mark();
    uint32_t least = b.icl();
    const auto watch = [&] {least = std::min(least, b.icl());};
    if (state == 3) {
      pc.reset();
      b.deviceLive = pc.g.sessionLive();
      CHECK(!b.deviceLive);
      gPort.sourceSeen = false; gPort.rpBits = 0;   // attached, and no Rp in this reading (decodeTypec)
      gFw.ppmMs = 1000;                    // the connector changed, and its status is still on the way at the decision
      for (unsigned k = 0; k < 3; ++k) {
        b.connectorChange();
        b.notify();
        b.run(2500, watch);
      }
      b.cable(rpMa);
      gFw.ppmMs = 8;
      pc.configure();
      b.deviceLive = pc.g.sessionLive();
      CHECK(b.deviceLive);
    }
    b.run(20000, watch);
    CHECK(least == give && b.icl() == give);
    CHECK(b.dataLineWrites() == 0 && b.count(PIANO_MCA_PD_FIXED) == 0 && b.count(PIANO_MCA_PPS) == 0);
    if (state != 3) CHECK(b.count(PIANO_MCA_ICL, mark) == 0);
    CHECK(b.arbiter.plan().data == 2);
    CHECK(b.arbiter.epoch() == epoch);
    CHECK(b.sessionsEnded == 0);
    CHECK(pc.g.configured() == (state != 0));
    CHECK(gShown.external && gShown.adapter && !gShown.adapterPd);
    CHECK(gShown.power.adapterKind == (type == PIANO_CHG_T_SDP ? AdapterKind::UsbHost : AdapterKind::UsbCdp));
    CHECK(gShown.adapterMv == 5000 && gShown.adapterMa == give);
    CHECK(!gRoot.on(kIOPMDriverAssertionPreventSystemIdleSleepBit) && !gRoot.on(kIOPMDriverAssertionCPUBit));
  }
}

// A dock that powers the tablet: the tablet is the host, and the dock's D+/D- carry its USB devices, whatever the firmware detected on
// them. Only its Type-C current or its PD contract counts.
void dock(int32_t type, bool pd, bool display)
{
  gCase = std::string("dock, type ") + std::to_string(type) + (pd ? ", PD" : "") + (display ? ", display" : "");
  Bench b;
  gFw.pd = pd;
  b.plug(type, 3000, 2, display);
  b.run(90000);
  CHECK(b.arbiter.plan().data == 1 && b.arbiter.plan().valid);
  const uint64_t epoch = b.arbiter.epoch();
  b.run(90000);
  CHECK(b.dataLineWrites() == 0);
  // The gadget's session is off for a dock, written once: its D+ pull-up is for a computer or a charger (UsbcPresence.h).
  CHECK(b.arbiter.plan().data == 1 && b.arbiter.epoch() == epoch && b.sessionsEnded == 1 && !b.follow.session());
  CHECK(b.icl() == 3000);
  CHECK(gShown.adapter && gShown.adapterMa == 3000 && gShown.power.adapterKind == (pd ? AdapterKind::UsbPd : AdapterKind::TypeC));
}

// A dock whose data lines look like a dedicated charger's, at the default Rp: the port's 500 mA, not a charger's 1500.
void quietDock()
{
  gCase = "a dock at the default Rp";
  Bench b;
  b.plug(PIANO_CHG_T_DCP, 500, 2);
  b.run(30000);
  CHECK(b.icl() == 500 && gShown.adapterMa == 500 && gShown.power.adapterKind == AdapterKind::TypeC);
}

// The same type from a charger is still QC, and a charger is still shown as one.
void charger()
{
  gCase = "a QC charger";
  Bench b;
  b.plug(PIANO_CHG_T_HVDCP3, 500);
  b.run(60000);
  CHECK(b.count(PIANO_MCA_QC_VOLT) > 0);
  CHECK(gShown.power.adapterKind == AdapterKind::QuickCharge);
  CHECK(gRoot.on(kIOPMDriverAssertionPreventSystemIdleSleepBit) && gRoot.on(kIOPMDriverAssertionCPUBit));
  b.p.fLink.cfg.pause = 1;                 // the user holds the battery: nothing to supervise, a closed cover may sleep
  b.run(10000);
  CHECK(gRoot.on(kIOPMDriverAssertionPreventSystemIdleSleepBit) && !gRoot.on(kIOPMDriverAssertionCPUBit));
  gCase = "a DCP charger on a USB-A cable";
  Bench d;
  d.plug(PIANO_CHG_T_DCP, 500);
  gFw.capableMa = 1500;
  d.run(30000);
  CHECK(d.icl() == 1500 && gShown.adapterMa == 1500 && gShown.power.adapterKind == AdapterKind::Dedicated);
}

// The offer ends with the source.
void replaced()
{
  gCase = "another computer";
  Bench b;
  b.plug(PIANO_CHG_T_SDP, 3000);
  b.run(20000);
  CHECK(b.icl() == 3000);
  b.unplug();
  b.run(6000);
  CHECK(b.icl() == 100 && !gShown.external);
  size_t mark = b.mark();
  b.plug(PIANO_CHG_T_SDP, 500);
  gPort.sourceSeen = false; gPort.rpBits = 0;   // the new cable's first readings say nothing
  gFw.ppmMs = 1000;
  b.connectorChange();
  b.run(20000);
  for (size_t i = mark; i < gFw.writes.size(); ++i)
    if (gFw.writes[i].property == PIANO_MCA_ICL) CHECK(gFw.writes[i].value <= 500);
  // the port sources power itself now: its boost is no computer
  gCase = "a USB device after a computer";
  Bench o;
  o.plug(PIANO_CHG_T_SDP, 3000);
  o.run(20000);
  gPort.sourceSeen = false; gPort.sinkSeen = true; gPort.rpBits = 0;
  mark = o.mark();
  o.run(12000);
  for (size_t i = mark; i < gFw.writes.size(); ++i)
    if (gFw.writes[i].property == PIANO_MCA_ICL) CHECK(gFw.writes[i].value <= 500);
  CHECK(!gShown.adapter);
}

// What the input really carries: the port says 3 A and gives 1.8. The limit follows the offer, AICL finds the rest, once.
void weak()
{
  gCase = "a computer that gives less than it offers";
  Bench b;
  b.plug(PIANO_CHG_T_SDP, 3000);
  gFw.capableMa = 1800;
  b.run(30000);
  CHECK(b.icl() == 3000 && gFw.limit() == 1800);
  CHECK(b.p.fLink.plan.ramp_used_ma == 1800);
  CHECK(b.count(PIANO_MCA_RERUN_AICL) == 1);
  CHECK(gShown.adapterMa == 3000);         // the source's offer; the measured draw stays the bus current's
  b.run(60000);
  CHECK(b.count(PIANO_MCA_RERUN_AICL) == 1);
}

// A plug in sleep wakes the tablet, maybe with its cover closed: it stays up until the source is named, on while a charger charges it, and
// no longer for a computer.
void asleep(int32_t type, unsigned rpMa, const char *reason, bool holds)
{
  gCase = std::string("plugged in asleep, type ") + std::to_string(type) + ", wake " + reason;
  Bench b;
  b.run(10000);
  uint64_t from = 0, to = 0, gap = 0;
  bool named = false;
  b.sleep(600000, reason, [&] {if (type) {b.plug(type, rpMa); gFw.capableMa = std::max(rpMa, 500u);}});
  const uint64_t woke = gNow;
  b.run(15000, [&] {
    const bool cpu = gRoot.on(kIOPMDriverAssertionCPUBit);
    named |= b.p.fLink.st.type >= 0;
    if (cpu) {if (!from) from = gNow; to = gNow;}
    if (!cpu && type && (!named || type == PIANO_CHG_T_DCP)) ++gap;
  });
  std::printf("  %s: awake for the source %llu..%llu ms after the wake\n", gCase.c_str(), (unsigned long long)(from ? from - woke : 0),
              (unsigned long long)(to ? to - woke : 0));
  CHECK((from != 0) == holds);
  if (holds) CHECK(gap == 0 && from - woke <= 1);
  if (type != PIANO_CHG_T_DCP) CHECK(!holds || to - woke < 5000);
  CHECK(gRoot.on(kIOPMDriverAssertionCPUBit) == (type == PIANO_CHG_T_DCP));
  CHECK(gRoot.on(kIOPMDriverAssertionPreventSystemIdleSleepBit) == (type == PIANO_CHG_T_DCP));
  if (type) CHECK(b.icl() == std::max(rpMa, type == PIANO_CHG_T_DCP ? 1500u : 500u));
}

// A computer that was in all along: after the wake the input is back at its offer, and the session is the same one.
void resumed()
{
  gCase = "a computer across a sleep";
  Bench b;
  b.plug(PIANO_CHG_T_SDP, 1500);
  b.run(20000);
  CHECK(b.icl() == 1500);
  const uint64_t epoch = b.arbiter.epoch(), count = b.p.fHistory.count;
  b.sleep(600000, "power-key", [&] {CHECK(b.p.acknowledged && b.icl() <= 1500);});
  const uint64_t woke = gNow;
  uint64_t back = 0;
  b.run(20000, [&] {if (!back && b.icl() == 1500 && b.p.fLink.st.icl_set == 1500) back = gNow;});
  std::printf("  %s: 1500 mA again %llu ms after the wake\n", gCase.c_str(), (unsigned long long)(back ? back - woke : 0));
  CHECK(back && b.icl() == 1500);
  CHECK(b.p.fHistory.count == count && b.p.fHistory.active);
  CHECK(b.sessionsEnded == 0 && b.arbiter.plan().data == 2);
  CHECK(b.arbiter.epoch() <= epoch + 1);   // the codec's new link opens one; the partner is the same
  CHECK(b.dataLineWrites() == 0 && gShown.power.adapterKind == AdapterKind::UsbHost && gShown.adapterMa == 1500);
}
}  // namespace

#ifndef MIPPS_ATTACH
// A charger plugged in while music plays (report e1ba3626, W-629): the codec links again to the firmware that runs, and the DSP's other
// clients are not asked to stop. A firmware that is new to the codec still asks for quiet until it is configured.
void playing()
{
  gCase = "a charger while music plays";
  Bench b;
  b.run(10000);
  CHECK(b.p.fMca.links == 1 && gQuietRaises == 1 && !gQuiet);
  for (unsigned plug = 1; plug <= 3; ++plug) {
    gFw.pd = true;
    b.plug(PIANO_CHG_T_PD, 3000);
    b.run(20000);
    CHECK(b.p.fMca.links == 1 + plug);      // the cable's change did link the codec again
    CHECK(gQuietRaises == 1 && !gQuiet);
    CHECK(!b.p.fQuiet.raised && b.icl() == 3000);
    b.unplug();
    b.run(5000);
    CHECK(gQuietRaises == 1 && !gQuiet);
  }
  // the charger domain starts again, and a cable changes before that is configured: quiet until it is
  gCase = "the charger firmware starts again, with a cable change";
  b.p.fLinkUp = 0; b.p.fLinkChanged = 1;
  b.run(1000);
  b.p.fLinkUp = b.p.fLinkChanged = 1;
  b.plug(PIANO_CHG_T_PD, 3000);
  const uint32_t releases = b.p.fQuiet.releases, before = b.p.fMca.links;
  bool early = false;
  b.run(20000, [&] {early |= !gQuiet && b.p.fQuiet.releases == releases;});
  CHECK(b.p.fMca.links == before + 2);      // the firmware's own, and the cable's
  CHECK(gQuietRaises == 2 && !gQuiet && !early);
  gCase = "a wake";
  const uint32_t links = b.p.fMca.links;
  b.sleep(60000, "power-key");
  b.run(20000);
  CHECK(b.p.fMca.links == links + 1 && gQuietRaises == 3 && !gQuiet);
}

int main(int argc, char **argv)
{
  const struct {const char *name; std::function<void()> run;} cases[] = {
    {"playing", playing},
    {"sdp", [] {for (bool d : {false, true}) for (unsigned rp : {500u, 1500u, 3000u}) computer(PIANO_CHG_T_SDP, rp, d);}},
    {"cdp", [] {for (bool d : {false, true}) for (unsigned rp : {500u, 1500u, 3000u}) computer(PIANO_CHG_T_CDP, rp, d);}},
    {"dock", [] {for (bool d : {false, true}) for (int t : {3, 5, 6, 7, 8, 9}) for (bool pd : {false, true}) dock(t, pd, d);
                quietDock();}},
    {"charger", charger}, {"replaced", replaced}, {"weak", weak}, {"resumed", resumed},
    {"asleep", [] {asleep(PIANO_CHG_T_SDP, 1500, "usb", true); asleep(PIANO_CHG_T_DCP, 500, "usb", true);
                   asleep(0, 0, "usb", true); asleep(0, 0, "power-key", false);}}};
  bool ran = false;
  for (const auto &c : cases) {
    if (argc > 1 && std::strcmp(argv[1], c.name)) continue;
    ran = true;
    c.run();
  }
  std::printf("charge_source_host: %u checks, %u failure(s)\n", gChecks, gFailed);
  return !ran || gFailed ? 1 : 0;
}
#endif
