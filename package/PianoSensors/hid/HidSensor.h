// SPDX-License-Identifier: BSD-2-Clause-Patent
// HID sensor services over the readings a driver publishes as its registry properties.
#pragma once
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/hid/IOHIDEvent.h>
#include <IOKit/hidevent/IOHIDEventService.h>
#include <kern/clock.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSString.h>

namespace pianohid {
// Page and usage as AppleARMPMUTempSensor and AppleARMPMUPowerSensor of a Mac publish them; the power type is of
// IOHIDEventTypes.h.
struct Quantity { uint32_t page, usage, event, powerType; };
inline constexpr Quantity kTemperature{0xff00, 5, kIOHIDEventTypeTemperature, 0};
inline constexpr Quantity kCurrent{0xff08, 2, kIOHIDEventTypePower, 1};
inline constexpr Quantity kVoltage{0xff08, 3, kIOHIDEventTypePower, 2};

struct Sensor {
    const char *product;
    unsigned index;
    Quantity quantity;
    int32_t perUnit;   // of the property, in one degree Celsius, ampere or volt
};

inline IOFixed fixed(int32_t raw, int32_t perUnit) {
    const int64_t half = raw < 0 ? -perUnit / 2 : perUnit / 2;
    return IOFixed((int64_t(raw) * 65536 + half) / perUnit);
}

// Without the property there is no event: a reading that went stale is not repeated.
using Read = bool (*)(const OSData *, unsigned, int32_t &);
inline IOHIDEvent *copyReading(IOService *service, const Sensor &sensor, const char *key, Read read) {
    IORegistryEntry *source = service->copyParentEntry(gIOServicePlane);
    if (!source) return nullptr;
    OSObject *property = source->copyProperty(key);
    source->release();
    const OSData *data = OSDynamicCast(OSData, property);
    int32_t raw = 0;
    const bool valid = data && read(data, sensor.index, raw);
    OSSafeReleaseNULL(property);
    if (!valid) return nullptr;

    const IOFixed value = fixed(raw, sensor.perUnit);
    const uint64_t now = mach_absolute_time();
    return sensor.quantity.event == kIOHIDEventTypeTemperature
               ? IOHIDEvent::temperatureEvent(now, value)
               : IOHIDEvent::powerEvent(now, value, sensor.quantity.powerType);
}

template <class Service, unsigned N> void publish(IOService *owner, const Sensor (&sensors)[N]) {
    for (const Sensor &sensor : sensors) {
        Service *service = OSTypeAlloc(Service);
        bool ok = service && service->configure(sensor) && service->attach(owner);
        if (ok && !service->start(owner)) {
            service->stop(owner);   // frees the timer that IOHIDEventService::start() made; free() does not
            service->detach(owner);
            ok = false;
        }
        if (!ok) IOLog("%s: no HID sensor %s\n", owner->getName(), sensor.product);
        OSSafeReleaseNULL(service);   // the registry keeps an attached service
    }
}
}

// A class of its own in each kext, as the name of an OSMetaClass is global.
#define PIANO_HID_SENSOR_SERVICE(Service, Property, Read)                                                       \
    class Service : public IOHIDEventService {                                                                  \
        OSDeclareDefaultStructors(Service)                                                                      \
        const pianohid::Sensor *sensor;                                                                         \
    protected:                                                                                                  \
        OSString *getProduct() override { return OSDynamicCast(OSString, getProperty("Product")); }             \
        UInt32 getPrimaryUsagePage() override { return sensor->quantity.page; }                                 \
        UInt32 getPrimaryUsage() override { return sensor->quantity.usage; }                                    \
        IOHIDEvent *copyMatchingEvent(OSDictionary *) override {                                                \
            return pianohid::copyReading(this, *sensor, Property, Read);                                        \
        }                                                                                                       \
    public:                                                                                                     \
        bool configure(const pianohid::Sensor &which) {                                                         \
            sensor = &which;                                                                                    \
            return init() && setProperty("Product", which.product) &&                                           \
                   setProperty("Built-In", kOSBooleanTrue) && setProperty("HIDServiceSupport", kOSBooleanTrue); \
        }                                                                                                       \
        IOHIDEvent *copyEvent(IOHIDEventType type, IOHIDEvent *, IOOptionBits) override {                       \
            return type == sensor->quantity.event ? copyMatchingEvent(nullptr) : nullptr;                       \
        }                                                                                                       \
    };                                                                                                          \
    OSDefineMetaClassAndStructors(Service, IOHIDEventService)
