// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Who may say what about the battery (GaugeOwner.h), as it ships: the gauges' bus models -> sampleGauges -> publishBattery, both cut
// from PianoPower.cpp -> the real PianoBattery.cpp -> the registry of an IOPMPowerSource. Every check reads that registry or the
// requests the real charger codec sends, so the same file builds against an older tree (gauge_owner.sh TREE) and shows what it did.
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>
#include "PianoBattery.cpp"
#include "BatteryHidSample.h"
#include "ChargeLog.h"
#include "ChargerFix.h"
#include "ChargePumpSession.h"
#include "gauge_model.h"
extern "C" {
#include "PianoFwSets.h"
}

namespace pianolog {bool piano_log_verbose() {return false;}}   // the kernel side of PianoLogVerbose.h
using pianopower::test::fillGauge;
using GaugeModel = pianopower::test::Gauge;

namespace {
unsigned gFailed, gChecks;
const char *gCase = "";
#define CHECK(x) do {++gChecks; if (!(x)) {++gFailed; std::printf("FAIL %s: line %d: %s\n", gCase, __LINE__, #x);}} while (0)

uint64_t gUp = 100000, gSlept = 0;               // uptime ms, and what the continuous clock is ahead of it
uint64_t gCalendar = 1800000000;                 // seconds at gUp + gSlept = 0
uint64_t nowMs() {return gUp;}
uint64_t sessionTimeMs() {return gUp + gSlept;}
bool gVerbose = std::getenv("GAUGE_OWNER_LOG") != nullptr;
unsigned gNotes;
__attribute__((format(printf, 1, 2))) void note(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  ++gNotes;
  if (gVerbose) {std::printf("%8llu ", (unsigned long long)gUp); std::vprintf(fmt, ap); std::printf("\n");}
  va_end(ap);
}
typedef uint64_t clock_sec_t;
typedef uint32_t clock_usec_t;
void clock_get_calendar_microtime(clock_sec_t *s, clock_usec_t *u)
{
  *s = gCalendar + (gUp + gSlept) / 1000;
  *u = uint32_t((gUp + gSlept) % 1000 * 1000);
}
struct IOLock {};
[[maybe_unused]] void IOLockLock(IOLock *) {}
[[maybe_unused]] void IOLockUnlock(IOLock *) {}
IOLock gLogLock, *gChargeLogLock = &gLogLock;
char gPsText[512];

// the boot defaults (PianoPower.cpp parseArgs)
struct Args {
  uint32_t write = 1, hv = 2, psFloor = 0, psInject = 0, ownBus = 1;
  bool psGuard = true, psFields = true, psHealth = true, psAcSync = true, psAcDebounce = true;
} gArgs;
struct Pump {PianoCpState st{}; PianoCpPlan plan{}; PianoCpSys sys{}; piano_cp_in drv{};} *gCpSess;
[[maybe_unused]] bool gMippsLastVerified;       // an older tree names the pump by it

GaugeModel gModel[2];
struct Va {uintptr_t va = 1;};
struct Pin {Va page;};
struct GaugeBus {GaugeModel *model; Pin sda, scl;} gBuses[2] = {{&gModel[0], {}, {}}, {&gModel[1], {}, {}}};
GaugeReading readBus(GaugeBus &b, bool readTimes)
{
  I2cBus bus(b.model->io());
  return readGauge(bus, readTimes);
}
#include "gauge_owner_globals.inc"
}  // namespace

class PianoPower : public IOService {
 public:
  GaugeReading fPack[2];
  PackReading fBattery;
  uint64_t fPackMs = 0, fPackContinuousMs = 0, fAcRecheckDue = 0;
  PianoMca fMca{};
  PianoChargeContract fContract{};
  ChargeLink fLink;
  ChargeLog fLog;
  CxSnapshot fCxLast;
  PianoAcDebounce fAcDebounce{};
  uint32_t fPsPublishCycles = 0, fConfigRevision = 0;
  bool fGauges = true, fPolicyOn = true, fCxHave = false, fUsbInDisagree = false;
  unsigned critKnown = 0, critUnknown = 0;

  void sampleGauges(bool readTimes = false);
  void givePacks();
#if __has_include("BatteryHeat.h")
  BatteryHeat fHeat;
  bool fDesignNoted = false;
  void heatPacks(GaugeReading *packs, uint64_t now);
#endif
  void publishBattery(uint64_t t, const PortState *port);
  void debounceExternal(BatteryValues &v, const PackReading &published, int gone, uint64_t t);
  void plugAtSleepEntry(const char *) {}   // tests/sleep/plug_at_entry_host.py
  void critStep(const BatteryValues *v) {++(v && v->known ? critKnown : critUnknown);}
  void openCharger()
  {
#include "gauge_owner_start.inc"
  }
};
#include "gauge_owner_code.inc"

namespace {
constexpr long long kAbsent = -1000000;
void put32(uint8_t *p, uint32_t v) {for (unsigned i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i));}
uint32_t get32(const uint8_t *p) {return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;}

struct Bench {
  PianoPower *p = new PianoPower;
  PortState port;
  std::map<uint32_t, unsigned> asked;            // the codec's reads, by property
  std::map<uint32_t, uint32_t> firmware;         // what the charger firmware answers

  Bench()
  {
    if (gBattery) {gBattery->free(); gBattery->release();}
    gBattery = nullptr;
    gOwner = nullptr;
    gRootAc = {};
    gReserve = {};
    gLevel = {true, false, false, kTimeUnknown};
    gTestRoot.told = gTestRoot.last = 0;
    gUp = 100000;
    gSlept = 0;
    gNotes = 0;
    gArgs = {};
#ifdef GAUGE_OWNER
    gGaugeOwner = {}; gChargingShown = {};
    gGaugeShown = GaugeShown::complete;
    gPackCalendarSec = 0;
#endif
    for (unsigned i = 0; i < 2; ++i) {
      gModel[i] = {};
      fillGauge(gModel[i], 4000 + int(i) * 20, -600, 60, 2700, 4500, 310 + int(i) * 5, 0);
      gModel[i].regs[kGaugeDesign] = 4600;
      gModel[i].regs[kGaugeTimeToEmpty] = 300;
      gModel[i].regs[kGaugeTimeToFull] = 0xffff;
    }
    port.ok = true;
    p->openCharger();
    piano_contract_init(&p->fContract);
    firmware[PIANO_MCA_PACK_VOLTAGE] = 3600;     // the firmware's constants: not Piano's cells
    firmware[PIANO_MCA_PACK_CURRENT] = 77;
  }
  ~Bench() {delete p;}
  Bench(const Bench &) = delete;
  Bench &operator=(const Bench &) = delete;

  void sample() {p->sampleGauges(true);}
  void publish() {p->publishBattery(gUp / 1000, &port);}
  void step(uint64_t ms) {gUp += ms; sample(); publish();}       // one 5 s cadence sample and the decision after it
  void gauges(bool a, bool b) {gModel[0].present = a; gModel[1].present = b;}
  void plug(bool on) {port.sourceSeen = on; port.rpBits = on ? 2 : 0;}
  void charging(int ma) {for (auto &g : gModel) {g.regs[kGaugeCurrent] = g.regs[kGaugeAverageCurrent] = uint16_t(int16_t(ma));}}
  // One codec cycle, every read answered by the firmware model.
  unsigned cycle()
  {
    unsigned n = 0;
    uint8_t q[PIANO_MCA_REQUEST_BYTES];
    piano_mca_refresh(&p->fMca);
    while (piano_mca_next(&p->fMca, q) && n < 200) {
      ++n;
      const uint32_t property = get32(q + 12);
      if (get32(q + 8) != PIANO_MCA_OP_WRITE) ++asked[property];
      std::vector<uint8_t> r(PIANO_MCA_RESPONSE_BYTES);
      std::memcpy(r.data(), q, 16);
      std::memcpy(&r[20], q + 16, 4);
      put32(&r[24], firmware[property]);
      piano_mca_receive(&p->fMca, r.data(), uint32_t(r.size()));
    }
    return n;
  }

  static bool has(const char *key) {return gBattery && gBattery->registry.getObject(key);}
  static long long num(const char *key)
  {
    const OSNumber *n = gBattery ? OSDynamicCast(OSNumber, gBattery->registry.getObject(key)) : nullptr;
    return n ? int32_t(n->unsigned64BitValue()) : kAbsent;
  }
  static bool on(const char *key) {return gBattery && gBattery->registry.getObject(key) == kOSBooleanTrue;}
  static bool off(const char *key) {return gBattery && gBattery->registry.getObject(key) == kOSBooleanFalse;}
  static long long in(const char *dict, const char *key)
  {
    const OSDictionary *d = gBattery ? OSDynamicCast(OSDictionary, gBattery->registry.getObject(dict)) : nullptr;
    const OSObject *o = d ? d->getObject(key) : nullptr;
    if (const OSNumber *n = dynamic_cast<const OSNumber *>(o)) return (long long)n->unsigned64BitValue();
    return o ? o == kOSBooleanTrue : kAbsent;
  }
  static bool noTotals()
  {
    bool any = false;
    for (const char *k : {"Amperage", "InstantAmperage", "PianoNetPowerMW", "AppleRawCurrentCapacity", "AppleRawMaxCapacity", "CycleCount",
                          "DesignCapacity", "NominalChargeCapacity", "BatteryHealth", "PianoGaugeFullyDischarged"})
      if (has(k)) {any = true; if (gVerbose) std::printf("  still there: %s\n", k);}
    return !any && num("TimeRemaining") == -1 && num("AvgTimeToEmpty") == 65535 && num("AvgTimeToFull") == 65535;
  }
};

void allThere()
{
  gCase = "both gauges answer";
  Bench b;
  b.step(0);
  CHECK(b.num("CurrentCapacity") == 60 && b.num("MaxCapacity") == 100);
  CHECK(b.num("Voltage") == 4010 && b.num("Temperature") == 3150 && b.num("CycleCount") == 172);
  CHECK(b.num("Amperage") == -1200 && b.num("AppleRawCurrentCapacity") == 5400 && b.num("AppleRawMaxCapacity") == 9000);
  CHECK(b.off("ExternalConnected") && b.off("IsCharging") && b.on("BatteryInstalled"));
  CHECK(b.on("TelemetryValid"));
  CHECK(gBattery && gBattery->hasHealthPack() && b.p->critKnown == 1 && gTestRoot.told == 1);
}

void missedAndRestored()
{
  gCase = "missed for good, then restored";
  Bench b;
  b.step(0);
  const long long stamp = b.num("UpdateTime");
  CHECK(b.p->registry.getObject(kBatteryHidKey));
  pianoBatteryInvalidate(b.p);
  b.publish();  // a decision with pre-restart readings cannot refresh HID
  CHECK(!b.p->registry.getObject(kBatteryHidKey));
  b.sample();
  CHECK(b.p->registry.getObject(kBatteryHidKey));
  b.gauges(false, false);
  b.step(5000);                                                   // one miss: the last sample stands, marked
  CHECK(b.off("TelemetryValid"));
  CHECK(!b.p->registry.getObject(kBatteryHidKey));
  CHECK(b.num("Temperature") == 3150 && b.num("CycleCount") == 172 && b.num("UpdateTime") == stamp);
  b.step(5000);                                                   // 10 s old: still within two sample periods
  CHECK(b.num("Temperature") == 3150 && b.off("TelemetryValid"));
  b.step(5000);                                                   // unknown from here
  CHECK(!b.has("Temperature"));
  CHECK(!b.has("Voltage"));
  CHECK(!b.has("CycleCount"));
  CHECK(b.noTotals());
  CHECK(b.num("CurrentCapacity") == 60 && b.num("UpdateTime") == stamp);   // the last measured level, never 0 %, with its own time
  CHECK(b.off("TelemetryValid"));
  for (unsigned i = 0; i < 20; ++i) b.step(5000);
  CHECK(b.num("CurrentCapacity") == 60 && !b.has("Temperature") && !b.has("CycleCount"));
  b.gauges(true, true);
  for (auto &g : gModel) {fillGauge(g, 3900, -500, 58, 2610, 4500, 290, 0); g.regs[kGaugeCycles] = 173;}
  b.step(5000);
  CHECK(b.on("TelemetryValid") && b.num("CurrentCapacity") == 58 && b.num("Temperature") == 2900 && b.num("CycleCount") == 173);
  CHECK(b.num("Voltage") == 3900 && b.num("Amperage") == -1000 && b.num("DesignCapacity") == 9200 && b.num("UpdateTime") == stamp + 120);
}

#if __has_include("BatteryHeat.h")
// Both thermistors broken (W-578): the battery keeps its level and its voltage, and shows no temperature rather than a made-up one.
void noTemperature()
{
  gCase = "no temperature";
  Bench b;
  b.step(0);
  CHECK(b.num("Temperature") == 3150);
  for (auto &g : gModel) g.regs[kGaugeTemperature] = 0;
  for (unsigned i = 0; i < 4; ++i) b.step(5000);
  CHECK(b.on("TelemetryValid") && b.num("CurrentCapacity") == 60 && b.num("Voltage") == 4010 && !b.has("Temperature"));
  for (auto &g : gModel) g.regs[kGaugeTemperature] = 3012;
  for (unsigned i = 0; i < 5; ++i) b.step(5000);
  CHECK(b.num("Temperature") == 2800);
}
#endif

void chargerGoesOn()
{
  gCase = "the cable while the gauges miss";
  Bench b;
  b.plug(true);
  b.charging(900);
  b.firmware[PIANO_MCA_CHARGE_ENABLE] = 1;
  b.p->fPolicyOn = false;                                          // the charging current alone says it charges
  b.step(0);
  CHECK(b.on("ExternalConnected") && b.on("IsCharging") && b.in("ChargerData", "IsCharging") == 1 && b.in("AdapterDetails", "Watts") == 15);
  b.gauges(false, false);
  b.step(5000);
  CHECK(b.on("ExternalConnected") && b.on("IsCharging") && b.in("ChargerData", "IsCharging") == 1);   // one miss is not a stop
  b.plug(false);
  b.step(500);
  b.step(500);
  b.step(500);
  CHECK(b.off("ExternalConnected"));
  CHECK(b.off("IsCharging"));
  CHECK(b.in("ChargerData", "IsCharging") == 0 && b.in("AdapterDetails", "Watts") == kAbsent);
  CHECK(gTestRoot.last == kIOPMSetACAdaptorConnected);             // the kernel is told too
  b.step(20000);
  b.plug(true);
  b.step(500);
  CHECK(b.on("ExternalConnected") && b.in("AdapterDetails", "Watts") == 15);
  CHECK(b.off("IsCharging") && !b.has("Amperage"));                // nobody measured it
  CHECK(gTestRoot.last == (kIOPMSetACAdaptorConnected | kIOPMSetValue));
}

void firmwareFlag()
{
  gCase = "no Type-C view: the firmware's online flag";
  Bench b;
  b.port.ok = false;
  b.firmware[PIANO_MCA_USB_TYPE] = 1;
  piano_mca_link(&b.p->fMca, 1);
  b.cycle();
  b.sample();
  b.p->publishBattery(1, nullptr);
  CHECK(b.on("ExternalConnected"));
  b.gauges(false, false);
  b.firmware[PIANO_MCA_USB_TYPE] = 0;
  b.cycle();
  for (unsigned i = 0; i < 4; ++i) {gUp += 500; b.sample(); b.p->publishBattery(1, nullptr);}
  CHECK(b.off("ExternalConnected"));
}

void onePack()
{
  gCase = "one pack missing";
  Bench b;
  b.step(0);
  b.gauges(true, false);
  b.step(5000);
  CHECK(b.num("AppleRawMaxCapacity") == 9000 && b.num("Amperage") == -1200);   // not half of it
  CHECK(b.off("TelemetryValid"));
  gModel[0].regs[kGaugeSoc] = 59;
  gModel[0].regs[kGaugeRemaining] = 2655;
  gModel[0].regs[kGaugeTemperature] = 3032;
  for (unsigned i = 0; i < 3; ++i) b.step(5000);
  CHECK(b.num("CurrentCapacity") == 59 && b.num("Voltage") == 4000 && b.num("Temperature") == 3000);   // the pack that answers
  CHECK(b.noTotals());
  CHECK(b.off("TelemetryValid"));
  b.gauges(true, true);
  b.step(5000);
  CHECK(b.on("TelemetryValid") && b.num("AppleRawMaxCapacity") == 9000 && b.num("CycleCount") == 172);
}

void coldStart()
{
  gCase = "nothing measured yet";
  Bench b;
  b.gauges(false, false);
  b.step(0);
  b.step(20000);
  CHECK(!gBattery);
  b.gauges(false, true);
  b.step(5000);
  CHECK(gBattery && b.num("CurrentCapacity") == 60 && b.num("Voltage") == 4020);   // the level comes at once
  CHECK(b.noTotals());
  CHECK(b.off("TelemetryValid"));
  b.gauges(true, true);
  b.step(5000);
  CHECK(b.on("TelemetryValid") && b.num("CycleCount") == 172 && gBattery && gBattery->hasHealthPack());
}

void implausible()
{
  gCase = "capacities nobody can believe";
  Bench b;
  b.step(0);
  gModel[0].regs[kGaugeFull] = 34110;
  gModel[1].regs[kGaugeFull] = 34110;
  for (unsigned i = 0; i < 4; ++i) b.step(5000);
  CHECK(b.num("CurrentCapacity") == 60);
  CHECK(b.noTotals());
  CHECK(b.off("TelemetryValid"));
  CHECK(b.p->critKnown == 1 && b.p->critUnknown == 4);             // the critical battery watch hears the same as before
}

void sampleTime()
{
  gCase = "a value's time is its sample's";
  Bench b;
  b.step(0);
  const long long stamp = b.num("UpdateTime");
  const unsigned messages = gBattery->messages;
  for (unsigned i = 0; i < 4; ++i) {gUp += 1000; b.publish();}     // decisions between two samples
  CHECK(b.num("UpdateTime") == stamp);
  CHECK(gBattery->messages == messages);
  std::printf("  4 publications of one sample: %u messages to powerd\n", gBattery->messages - messages);
  gSlept += 3600 * 1000;                                           // an hour asleep: published once before the first new sample
  gUp += 1000;
  b.publish();
  CHECK(b.off("TelemetryValid"));
  CHECK(!b.has("Temperature"));
  CHECK(b.num("UpdateTime") == stamp && b.num("CurrentCapacity") == 60);
  CHECK(std::strstr(gPsText, "ps: gauges: unknown"));              // the status text does not repeat the old sample either
  b.step(200);
  CHECK(std::strstr(gPsText, "ps: 60 %"));
  CHECK(b.on("TelemetryValid") && b.num("Temperature") == 3150 && b.num("UpdateTime") >= stamp + 3600);
}

void codecOwner()
{
  gCase = "the charger codec's pack fields";
  Bench b;
  b.sample();
  piano_mca_link(&b.p->fMca, 1);
  b.sample();
  const unsigned requests = b.cycle();
  std::printf("  one codec cycle: %u requests\n", requests);
  CHECK(!b.asked[PIANO_MCA_PACK_VOLTAGE] && !b.asked[PIANO_MCA_PACK_CURRENT]);
  CHECK(b.asked[PIANO_MCA_TBAT] == 1);                             // the firmware's own temperature stays its own
  CHECK(piano_mca_has(&b.p->fMca, McaPackVoltage) && b.p->fMca.value[McaPackVoltage] == 4010);
  CHECK(piano_mca_has(&b.p->fMca, McaPackCurrent) && b.p->fMca.value[McaPackCurrent] == -1200);
  b.gauges(false, false);
  b.sample();
  b.cycle();
  CHECK(!piano_mca_has(&b.p->fMca, McaPackVoltage) && !piano_mca_has(&b.p->fMca, McaPackCurrent));
  b.gauges(true, true);
  b.sample();
  piano_mca_link(&b.p->fMca, 0);                                   // the DSP restarts: the gauges did not
  CHECK(piano_mca_has(&b.p->fMca, McaPackVoltage) && !piano_mca_has(&b.p->fMca, McaTbat));
  CHECK(b.p->fMca.value[McaPackVoltage] == 4010);
}
}  // namespace

int main()
{
  allThere();
  missedAndRestored();
#if __has_include("BatteryHeat.h")
  noTemperature();
#endif
  chargerGoesOn();
  firmwareFlag();
  onePack();
  coldStart();
  implausible();
  sampleTime();
  codecOwner();
  std::printf("gauge owner: %u checks, %u failed\n", gChecks, gFailed);
  return gFailed != 0;
}
