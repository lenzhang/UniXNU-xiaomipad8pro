// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adapted from UniXNU-xiaomipad8pro Sm8750Battery.cpp, commit 3365412e.
// Copyright (c) 2026 Leo Zhang. The OPLUS fields report the complete pack.
// Copyright (c) 2026 yzddmr6 and contributors
// Origin: drivers/soc/power/PowerSource.cpp (NOTICE-full-critical-1227.md, NOTICE.full-stats-1227.md).
// The battery for macOS (piano-power-ps=1): an IOPMPowerSource whose values come from the two fuel gauges and the Type-C state that
// PianoPower reads at level 1 (BatteryMap.h). No DSP is needed and nothing is written to any hardware here.
//
// How the system finds it (xnu source, iokit/Kernel): IOPMrootDomain looks up services matching "IOPMPowerSource", and powerd
// (which feeds the menu bar's battery item) watches for that class too; updateStatus() copies the values into the registry and sends
// kIOPMMessageBatteryStatusHasChanged to its clients. The class is named AppleSmartBattery, the name a Mac's battery service has, so
// anything that looks the battery up by that class name or registry name finds this one; the vma2 kernel collection has no class of
// that name (it boots virtual machines, which have no battery), so there is no clash.
//
// Reserve uses the source after AC debounce. Keep the physical attachment
// in AppleRawExternalConnected and mirror the effective supply to XNU.
#include <IOKit/IOLib.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <IOKit/pwr_mgt/IOPMPrivate.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include "PianoBattery.h"
#include "BatteryReserve.h"
#include "AcDebounce.h"
#include "BatteryHealthData.h"
#include "ChargerData.h"

using namespace pianopower;

static_assert(PIANO_IOPM_SET_VALUE == kIOPMSetValue && PIANO_IOPM_SET_AC_ADAPTOR_CONNECTED == kIOPMSetACAdaptorConnected,
              "AcDebounce.h's IOPMrootDomain::receivePowerNotification bits");

namespace {
IOService *gOwner;   // PianoPower (PianoBattery.h): the native ShipChargeLimitData write is forwarded to its transaction
PianoAcRootSync gRootAc;   // what IOPMrootDomain was last told about the AC adaptor (AcDebounce.h)

// piano-power-ps-acsync: tell the root domain the published external power once at the first publication (its acAdaptorConnected
// starts true: a tablet booted on battery would stay "on AC" to the kernel's CPU PM, BSD power source and clamshell rules) and on
// every change of it afterwards; nothing while it already knows. No root domain yet: the next publication tries again.
void syncRootAc(bool enabled, bool external)
{
  uint32_t msg = 0;
  if (!enabled || !piano_ac_root_sync_due(&gRootAc, external, &msg)) return;
  IOPMrootDomain *root = IOService::getPMRootDomain();
  if (!root) return;
  const bool first = !gRootAc.sent;
  root->receivePowerNotification(msg);
  piano_ac_root_sync_done(&gRootAc, external);
  IOLog("PianoPower: battery: root domain AC adaptor %s (%s, receivePowerNotification %#x)\n",
        external ? "connected" : "disconnected", first ? "first publication" : "edge", msg);
}
}  // namespace

// macOS 27.3's powerd reads the battery per pack and per bank: the pack's BatteryData, then each AppleSmartBatteryBank child's
// (_readPackAndBankBatteryData, every 250 ms while a bank is missing). This pack is one bank.
class AppleSmartBatteryPack : public IOService {
    OSDeclareDefaultStructors(AppleSmartBatteryPack)
};
OSDefineMetaClassAndStructors(AppleSmartBatteryPack, IOService)
class AppleSmartBatteryBank : public IOService {
    OSDeclareDefaultStructors(AppleSmartBatteryBank)
};
OSDefineMetaClassAndStructors(AppleSmartBatteryBank, IOService)

class AppleSmartBattery : public IOPMPowerSource {
  OSDeclareDefaultStructors(AppleSmartBattery)

  AppleSmartBatteryPack *pack = nullptr;
  AppleSmartBatteryBank *bank = nullptr;
  PackCycles cycles;
  uint64_t updated = 0;
  unsigned percent = 0;
  bool valid = false, attached = false, charging = false, full = false, held = false;
  ReserveView reported = {true, false, false, kTimeUnknown};

  // The native 27.3 write surface (20261201-smc-battery): powerd's IORegistryEntrySetCFProperties carries exactly one number,
  // ShipChargeLimitData (0 limit off, non-zero on at 80/75, 50..99 at that stop, ChargePolicy.h piano_charge_config_ship). It
  // lands in PianoPower's validated, revision-checked transaction - the same one its own node's 6-key form and the AppleSMC
  // stand-in's forwarded 'BSCL' write use. Anything else stays unsupported, as Apple's own handler reports unknown properties.
  IOReturn setProperties(OSObject *properties) override
  {
    OSDictionary *d = OSDynamicCast(OSDictionary, properties);
    if (!d || d->getCount() != 1 || !OSDynamicCast(OSNumber, d->getObject("ShipChargeLimitData"))) return kIOReturnUnsupported;
    IOService *owner = gOwner;
    return owner ? owner->setProperties(properties) : kIOReturnUnsupported;
  }

  void property(const char *name, OSObject *value) {
      const OSSymbol *key = OSSymbol::withCString(name);
      if (key && value) setPSProperty(key, value);
      OSSafeReleaseNULL(key);
  }
  void number(const char *name, int64_t value) {
      OSNumber *n = OSNumber::withNumber((uint64_t)value, 32);
      property(name, n);
      OSSafeReleaseNULL(n);
  }
  static void adapterNumber(OSDictionary *dict, const char *name, uint32_t value) {
      OSNumber *n = OSNumber::withNumber(value, 32);
      if (n) { dict->setObject(name, n); n->release(); }
  }
  static void telemetryNumber(OSDictionary *dict, const char *name, int64_t value) {
      OSNumber *n = OSNumber::withNumber((uint64_t)value, 64);
      if (n) { dict->setObject(name, n); n->release(); }
  }
  void flag(const char *key, bool value)
  {
    const OSSymbol *symbol = OSSymbol::withCString(key);
    if (symbol) setPSProperty(symbol, value ? kOSBooleanTrue : kOSBooleanFalse);
    OSSafeReleaseNULL(symbol);
  }
  void text(const char *key, const char *value)
  {
    const OSSymbol *symbol = OSSymbol::withCString(key);
    OSString *s = OSString::withCString(value);
    if (symbol && s) setPSProperty(symbol, s);
    OSSafeReleaseNULL(s);
    OSSafeReleaseNULL(symbol);
  }
  void clear(const char *key)
  {
    if (!properties->getObject(key)) return;
    properties->removeObject(key);
    removeProperty(key);
    settingsChangedSinceUpdate = true;
  }

  static uint32_t familyCode(AdapterKind k) {
      switch (k) {
      case AdapterKind::UsbHost: return kIOPSFamilyCodeUSBHost;
      case AdapterKind::UsbCdp: return kIOPSFamilyCodeUSBChargingPortDownstream;
      case AdapterKind::Dedicated:
      case AdapterKind::QuickCharge: return kIOPSFamilyCodeUSBChargingPortDedicated;
      case AdapterKind::UsbPd:
      case AdapterKind::UsbPdPps: return kIOPSFamilyCodeUSBCPD;
      case AdapterKind::TypeC: return kIOPSFamilyCodeUSBCTypeC;
      case AdapterKind::None: default: return kIOPSFamilyCodeDisconnected;
      }
  }
  void adapter(const BatteryValues &v) {
      const auto &p = v.power;
      OSDictionary *details = OSDictionary::withCapacity(10);
      if (!details) return;
      if (v.adapter) {
          adapterNumber(details, kIOPMPSAdapterDetailsFamilyKey, familyCode(p.adapterKind));
          adapterNumber(details, kIOPMPSAdapterDetailsVoltage, v.adapterMv);
          adapterNumber(details, kIOPMPSAdapterDetailsAmperageKey, v.adapterMa);
          adapterNumber(details, kIOPMPSAdapterDetailsWattsKey, v.adapterWatts);
          adapterNumber(details, kIOPMPSAdapterDetailsPMUConfigurationKey, v.adapterMa);
          adapterNumber(details, kIOPMPSAdapterDetailsIDKey, 0);
          details->setObject("IsWireless", kOSBooleanFalse);
          if (const char *description = adapterDescription(p.adapterKind)) {
              if (OSString *desc = OSString::withCString(description)) {
                  details->setObject(kIOPMPSAdapterDetailsDescriptionKey, desc);
                  desc->release();
              }
          }
          if (p.hvcCount) {
              if (OSArray *menu = OSArray::withCapacity(p.hvcCount)) {
                  for (unsigned i = 0; i < p.hvcCount; ++i) {
                      if (OSDictionary *entry = OSDictionary::withCapacity(3)) {
                          adapterNumber(entry, "Index", i);
                          adapterNumber(entry, "MaxCurrent", p.hvcMenu[i].maxMa);
                          adapterNumber(entry, "MaxVoltage", p.hvcMenu[i].maxMv);
                          menu->setObject(entry);
                          entry->release();
                      }
                  }
                  details->setObject("UsbHvcMenu", menu);
                  adapterNumber(details, "UsbHvcHvcIndex", p.hvcIndex);
                  menu->release();
              }
          }
      }
      property("AdapterContractKnown", v.adapterContractKnown ? kOSBooleanTrue : kOSBooleanFalse);
      property(kIOPMPSAdapterDetailsKey, details);
      if (OSArray *raw = OSArray::withCapacity(1)) {
          if (v.adapter) raw->setObject(details);
          property("AppleRawAdapterDetails", raw);
          raw->release();
      }
      details->release();
  }
  void powerTelemetry(const BatteryValues &v) {
      const auto &p = v.power;
      OSDictionary *telemetry = OSDictionary::withCapacity(5);
      if (!telemetry) return;
      if (v.known) {
          telemetryNumber(telemetry, "SystemVoltageIn", (int64_t)p.systemVoltageInMv);
          telemetryNumber(telemetry, "SystemCurrentIn", (int64_t)p.systemCurrentInMa);
          telemetryNumber(telemetry, "SystemPowerIn", (int64_t)p.systemPowerInMw);
          telemetryNumber(telemetry, "BatteryPower", p.batteryPowerMw);
          telemetryNumber(telemetry, "SystemLoad", (int64_t)p.systemLoadMw);
      }
      property("PowerTelemetryData", telemetry);
      telemetry->release();
  }

  static bool healthNumber(OSDictionary *dict, const char *key, uint64_t value, unsigned bits)
  {
    OSNumber *n = OSNumber::withNumber(value, bits);
    const bool ok = n && dict->setObject(key, n);
    OSSafeReleaseNULL(n);
    return ok;
  }

  void health(const BatteryValues &v)
  {
    OSDictionary *props = batteryHealthProperties<OSDictionary, OSString>(v, healthNumber);
    if (!props) return; // retain the last complete sample through an incomplete gauge read
    OSObject *data = props->getObject("BatteryData");
    property("BatteryData", data);
    if (pack) {
      pack->setProperty("BatteryData", data);
      bank->setProperty("BatteryData", data);
    } else {
      AppleSmartBatteryPack *candidate = OSTypeAlloc(AppleSmartBatteryPack);
      AppleSmartBatteryBank *child = OSTypeAlloc(AppleSmartBatteryBank);
      if (candidate && candidate->init() && child && child->init() &&
          candidate->setProperty("ID", props->getObject("ID")) &&
          candidate->setProperty("FeatureFlags", props->getObject("FeatureFlags")) &&
          candidate->setProperty("BankCount", uint64_t(1), 32) &&
          candidate->setProperty("BatteryData", data) &&
          child->setProperty("ID", uint64_t(0), 32) && child->setProperty("BatteryData", data) &&
          child->attach(candidate)) {
        if (candidate->attach(this)) {
          pack = candidate;
          bank = child;
          pack->registerService(kIOServiceSynchronous);
          bank->registerService(kIOServiceSynchronous);
        } else {
          child->detach(candidate);
        }
      }
      if (!pack) {
        OSSafeReleaseNULL(child);
        OSSafeReleaseNULL(candidate);
        IOLog("PianoPower: battery: FAILED to create pack and bank\n");
      }
    }
    props->release();
  }

 public:
  void free() override
  {
    OSSafeReleaseNULL(bank);
    OSSafeReleaseNULL(pack);
    IOPMPowerSource::free();
  }

  void stale()
  {
    if (!valid) return;
    valid = false;
    flag("TelemetryValid", false);
    flag("PianoAdapterContractKnown", false);
    clear("PianoNetPowerMW");
    clear("PianoChargePathName");
    clear("PianoAdapterSource");
    BatteryValues empty;
    adapter(empty);
    powerTelemetry(empty);
    charger(empty);
    updateStatus();
  }

  void apply(BatteryValues v, const ReserveView &level)
  {
    // #618: the weak-port burst can exceed 40 reports/s. Coalesce before
    // allocating the registry dictionaries. A change that powerd acts on is
    // published and announced immediately, even on the same uptime tick.
    if (v.gaugeFields && cycles.update(v.cycles < kCycleCountUnknown, v.cycles)) v.cycles = cycles.count;
    const bool edge = level.external != reported.external || level.warn != reported.warn ||
                      level.critical != reported.critical || v.external != attached || v.charging != charging ||
                      v.percent != percent || v.full != full || v.healthHold != held || (!pack && healthPackReady(v));
    if (valid && !edge && v.sampleMs - updated < 1000) return;
    updated = v.sampleMs;
    reported = level;
    attached = v.external;
    charging = v.charging;
    percent = v.percent;
    full = v.full;
    held = v.healthHold;
    valid = true;
    flag("TelemetryValid", true);
    health(v);
    flag("PianoChargeLimitEnabled", v.healthEnabled);
    flag("PianoChargeHold", v.healthHold);
    flag("PianoChargePending", v.healthPending);
    flag("PianoChargeApplied", v.healthApplied);
    number("PianoChargeStop", v.healthStop); number("PianoChargeResume", v.healthResume);
    number("PianoChargeReason", v.healthReason); number("PianoChargeRevision", v.healthRevision);
    {   // the native 27.3 read-back dictionary (20261201-smc-battery §3.4), the state-dependent half from BatteryMap.h
        // (ShipChargeLimitSupported / ComplianceStatePending are constants); mirrors the SMC 'BSEC'/'BSCL'/'BSEI' view.
      const ShipLimitPub ship = shipLimitPub(v);
      OSDictionary *dict = OSDictionary::withCapacity(6);
      OSNumber *status = OSNumber::withNumber(ship.status, 32), *soc = OSNumber::withNumber(ship.uiSoc, 32);
      if (dict && status && soc) {
        dict->setObject("ShipChargeLimitSupported", kOSBooleanTrue);
        dict->setObject("ShipChargeLimitEnabled", ship.enabled ? kOSBooleanTrue : kOSBooleanFalse);
        dict->setObject("ShipChargeLimitCompliant", ship.compliant ? kOSBooleanTrue : kOSBooleanFalse);
        dict->setObject("ShipChargeLimitComplianceStatePending", kOSBooleanFalse);
        dict->setObject("ShipChargeLimitStatus", status);
        dict->setObject("ShipChargeLimitUiSoc", soc);
        const OSSymbol *key = OSSymbol::withCString("ShipChargeLimitData");
        if (key) {setPSProperty(key, dict); OSSafeReleaseNULL(key);}
      }
      OSSafeReleaseNULL(soc);
      OSSafeReleaseNULL(status);
      OSSafeReleaseNULL(dict);
    }
    flag("PianoAdapterContractKnown", v.adapterContractKnown);
    text("PianoAdapterSource", v.adapterContractKnown ? "UCSI RDO" : "Rp/unknown");
    if (v.netValid) number("PianoNetPowerMW", v.netMw);   // charge-parity: the top bar's net battery power
    else clear("PianoNetPowerMW");
    if (v.pathName[0]) text("PianoChargePathName", v.pathName);
    else clear("PianoChargePathName");
    setBatteryInstalled(v.installed);
    setExternalConnected(level.external);
    setExternalChargeCapable(v.chargeCapable);
    setIsCharging(v.charging);
    setAtWarnLevel(level.warn);
    setAtCriticalLevel(level.critical);
    setCurrentCapacity(v.percent);
    setMaxCapacity(v.maxCapacity);
    setVoltage(v.voltageMv);
    setAmperage(v.amperageMa);
    if (!v.gaugeFields || v.cycles != kCycleCountUnknown) setCycleCount(v.cycles);
    else clear(kIOPMPSCycleCountKey);
    setTimeRemaining(v.gaugeFields && level.remaining == kTimeUnknown ? -1 : int(level.remaining));
    flag("FullyCharged", v.full);
    number("InstantAmperage", v.instantMa);
    number("AppleRawCurrentCapacity", v.rawMah);
    number("AppleRawMaxCapacity", v.fullMah);
    if (!v.gaugeFields || v.designMah) {
      number(kIOPMPSDesignCapacityKey, v.designMah);
      number("NominalChargeCapacity", v.fullMah);
    } else {
      clear(kIOPMPSDesignCapacityKey);
      clear("NominalChargeCapacity");
    }
    if (v.gaugeFields) {
      // Legacy source identity. The 27.3 pack path also needs Serial inside BatteryData (ps-health below).
      text(kIOPMPSSerialKey, kLogicalBatterySerial);
      if (v.designMah) number(kIOPMPSBatteryHealthKey, v.lowCapacity ? kIOPMFairValue : kIOPMGoodValue);
      else clear(kIOPMPSBatteryHealthKey);
      if (v.gaugeStatusValid) flag("PianoGaugeFullyDischarged", v.gaugeFullyDischarged);
      else clear("PianoGaugeFullyDischarged");
    }
    number("AvgTimeToEmpty", v.timeToEmpty);
    number("AvgTimeToFull", v.timeToFull);
    // What a Mac's AppleSmartBattery publishes next to these (this Mac's own node is the reference): the update stamp, the
    // built-in mark and the raw duplicates. powerd tracks the battery through these keys (2026-11-15 CHGUI: it showed 12 % all
    // boot while the registry tracked 95 -> 90 %, so the shape it expects matters as much as the values).
    if (v.updateSec) number("UpdateTime", v.updateSec);
    flag("built-in", true);
    flag("AppleRawExternalConnected", v.external);
    if (v.temperatureValid) number("Temperature", v.temperatureCenti);
    else clear("Temperature");
    text("DeviceName", "bq27z561 x2");
    text("Manufacturer", "Texas Instruments");
    adapter(v);
    powerTelemetry(v);
    charger(v);
    updateStatus();
  }

 private:
  void charger(const BatteryValues &v)
  {
    {   // ChargerData (ChargerData.h): whether it charges and, with a source connected, why not or why slowly
      const ChargerDataPub cd = chargerData(v);
      OSDictionary *charger = OSDictionary::withCapacity(3);
      OSNumber *notCharging = OSNumber::withNumber(cd.notChargingReason, 64),
               *slowCharging = OSNumber::withNumber(cd.slowChargingReason, 32);
      if (charger && notCharging && slowCharging) {
        charger->setObject("IsCharging", cd.isCharging ? kOSBooleanTrue : kOSBooleanFalse);
        charger->setObject("NotChargingReason", notCharging);
        charger->setObject("SlowChargingReason", slowCharging);
        const OSSymbol *key = OSSymbol::withCString("ChargerData");
        if (key) {setPSProperty(key, charger); OSSafeReleaseNULL(key);}
      }
      OSSafeReleaseNULL(slowCharging);
      OSSafeReleaseNULL(notCharging);
      OSSafeReleaseNULL(charger);
    }
  }
};

OSDefineMetaClassAndStructors(AppleSmartBattery, IOPMPowerSource)

namespace {
// Both publishers run on the PianoPower worker. The watch must still
// see its supply if allocation or attachment of the service fails.
Reserve gReserve;
ReserveView gLevel = {true, false, false, kTimeUnknown};
AppleSmartBattery *gBattery;
}

const ReserveView &pianopower::batteryReserve()
{
  return gLevel;
}

void pianoBatteryInvalidate()
{
  if (gBattery) gBattery->stale();
}

bool pianoBatteryUpdate(IOService *owner, const BatteryValues &v)
{
  if (!v.known || !v.installed) {
    gReserve.draining = false; // a gap is not evidence of uninterrupted drain
    pianoBatteryInvalidate();
    return gBattery != nullptr;
  }
  gLevel = reserve(gReserve, v, v.sampleMs);
  if (!gBattery) {
    if (!owner) return false;
    AppleSmartBattery *b = OSTypeAlloc(AppleSmartBattery);
    if (!b || !b->init() || !b->attach(owner)) {
      IOLog("PianoPower: battery: FAILED to create the power source\n");
      OSSafeReleaseNULL(b);
      return false;
    }
    gOwner = owner;
    // The values are in the registry before anyone can find the service.
    b->apply(v, gLevel);
    b->registerService();
    gBattery = b;   // the attachment keeps it; this reference is the driver's
    IOLog("PianoPower: battery: AppleSmartBattery (IOPMPowerSource) published: %u %%, %s%s\n", v.percent,
          gLevel.external ? (v.charging ? "on power, charging" : v.full ? "on power, full" : "on power, not charging") : "on battery",
          v.clamped ? " (shown at the floor)" : "");
  } else {
    gBattery->apply(v, gLevel);
  }
  syncRootAc(v.rootAcSync, gLevel.external);
  return true;
}
