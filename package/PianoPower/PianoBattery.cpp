// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adapted from UniXNU-xiaomipad8pro Sm8750Battery.cpp, commit 3365412e.
// Copyright (c) 2026 Leo Zhang. The OPLUS fields report the complete pack.
// Copyright (c) 2026 yzddmr6 and contributors
// Origin: drivers/soc/power/PowerSource.cpp (NOTICE-full-critical-1227.md).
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
#include <kern/clock.h>
#include <IOKit/IOLib.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <IOKit/pwr_mgt/IOPMPrivate.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/c++/OSBoolean.h>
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

class AppleSmartBattery : public IOPMPowerSource {
  OSDeclareDefaultStructors(AppleSmartBattery)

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

  void number(const char *key, int64_t value)
  {
    const OSSymbol *symbol = OSSymbol::withCString(key);
    OSNumber *n = OSNumber::withNumber((unsigned long long)value, 32);
    if (symbol && n) setPSProperty(symbol, n);
    OSSafeReleaseNULL(n);
    OSSafeReleaseNULL(symbol);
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

 public:
  void apply(const BatteryValues &v, const ReserveView &level)
  {
    flag("TelemetryValid", true);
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
    if (v.pathName[0]) text("PianoChargePathName", v.pathName);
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
    text("DeviceName", "bq27z561 x2");
    text("Manufacturer", "Texas Instruments");
    OSDictionary *adapter = OSDictionary::withCapacity(6);
    if (adapter) {
      if (v.adapter) {
        OSNumber *family = OSNumber::withNumber(v.adapterFamily, 32), *w = OSNumber::withNumber(v.adapterWatts, 32),
                 *mv = OSNumber::withNumber(v.adapterMv, 32), *ma = OSNumber::withNumber(v.adapterMa, 32),
                 *id = OSNumber::withNumber((unsigned long long)0, 32);
        if (family) {adapter->setObject(kIOPMPSAdapterDetailsFamilyKey, family); family->release();}
        if (w) {adapter->setObject(kIOPMPSAdapterDetailsWattsKey, w); w->release();}
        if (mv) {adapter->setObject(kIOPMPSAdapterDetailsVoltage, mv); mv->release();}
        if (ma) {adapter->setObject(kIOPMPSAdapterDetailsAmperageKey, ma); ma->release();}
        if (id) {adapter->setObject(kIOPMPSAdapterDetailsIDKey, id); id->release();}
        adapter->setObject("IsWireless", kOSBooleanFalse);   // the key a Mac's dict carries; no constant in this xnu's IOPM.h
      }
      const OSSymbol *key = OSSymbol::withCString(kIOPMPSAdapterDetailsKey);
      if (key) setPSProperty(key, adapter);
      OSSafeReleaseNULL(key);
      const OSSymbol *rawKey = OSSymbol::withCString("AppleRawAdapterDetails");
      if (rawKey) setPSProperty(rawKey, adapter);
      OSSafeReleaseNULL(rawKey);
      adapter->release();
    }
    applyCharger(chargerData(v));
  }

  void batteryData(OSDictionary *data)
  {
    const OSSymbol *key = OSSymbol::withCString("BatteryData");
    if (key) {setPSProperty(key, data); OSSafeReleaseNULL(key);}
  }

  // Raw samples may arrive in bursts. A change that powerd acts on is
  // announced immediately, even on the same uptime tick (issue #618).
  void announce(const BatteryValues &v, const ReserveView &r, uint64_t now)
  {
    const bool edge = r.external != reported.external || r.warn != reported.warn ||
                      r.critical != reported.critical || v.charging != updatedCharging ||
                      v.percent != updatedPercent;
    if (!stale && !edge && now - updated < 1000) return;
    updated = now;
    updatedPercent = v.percent;
    updatedCharging = v.charging;
    reported = r;
    stale = false;
    updateStatus();
  }

  void invalidate()
  {
    if (stale) return;
    stale = true;
    flag("TelemetryValid", false);
    applyCharger({});
    clear(kIOPMPSAdapterDetailsKey);
    clear("AppleRawAdapterDetails");
    updateStatus();
  }

 private:
  void applyCharger(const ChargerDataPub &cd)
  {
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

  ReserveView reported = {true, false, false, kTimeUnknown};
  uint64_t updated = 0;
  unsigned updatedPercent = 0;
  bool updatedCharging = false, stale = true;
};

OSDefineMetaClassAndStructors(AppleSmartBattery, IOPMPowerSource)

// powerd 27.3 matches this class and ID=0; a BatteryData property on the power
// source alone cannot satisfy that lookup. This is the same logical A+B pack.
class AppleSmartBatteryPack : public IOService {
  OSDeclareDefaultStructors(AppleSmartBatteryPack)
};
OSDefineMetaClassAndStructors(AppleSmartBatteryPack, IOService)

namespace {
// Both publishers run on the PianoPower worker. The watch must still
// see its supply if allocation or attachment of the service fails.
Reserve gReserve;
ReserveView gLevel = {true, false, false, kTimeUnknown};
AppleSmartBattery *gBattery;
AppleSmartBatteryPack *gHealthPack;

bool healthNumber(OSDictionary *dict, const char *key, uint64_t value, unsigned bits)
{
  OSNumber *n = OSNumber::withNumber(value, bits);
  const bool ok = n && dict->setObject(key, n);
  OSSafeReleaseNULL(n);
  return ok;
}

void updateHealthPack(AppleSmartBattery *battery, const BatteryValues &v)
{
  OSDictionary *props = batteryHealthProperties<OSDictionary, OSString>(v, healthNumber);
  if (!props) return; // keep the last complete sample across a transient invalid health report
  // Give the source and its logical pack the same complete reserve sample.
  OSDictionary *data = OSDynamicCast(OSDictionary, props->getObject("BatteryData"));
  if (!data || !healthNumber(data, "StateOfCharge", v.percent, 32) ||
      !healthNumber(data, "AvgTimeToEmpty", v.timeToEmpty, 32) ||
      !healthNumber(data, "InstantAmperage", uint64_t(int64_t(v.instantMa)), 64)) {
    props->release();
    return;
  }
  battery->batteryData(data);
  AppleSmartBatteryPack *pack = gHealthPack;
  if (!pack) {
    pack = OSTypeAlloc(AppleSmartBatteryPack);
    if (!pack || !pack->init() || !pack->attach(battery)) {
      IOLog("PianoPower: battery: FAILED to create the health pack\n");
      OSSafeReleaseNULL(pack);
      props->release();
      return;
    }
  }
  bool ok = true;
  if (!gHealthPack) {
    ok = pack->setProperty("ID", props->getObject("ID")) &&
         pack->setProperty("FeatureFlags", props->getObject("FeatureFlags"));
  }
  ok = ok && pack->setProperty("BatteryData", data);
  props->release();
  if (!ok) {
    IOLog("PianoPower: battery: FAILED to publish the health pack properties\n");
    if (!gHealthPack) { pack->detach(battery); pack->release(); }
    return;
  }
  if (!gHealthPack) {
    pack->registerService(); // ready before the source is registered or its update notification is sent
    gHealthPack = pack;
    IOLog("PianoPower: battery: ps-health: AppleSmartBatteryPack ID=0 published (nominal metric)\n");
  }
}
}

const ReserveView &pianopower::batteryReserve()
{
  return gLevel;
}

bool pianoBatteryUpdate(IOService *owner, const BatteryValues &v)
{
  if (!v.known) {
    gReserve.draining = false; // a gap is not evidence of uninterrupted drain
    if (gBattery) gBattery->invalidate();
    return gBattery != nullptr;
  }
  uint64_t ns;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  const uint64_t now = ns / 1000000;
  gLevel = reserve(gReserve, v, now);
  if (!gBattery) {
    if (!owner) return false;
    AppleSmartBattery *b = OSTypeAlloc(AppleSmartBattery);
    if (!b || !b->init()) {
      IOLog("PianoPower: battery: FAILED to create the power source\n");
      OSSafeReleaseNULL(b);
      return false;
    }
    // The values are in the registry before anyone can find the service.
    if (!b->attach(owner)) {
      IOLog("PianoPower: battery: FAILED to attach the power source\n");
      b->release();
      return false;
    }
    gOwner = owner;
    b->apply(v, gLevel);
    updateHealthPack(b, v);
    b->announce(v, gLevel, now);
    b->registerService();
    gBattery = b;   // the attachment keeps it; this reference is the driver's
    syncRootAc(v.rootAcSync, gLevel.external);
    IOLog("PianoPower: battery: AppleSmartBattery (IOPMPowerSource) published: %u %%, %s%s\n", v.percent,
          gLevel.external ? (v.charging ? "on power, charging" : v.full ? "on power, full" : "on power, not charging") : "on battery",
          v.clamped ? " (shown at the floor)" : "");
    return true;
  }
  updateHealthPack(gBattery, v);
  gBattery->apply(v, gLevel);
  gBattery->announce(v, gLevel, now);
  syncRootAc(v.rootAcSync, gLevel.external);
  return true;
}
