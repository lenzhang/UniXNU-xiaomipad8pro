// SPDX-License-Identifier: BSD-2-Clause-Patent
// Minimal IOKit/libkern host fixture for PianoBattery.cpp: the power source, its registry and the messages to its clients.
// Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4,
// drivers/soc/power/tests/power-source/IOKit/IOService.h, Copyright (c) 2026 yzddMr6 and contributors. Adapted: the setters keep their
// values, properties and settingsChangedSinceUpdate exist, and updateStatus() copies and messages as xnu's IOPMPowerSource.cpp does
// (only set keys, only after a change), so a key that must leave the registry has to be taken out.
#pragma once
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <map>
#include <string>
#include <vector>

#define OSDeclareDefaultStructors(name)
#define OSDefineMetaClassAndStructors(name, base)
#define OSTypeAlloc(type) (new type())
#define OSDynamicCast(type, value) dynamic_cast<type *>(value)
#define OSSafeReleaseNULL(value) do { if ((value) != nullptr) (value)->release(); (value) = nullptr; } while (0)

class OSObject {
 public:
  mutable unsigned refs = 1;
  virtual ~OSObject() = default;
  void retain() const { ++refs; }
  virtual void release() const { assert(refs > 0); if (--refs == 0) delete this; }
  virtual bool isEqualTo(const OSObject *o) const { return this == o; }
};
class OSBoolean : public OSObject {
  bool value_;
 public:
  explicit OSBoolean(bool value) : value_(value) {}
  void release() const override {}
  bool getValue() const { return value_; }
};
inline OSBoolean kOSBooleanTrueStorage{true}, kOSBooleanFalseStorage{false};
inline OSBoolean *const kOSBooleanTrue = &kOSBooleanTrueStorage, *const kOSBooleanFalse = &kOSBooleanFalseStorage;

class OSNumber : public OSObject {
  uint64_t value_;
 public:
  OSNumber(uint64_t value, unsigned bits) : value_(bits < 64 ? value & ((1ull << bits) - 1) : value) {}
  static OSNumber *withNumber(uint64_t value, unsigned bits) { return new OSNumber(value, bits); }
  uint64_t unsigned64BitValue() const { return value_; }
  bool isEqualTo(const OSObject *o) const override
  {
    const OSNumber *n = dynamic_cast<const OSNumber *>(o);
    return n && n->value_ == value_;
  }
};
class OSString : public OSObject {
  std::string value_;
 public:
  explicit OSString(const char *value) : value_(value ? value : "") {}
  static OSString *withCString(const char *value) { return new OSString(value); }
  const std::string &string() const { return value_; }
  bool isEqualTo(const OSObject *o) const override
  {
    const OSString *s = dynamic_cast<const OSString *>(o);
    return s && s->value_ == value_;
  }
};
class OSSymbol : public OSString {
 public:
  using OSString::OSString;
  static OSSymbol *withCString(const char *value) { return new OSSymbol(value); }
};
class OSDictionary : public OSObject {
 public:
  std::map<std::string, OSObject *> items;
  static OSDictionary *withCapacity(unsigned) { return new OSDictionary(); }
  ~OSDictionary() override { for (auto &i : items) i.second->release(); }
  bool setObject(const char *key, OSObject *value)
  {
    if (!key || !value) return false;
    value->retain();
    removeObject(key);
    items[key] = value;
    return true;
  }
  bool setObject(const OSSymbol *key, OSObject *value) { return key && setObject(key->string().c_str(), value); }
  void removeObject(const char *key)
  {
    auto found = items.find(key);
    if (found == items.end()) return;
    found->second->release();
    items.erase(found);
  }
  OSObject *getObject(const char *key) const
  {
    auto found = items.find(key);
    return found == items.end() ? nullptr : found->second;
  }
  OSObject *getObject(const OSSymbol *key) const { return getObject(key->string().c_str()); }
  unsigned getCount() const { return unsigned(items.size()); }
  bool isEqualTo(const OSObject *o) const override
  {
    const OSDictionary *d = dynamic_cast<const OSDictionary *>(o);
    if (!d || d->items.size() != items.size()) return false;
    for (auto &i : items) {
      const OSObject *other = d->getObject(i.first.c_str());
      if (!other || !i.second->isEqualTo(other)) return false;
    }
    return true;
  }
};

class OSArray : public OSObject {
 public:
  std::vector<OSObject *> items;
  static OSArray *withCapacity(unsigned) { return new OSArray(); }
  ~OSArray() override { for (OSObject *item : items) item->release(); }
  bool setObject(OSObject *value)
  {
    if (!value) return false;
    value->retain();
    items.push_back(value);
    return true;
  }
  unsigned getCount() const { return unsigned(items.size()); }
  OSObject *getObject(unsigned i) const { return i < items.size() ? items[i] : nullptr; }
  bool isEqualTo(const OSObject *o) const override
  {
    const OSArray *a = dynamic_cast<const OSArray *>(o);
    if (!a || a->items.size() != items.size()) return false;
    for (unsigned i = 0; i < items.size(); ++i)
      if (!items[i]->isEqualTo(a->items[i])) return false;
    return true;
  }
};

typedef int IOReturn;
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnUnsupported = int(0xe00002c7);
class IOPMrootDomain;
class OSData : public OSObject {
 public:
  std::vector<uint8_t> bytes;
  OSData(const uint8_t *data, unsigned len) : bytes(data, data + len) {}
};

class IOService : public OSObject {
 public:
  OSDictionary registry;   // what ioreg shows
  bool attached = false, registered = false;
  virtual bool init() { return true; }
  virtual void free() {}
  bool attach(IOService *) { return attached = true; }
  void detach(IOService *) { attached = false; }
  void registerService(unsigned = 0) { registered = true; }
  bool setProperty(const char *key, OSObject *value) { return registry.setObject(key, value); }
  bool setProperty(const char *key, void *bytes, unsigned length)
  {
    auto *data = new OSData(static_cast<uint8_t *>(bytes), length);
    const bool ok = setProperty(key, data);
    data->release();
    return ok;
  }
  bool setProperty(const char *key, uint64_t value, unsigned bits)
  {
    OSNumber *number = OSNumber::withNumber(value, bits);
    const bool ok = setProperty(key, number);
    number->release();
    return ok;
  }
  void removeProperty(const char *key) { registry.removeObject(key); }
  virtual IOReturn setProperties(OSObject *) { return kIOReturnUnsupported; }
  static IOPMrootDomain *getPMRootDomain();
};
enum { kIOServiceSynchronous = 2, kIOPMPowerEmergency = 32 };
class IOPMrootDomain : public IOService {
 public:
  unsigned told = 0, last = 0;
  IOReturn receivePowerNotification(uint32_t msg) { ++told; last = msg; return kIOReturnSuccess; }
};
inline IOPMrootDomain gTestRoot;
inline IOPMrootDomain *IOService::getPMRootDomain() { return &gTestRoot; }

#define kIOPMPSExternalConnectedKey "ExternalConnected"
#define kIOPMPSExternalChargeCapableKey "ExternalChargeCapable"
#define kIOPMPSBatteryInstalledKey "BatteryInstalled"
#define kIOPMPSIsChargingKey "IsCharging"
#define kIOPMPSAtWarnLevelKey "AtWarnLevel"
#define kIOPMPSAtCriticalLevelKey "AtCriticalLevel"
#define kIOPMPSCurrentCapacityKey "CurrentCapacity"
#define kIOPMPSMaxCapacityKey "MaxCapacity"
#define kIOPMPSDesignCapacityKey "DesignCapacity"
#define kIOPMPSTimeRemainingKey "TimeRemaining"
#define kIOPMPSAmperageKey "Amperage"
#define kIOPMPSVoltageKey "Voltage"
#define kIOPMPSCycleCountKey "CycleCount"
#define kIOPMPSSerialKey "Serial"
#define kIOPMPSBatteryHealthKey "BatteryHealth"
#define kIOPMPSAdapterDetailsKey "AdapterDetails"
#define kIOPMPSAdapterDetailsIDKey "AdapterID"
#define kIOPMPSAdapterDetailsWattsKey "Watts"
#define kIOPMPSAdapterDetailsFamilyKey "FamilyCode"
#define kIOPMPSAdapterDetailsAmperageKey "Current"
#define kIOPMPSAdapterDetailsVoltage "AdapterVoltage"
#define kIOPMPSAdapterDetailsPMUConfigurationKey "PMUConfiguration"
#define kIOPMPSAdapterDetailsDescriptionKey "Description"
enum { kIOPMFairValue = 2, kIOPMGoodValue = 3 };
enum { kIOPMSetValue = 1 << 16, kIOPMSetACAdaptorConnected = 1 << 18 };
enum {
  kIOPSFamilyCodeDisconnected = 0,
  kIOPSFamilyCodeUSBHost = 1,
  kIOPSFamilyCodeUSBChargingPortDedicated = 2,
  kIOPSFamilyCodeUSBChargingPortDownstream = 3,
  kIOPSFamilyCodeUSBCBrick = 4,
  kIOPSFamilyCodeUSBCTypeC = 5,
  kIOPSFamilyCodeUSBCPD = 6,
};

class IOPMPowerSource : public IOService {
 protected:
  OSDictionary *properties = nullptr;
  bool settingsChangedSinceUpdate = false;
  void setPSProperty(const OSSymbol *key, OSObject *value)
  {
    if (!key || !value) return;
    OSObject *last = properties->getObject(key);
    if (!last || !value->isEqualTo(last)) settingsChangedSinceUpdate = true;
    properties->setObject(key, value);
  }
  void set(const char *key, bool v) { OSSymbol k(key); setPSProperty(&k, v ? kOSBooleanTrue : kOSBooleanFalse); }
  void set(const char *key, int v)
  {
    OSSymbol k(key);
    OSNumber *n = OSNumber::withNumber(uint64_t(int64_t(v)), 32);
    setPSProperty(&k, n);
    n->release();
  }
  void setBatteryInstalled(bool v) { set(kIOPMPSBatteryInstalledKey, v); }
  void setExternalConnected(bool v) { set(kIOPMPSExternalConnectedKey, v); }
  void setExternalChargeCapable(bool v) { set(kIOPMPSExternalChargeCapableKey, v); }
  void setIsCharging(bool v) { set(kIOPMPSIsChargingKey, v); }
  void setAtWarnLevel(bool v) { set(kIOPMPSAtWarnLevelKey, v); }
  void setAtCriticalLevel(bool v) { set(kIOPMPSAtCriticalLevelKey, v); }
  void setCurrentCapacity(unsigned v) { set(kIOPMPSCurrentCapacityKey, int(v)); }
  void setMaxCapacity(unsigned v) { set(kIOPMPSMaxCapacityKey, int(v)); }
  void setVoltage(unsigned v) { set(kIOPMPSVoltageKey, int(v)); }
  void setAmperage(int v) { set(kIOPMPSAmperageKey, v); }
  void setCycleCount(unsigned v) { set(kIOPMPSCycleCountKey, int(v)); }
  void setTimeRemaining(int v) { set(kIOPMPSTimeRemainingKey, v); }
 public:
  unsigned messages = 0;   // kIOPMMessageBatteryStatusHasChanged sent to the clients
  bool init() override { properties = OSDictionary::withCapacity(10); return true; }
  ~IOPMPowerSource() override { if (properties) properties->release(); }
  void updateStatus()
  {
    if (!settingsChangedSinceUpdate) return;
    for (auto &i : properties->items) setProperty(i.first.c_str(), i.second);
    settingsChangedSinceUpdate = false;
    ++messages;
  }
};
inline void IOLog(const char *, ...) {}
