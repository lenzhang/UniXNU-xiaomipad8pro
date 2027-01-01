// SPDX-License-Identifier: BSD-2-Clause-Patent
// What macOS is shown as the battery (PianoBattery.cpp, piano-power-ps=1), from what level 1 reads: the two bq27z561 packs
// (Gauge.h, combined as PackReading) and the charger PMIC's Type-C state (ChargerPmic.h). Pure: no I/O, host-tested.
//
// The property set is the IOPMPowerSource one (xnu iokit/IOKit/pwr_mgt/IOPMPowerSource.h) plus what a Mac's battery shows next to
// it (names only): CurrentCapacity is a percentage with MaxCapacity 100, as on current Macs, and the charge in mAh goes to
// AppleRawCurrentCapacity / AppleRawMaxCapacity / NominalChargeCapacity; DesignCapacity mAh; Voltage mV; Amperage and
// InstantAmperage mA (negative while discharging); Temperature in hundredths of a degree Celsius; CycleCount; TimeRemaining,
// AvgTimeToEmpty and AvgTimeToFull in minutes, 65535 when there is nothing to compute (no current, or not discharging/charging).
//
// PianoBattery applies reserve after the charging decision. Keep a discharging
// gauge's time to empty available even on a weak port. The UI floor does not
// change the low-battery decision.
#ifndef PIANO_POWER_BATTERY_MAP_H
#define PIANO_POWER_BATTERY_MAP_H
#include <stdint.h>
#include "Gauge.h"
#include "BatteryTelemetry.h"
#include "ChargerPmic.h"
#include "GaugeOwner.h"

namespace pianopower {

constexpr unsigned kTimeUnknown = kGaugeTimeUnknown;
constexpr unsigned kCycleCountUnknown = 0xffff;

struct BatteryValues {
  BatteryTelemetry power;
  uint64_t sampleMs = 0;       // monotonic worker timestamp for announcements
  bool known = false;          // a reading to show (until the first one, nothing is published)
  bool implausible = false;    // a reading was there but its capacities are not believable: not published either
  GaugeShown shown = GaugeShown::complete;   // what the gauges' half may say (GaugeOwner.h); the publisher sets it
  bool externalKnown = false;  // the charger's half was seen this time, by the port, the firmware or a battery taking charge
  bool installed = false, external = false, chargeCapable = false, charging = false, full = false;
  bool clamped = false;        // the percentage shown was raised to the floor
  unsigned percent = 0, maxCapacity = 100;
  unsigned rawMah = 0, fullMah = 0, designMah = 0;
  unsigned voltageMv = 0, cycles = 0;
  int amperageMa = 0, instantMa = 0;
  int temperatureCenti = 0;    // 0.01 degC
  bool temperatureValid = false;
  unsigned timeRemaining = kTimeUnknown, timeToEmpty = kTimeUnknown, timeToFull = kTimeUnknown;  // minutes
  bool gaugeFields = false;
  bool packHealth = false;    // piano-power-ps-health=1: complete logical-pack health telemetry for powerd
  bool gaugeStatusValid = false, gaugeFullyDischarged = false, lowCapacity = false;
  uint32_t updateSec = 0;      // the calendar time of this reading (0: unknown, not published; "UpdateTime" on a Mac)
  // the adapter, when a source is seen on the Type-C port (its Rp current, ChargerPmic.h; the firmware's contract at level 2)
  bool healthEnabled = false, healthHold = false, healthPending = false, healthApplied = false;
  unsigned healthStop = 80, healthResume = 75, healthReason = 0, healthRevision = 0;
  bool adapterContractKnown = false;
  bool adapter = false;
  // charge-parity (20261130, the Ubuntu port's top bar): the net battery power (the packs' voltage x current summed, + charging)
  // and the active path/protocol name (piano_charge_path_name, or the pump's while it holds the source)
  bool netValid = false;
  int32_t netMw = 0;
  char pathName[24] = "";
  bool adapterPd = false;      // the numbers come from a PD contract, not just a Type-C Rp
  unsigned adapterMv = 0, adapterMa = 0, adapterWatts = 0;
  uint32_t adapterFamily = 0;  // kIOPSFamilyCode value: 0xe0004009 USB Type-C (UniXNU-sheng ShengBattmgr.c's table)
  // ChargerData (ChargerData.h): why a connected source does not charge, or charges slowly; the publisher sets them from the
  // policy's last decision (all false without the policy: a connected source that does not charge is the generic reason)
  bool holdSoc = false, holdThermal = false, holdRestart = false, holdPause = false;
  bool slowThermal = false, slowPort = false;
  bool acHeld = false;         // AcDebounce.h: ExternalConnected kept at 1 while a drop of the online flag awaits confirmation
  bool rootAcSync = false;     // piano-power-ps-acsync: PianoBattery.cpp mirrors external to IOPMrootDomain (AcDebounce.h)

  int systemTimeRemaining() const { return gaugeFields && timeRemaining == kTimeUnknown ? -1 : int(timeRemaining); }
};

constexpr uint32_t kFamilyTypeC = 0xe0004009u;

// The native 27.3 charge-limit read-back (private evidence notes): the state-dependent half of the
// ShipChargeLimitData dictionary the battery publishes next to the PianoCharge* family (ShipChargeLimitSupported=true and
// ShipChargeLimitComplianceStatePending=false are constants) and what the AppleSMC stand-in's 'BSEC'/'BSCL'/'BSEI' keys mirror.
// status is the 'BSCL' byte (1 off / 2 engaged); uiSoc the 'BSEI' value, 0 when off (on the SMC the key is absent instead).
struct ShipLimitPub {
  bool enabled = false, compliant = false;
  unsigned status = 1, uiSoc = 0;
};

inline ShipLimitPub shipLimitPub(const BatteryValues &v)
{
  ShipLimitPub p;
  p.enabled = v.healthEnabled;
  p.compliant = v.healthEnabled && v.healthHold;
  p.status = v.healthEnabled ? 2u : 1u;
  p.uiSoc = v.healthEnabled ? v.healthStop : 0u;
  return p;
}

// The charger firmware's own view of the source (level 2, PianoMca's McaBusVoltage/McaType/ICL and the PDO list); null at level 1
// and whenever the firmware has not answered yet. What macOS shows as the adapter comes from here when it is available.
struct AdapterReal {
  bool ok = false;      // a reading this cycle
  bool pd = false;      // validated current UCSI PD sink contract
  int32_t mv = 0;       // selected contract voltage
  int32_t ma = 0;       // selected RDO operating current
};

inline unsigned minutes(long mah, long ma)
{
  if (mah <= 0 || ma <= 0) return kTimeUnknown;
  const long m = mah * 60 / ma;
  return m >= long(kTimeUnknown) ? kTimeUnknown - 1 : unsigned(m);
}

// The source as the port and the charger firmware show it.
inline void mapAdapter(BatteryValues &v, const PortState &port, const AdapterReal *real)
{
  v.adapter = true;
  v.adapterFamily = kFamilyTypeC;
  if (real && real->ok && real->mv >= 4000 && real->mv <= 22000 && real->ma > 0) {
    // The firmware's own numbers: the bus it reports (a PD contract at its settled voltage, or 5 V) and the offer in force
    v.adapterMv = unsigned(real->mv);
    v.adapterMa = unsigned(real->ma > 5000 ? 5000 : real->ma);
    v.adapterPd = real->pd;
    v.adapterContractKnown = real->pd;
  } else {
    v.adapterMv = 5000;
    v.adapterMa = rpMilliamps(port.rpBits);
    v.adapterPd = false;
  }
  v.power.adapterKind = v.adapterPd ? AdapterKind::UsbPd : AdapterKind::TypeC;
  v.adapterWatts = (v.adapterMv * v.adapterMa + 500000) / 1000000;
}

// packs: the two readings (either may be missing); pack: their combination; port: null when the Type-C block is not readable;
// floorPct: piano-power-ps-floor; real: the charger firmware's view of the source (null at level 1); nowSec: the reading's
// calendar time (0: unknown).
inline BatteryValues mapBattery(const GaugeReading *packs, unsigned n, const PackReading &pack, const PortState *port,
                                unsigned floorPct, const AdapterReal *real = nullptr, uint32_t nowSec = 0, bool guard = true)
{
  BatteryValues v;
  // The charger's half first: it does not wait for the gauges. On external power: a source's Rp on the Type-C port, else (no
  // port view) a battery that takes charge.
  v.externalKnown = (port && port->ok) || pack.ok;
  v.external = port && port->ok ? port->sourceSeen : pack.charging;
  v.chargeCapable = v.external;
  if (v.external && port && port->ok) mapAdapter(v, *port, real);
  if (!pack.ok) return v;
  // A reading with implausible capacities is not published at all, not even as an update: powerd anchors the percentage it
  // shows on the values it sees first (2026-11-15: pmset said 12 % for a whole boot while the registry tracked 95 -> 90 %),
  // so a garbage FullChargeCapacity must never reach the registry. Both packs together: 2 x bq27z561, design 9200 mAh.
  // A negative remaining would show as 0 % (macOS's low-battery notices), so it is held out too.
  if (guard && (pack.fullMah < 2000 || pack.fullMah > 20000 || pack.remainingMah <= 0 ||
                pack.remainingMah > pack.fullMah + pack.fullMah / 20)) {
    v.implausible = true;
    return v;
  }
  v.known = true;
  v.installed = true;
  v.updateSec = nowSec;
  v.charging = v.external && pack.charging;
  v.full = v.external && (pack.full || pack.socPct >= 100);
  v.percent = unsigned(pack.socPct > 100 ? 100 : pack.socPct < 0 ? 0 : pack.socPct);
  if (!v.external && floorPct && v.percent < floorPct) {
    v.percent = floorPct > 100 ? 100 : floorPct;
    v.clamped = true;
  }
  v.rawMah = unsigned(pack.remainingMah > 0 ? pack.remainingMah : 0);
  v.fullMah = unsigned(pack.fullMah > 0 ? pack.fullMah : 0);
  v.voltageMv = unsigned(pack.voltageMv > 0 ? pack.voltageMv : 0);
  v.instantMa = pack.currentMa;
  long average = 0, design = 0;
  int64_t batteryUw = 0;
  unsigned cycles = 0;
  for (unsigned i = 0; i < n; ++i) {
    if (!packs[i].ok) continue;
    average += packs[i].averageMa;
    batteryUw += int64_t(packs[i].voltageMv) * packs[i].currentMa;
    design += packs[i].designMah;
    if (packs[i].cycles != 0xffff && unsigned(packs[i].cycles) > cycles) cycles = unsigned(packs[i].cycles);
  }
  v.power.batteryPowerMw = divRoundSigned(batteryUw, 1000);
  v.power.measureInput(0, 0);
  v.netMw = int32_t(v.power.batteryPowerMw);
  v.netValid = true;
  v.amperageMa = int(average);
  v.designMah = design > 0 ? unsigned(design) : v.fullMah;
  v.cycles = cycles;
  v.temperatureCenti = pack.tempDeciC * 10;
  v.temperatureValid = !pack.tempBad && pack.tempDeciC > -400 && pack.tempDeciC < 900;
  if (pack.discharging) v.timeToEmpty = minutes(v.rawMah, -average > 0 ? -average : -long(pack.currentMa));
  if (pack.charging && v.fullMah > v.rawMah) v.timeToFull = minutes(long(v.fullMah) - long(v.rawMah), average > 0 ? average : pack.currentMa);
  v.timeRemaining = v.charging ? v.timeToFull : !v.external ? v.timeToEmpty : kTimeUnknown;
  return v;
}

// What macOS is shown as "charging" (docs/drivers/charging-policy.md 33.8). Near full the battery takes little, and a short load above the
// charger's power takes even that: the word follows at once when charging starts or may not go on, and a minute late when only the
// current dips. A low battery gets no such minute: its warnings must not wait (BatteryReserve.h). Nor does a plug that the hardware no
// longer sees, while the firmware or the AC debounce still holds the power source.
constexpr int kChargingShownMa = 50;
constexpr uint64_t kChargingHeldMs = 60000;
constexpr unsigned kChargingHeldPercent = 20;
struct ChargingShown {
  bool on = false;
  uint64_t takenMs = 0;   // the battery last took current
  bool step(bool allowed, bool taking, bool plugged, unsigned percent, uint64_t now) {
    if (allowed && taking) takenMs = now;
    return on = allowed && (taking || (on && plugged && percent > kChargingHeldPercent && now - takenMs < kChargingHeldMs));
  }
};

// After AC debounce, use the same held UCSI snapshot for rating, menu and selection.
// A buck limit is not a measurement. MCA reports micro-units. During a PPS pump
// session the SC8541 ADC and the buck report separate shares of the input.
struct ChargeView {
  int path;
  uint32_t raisedMa;
  bool pump;
  int32_t pumpMv = 0, pumpMa = 0, buckMa = 0;
  uint32_t apdoMv = 0, apdoMa = 0;
};

inline void mapChargeTelemetry(BatteryValues &v, const PianoChargeContract &c, const PianoMca &m, const ChargeView &view)
{
  if (!v.external) return;
  const bool held = piano_contract_held(&c, v.sampleMs);
  const bool pd = held || (piano_contract_status_held(&c, v.sampleMs) && c.connected && c.sink && c.pd);
  const int type = piano_mca_has(&m, McaType) ? m.value[McaType] : PIANO_CHG_T_UNKNOWN;
  auto &p = v.power;
  p.adapterKind = classifyAdapter(view.path, type, pd, held && c.protocol == PIANO_CONTRACT_PPS, view.pump);
  v.adapter = true;
  v.adapterPd = v.adapterContractKnown = held;
  if (held) {
    v.adapterMv = c.mv;
    v.adapterMa = c.ma;
    p.hvcCount = decodeUsbHvcMenu(c.source_pdo, c.pdos, p.hvcMenu, c.object, &p.hvcIndex);
  }
  const bool adc = view.pump && view.pumpMv > 0 && view.pumpMa > 0;
  const int32_t mv = adc ? view.pumpMv : piano_mca_has(&m, McaBusVoltage) ? m.value[McaBusVoltage] / 1000 : 0;
  const int32_t ma = adc ? view.pumpMa + (view.buckMa > 0 ? view.buckMa : 0) :
                     piano_mca_has(&m, McaBusCurrent) ? m.value[McaBusCurrent] / 1000 : 0;
  p.measureInput(mv, ma);
  // Once the pump delivers, report its actual input and the active APDO's rating.
  // A raised buck without a mapped RDO (e.g. QC) has an applied row and a bus reading.
  uint64_t ratedUw = 0;
  if (adc) {
    v.adapterMv = p.systemVoltageInMv;
    v.adapterMa = p.systemCurrentInMa;
    ratedUw = uint64_t(view.apdoMv) * view.apdoMa;
  } else if (!held && view.raisedMa && mv > 0) {
    v.adapterMv = unsigned(mv);
    v.adapterMa = view.raisedMa;
  } else if (!held) {
    // MCA can prove online while the Type-C observer has no Rp. Use its input
    // limit only for adapter details. The plain USB defaults follow PowerSourceMap.h.
    if (!v.adapterMv) v.adapterMv = mv >= 3500 ? unsigned(mv) : 5000;
    if (!v.adapterMa) v.adapterMa = piano_mca_has(&m, McaIcl) && m.value[McaIcl] > 0 ? unsigned(m.value[McaIcl]) : 500;
  }
  if (!ratedUw) ratedUw = uint64_t(v.adapterMv) * v.adapterMa;
  v.adapterWatts = unsigned((ratedUw + 500000) / 1000000);
}

// Apply after the publisher settles AC and charging state, including a charge hold. Both gauges describe the same
// parallel battery, so use the first pack to empty and the last to fill. Keep unknown values until both gauges answer.
inline void mapGaugeBatteryFields(BatteryValues &v, const GaugeReading (&packs)[2])
{
  v.gaugeFields = true;
  v.cycles = kCycleCountUnknown;
  v.designMah = 0;
  v.gaugeStatusValid = v.gaugeFullyDischarged = v.lowCapacity = false;
  v.timeToEmpty = v.timeToFull = v.timeRemaining = kTimeUnknown;
  const GaugeReading &a = packs[0], &b = packs[1];
  if (!a.ok || !b.ok) return;

  if (unsigned(a.cycles) < kCycleCountUnknown && unsigned(b.cycles) < kCycleCountUnknown)
    v.cycles = unsigned(a.cycles > b.cycles ? a.cycles : b.cycles);
  if (a.designMah > 0 && b.designMah > 0 && a.fullMah > 0 && b.fullMah > 0 && a.fullMah != 0xffff && b.fullMah != 0xffff) {
    v.designMah = unsigned(a.designMah + b.designMah);
    // A capacity observation for the registry. powerd applies its own service condition policy.
    v.lowCapacity = v.fullMah * 100 < v.designMah * 80;
  }
  v.gaugeStatusValid = a.status != 0xffff && b.status != 0xffff;
  v.gaugeFullyDischarged = v.gaugeStatusValid && ((a.status | b.status) & kGaugeFd);

  if (!v.charging && (!v.external || v.instantMa < 0) && a.timeToEmpty != kTimeUnknown && b.timeToEmpty != kTimeUnknown)
    v.timeToEmpty = a.timeToEmpty < b.timeToEmpty ? a.timeToEmpty : b.timeToEmpty;
  if (v.external && v.charging && !v.full && a.timeToFull != kTimeUnknown && b.timeToFull != kTimeUnknown)
    v.timeToFull = a.timeToFull > b.timeToFull ? a.timeToFull : b.timeToFull;
  v.timeRemaining = v.external ? v.timeToFull : v.timeToEmpty;
}

}  // namespace pianopower
#endif
