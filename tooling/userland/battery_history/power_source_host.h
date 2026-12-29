// SPDX-License-Identifier: GPL-2.0-or-later
// Extend the smc_client_fixture objects for PianoBattery.cpp. Only the
// first match and later updateStatus notifications reach our subscriber.
#pragma once
#include "AcDebounce.h"
#include "BatteryHealthData.h"
#include "BatteryReserve.h"
#include "ChargerData.h"

namespace battery_host {
#define OSTypeAlloc(type) new type
constexpr unsigned kIOPMSetValue = PIANO_IOPM_SET_VALUE;
constexpr unsigned kIOPMSetACAdaptorConnected = PIANO_IOPM_SET_AC_ADAPTOR_CONNECTED;
constexpr unsigned kIOPMFairValue = 0, kIOPMGoodValue = 1;
constexpr auto kIOPMPSCycleCountKey = "CycleCount", kIOPMPSDesignCapacityKey = "DesignCapacity",
               kIOPMPSSerialKey = "Serial", kIOPMPSBatteryHealthKey = "BatteryHealth",
               kIOPMPSAmperageKey = "Amperage", kIOPMPSVoltageKey = "Voltage", kBatteryHidKey = "BatteryHID",
               kIOPMPSAdapterDetailsKey = "Adapter", kIOPMPSAdapterDetailsFamilyKey = "Family",
               kIOPMPSAdapterDetailsWattsKey = "Watts", kIOPMPSAdapterDetailsVoltage = "Voltage",
               kIOPMPSAdapterDetailsAmperageKey = "Amperage", kIOPMPSAdapterDetailsIDKey = "ID",
               kIOPMPSAdapterDetailsPMUConfigurationKey = "PMUConfiguration",
               kIOPMPSAdapterDetailsDescriptionKey = "Description";
enum { kIOPSFamilyCodeDisconnected, kIOPSFamilyCodeUSBHost, kIOPSFamilyCodeUSBChargingPortDedicated,
       kIOPSFamilyCodeUSBChargingPortDownstream, kIOPSFamilyCodeUSBCTypeC, kIOPSFamilyCodeUSBCPD, kIOServiceSynchronous };
static OSBoolean *const kOSBooleanFalse = new OSBoolean;
struct OSString : OSObject {
    static OSString *withCString(const char *) { return new OSString; }
};
struct OSSymbol {
    const char *name;
    static OSSymbol *withCString(const char *s) { return new OSSymbol{s}; }
    void release() const { delete this; }
};
struct OSDictionary : ::OSDictionary {
    static OSDictionary *withCapacity(unsigned) { return new OSDictionary; }
    size_t getCount() const { return table.size(); }
    OSObject *getObject(const char *name) { return table.count(name) ? table.at(name) : nullptr; }
    void removeObject(const char *name) { table.erase(name); }
};
struct OSArray : OSObject {
    static OSArray *withCapacity(unsigned) { return new OSArray; }
    void setObject(OSObject *v) { v->retain(); }
};
struct IOPMrootDomain {
    void receivePowerNotification(unsigned) {}
};
struct IOService : ::IOService {
    static IOPMrootDomain *getPMRootDomain() { return nullptr; }
    bool init() { return true; }
    bool attach(IOService *) { return true; }
    void detach(IOService *) {}
    using ::IOService::setProperty;
    bool setProperty(const char *name, OSObject *v) { return properties.setObject(name, v); }
    void removeProperty(const char *name) { properties.table.erase(name); }
    void registerService(unsigned = 0) {}
    virtual void free() {}
};
struct IOPMPowerSource : IOService {
    OSDictionary storage, *properties = &storage;
    bool settingsChangedSinceUpdate = false, published = false;
    unsigned capacity = 0, recorded = 0;
    void setCurrentCapacity(unsigned value) { capacity = value; }
    void setPSProperty(const OSSymbol *key, OSObject *value) { storage.setObject(key->name, value); }
    void removeProperty(const char *) {}
    void setBatteryInstalled(bool) {}
    void setExternalConnected(bool) {}
    void setExternalChargeCapable(bool) {}
    void setIsCharging(bool) {}
    void setAtWarnLevel(bool) {}
    void setAtCriticalLevel(bool) {}
    void setMaxCapacity(unsigned) {}
    void setVoltage(unsigned) {}
    void setAmperage(int) {}
    void setCycleCount(unsigned) {}
    void setTimeRemaining(int) {}
    void history() {
        const auto number = [&](const char *key) {
            return dynamic_cast<OSNumber &>(*storage.table.at(key)).unsigned32BitValue();
        };
        // A notification without a new sample adds no row.
        if (number("UpdateTime") == recorded) return;
        recorded = number("UpdateTime");
        std::printf("%u %u %d\n", number("UpdateTime"), capacity, int32_t(number("InstantAmperage")));
    }
    void registerService() { published = true; history(); }
    void updateStatus() { if (published) history(); }
};
} // namespace battery_host
