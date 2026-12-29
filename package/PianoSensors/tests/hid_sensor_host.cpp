// SPDX-License-Identifier: BSD-2-Clause-Patent
// The sensor services of PianoPower and PianoThermal: what a client finds, the events they return, and a failed start.
#include "hid_sensor_fixture.h"
#include "PianoPowerHid.h"
#include "PianoThermalHid.h"
#include <string.h>

static struct { uint32_t type, powerType; int64_t value; } last;

IOHIDEvent *IOHIDEvent::temperatureEvent(AbsoluteTime, IOFixed value, IOOptionBits) {
    last = {kIOHIDEventTypeTemperature, 0, value};
    return new IOHIDEvent();
}
IOHIDEvent *IOHIDEvent::powerEvent(AbsoluteTime, int64_t value, IOHIDPowerType powerType, IOHIDPowerSubType subType, IOOptionBits) {
    assert(subType == 0);
    last = {kIOHIDEventTypePower, powerType, value};
    return new IOHIDEvent();
}

struct Expect {
    const char *product;
    uint32_t page, usage, type, powerType;
    struct { int32_t raw; IOFixed value; } readings[2];
};

static bool returns(IOHIDEvent *event, const Expect &e, IOFixed value) {
    if (!event) return false;
    event->release();
    return last.type == e.type && last.powerType == e.powerType && last.value == value;
}

static void thermal(IOService &owner, unsigned controller, int32_t raw) {
    using namespace pianothermal;
    int16_t rows[kControllers][kMaxSensors];
    for (auto &row : rows) for (auto &v : row) v = -32768;
    rows[controller][0] = 900;  // hotter AOSS
    rows[controller][kMap[controller].count - 1] = 950;  // cpuss or video
    rows[controller][1] = int16_t(raw - 10);
    rows[controller][controller == 2 ? 8 : kMap[controller].cpuLast] = int16_t(raw);
    owner.setProperty("SensorsDeciC", rows, sizeof rows);
}

static void battery(IOService &owner, unsigned field, int32_t raw) {
    using namespace pianopower;
    PackReading pack;
    pack.ok = true;
    pack.packs = 2;
    if (field == Temperature) pack.tempDeciC = raw;
    if (field == Current) pack.currentMa = raw;
    if (field == Voltage) pack.voltageMv = raw;
    publishBatteryHidSample(&owner, pack);
}

template <class Service, unsigned N>
static void check(const pianohid::Sensor (&sensors)[N], const Expect (&expect)[N],
                  const char *key, void (*write)(IOService &, unsigned, int32_t)) {
    const int objects = host::objects;
    {
        IOService owner;
        pianohid::publish<Service>(&owner, sensors);
        assert(owner.clients.size() == N);
        for (unsigned i = 0; i < N; ++i) {
            const Expect &e = expect[i];
            auto *service = static_cast<IOHIDEventService *>(owner.clients[i]);
            assert(!strcmp(service->getProduct()->getCStringNoCopy(), e.product));
            assert(service->getPrimaryUsagePage() == e.page && service->getPrimaryUsage() == e.usage);
            assert(service->getProperty("Built-In") == kOSBooleanTrue && service->getProperty("HIDServiceSupport") == kOSBooleanTrue);
            assert(!service->copyEvent(e.type, nullptr, 0));
            for (const auto &r : e.readings) {
                write(owner, i, r.raw);
                assert(returns(service->copyEvent(e.type, nullptr, 0), e, r.value));
                assert(returns(service->copyMatchingEvent(nullptr), e, r.value));
                assert(!service->copyEvent(e.type == 15 ? 25 : 15, nullptr, 0));
            }
            owner.setProperty(key, "unavailable");
            assert(!service->copyMatchingEvent(nullptr));
            uint8_t truncated = 0;
            owner.setProperty(key, &truncated, 1);
            assert(!service->copyMatchingEvent(nullptr));
            owner.removeProperty(key);
            assert(!service->copyEvent(e.type, nullptr, 0) && !service->copyMatchingEvent(nullptr));
        }
    }
    assert(host::objects == objects);
}

static void thermalLifecycle() {
    using namespace pianothermal;
    IOService owner;
    publishThermalHid(&owner);
    assert(owner.clients.size() == 3);
    auto *gpu = static_cast<IOHIDEventService *>(owner.clients.back());
    thermal(owner, 0, 410);  // no usable GPU zone
    assert(!gpu->copyMatchingEvent(nullptr));
    int16_t rows[kControllers + 1][kMaxSensors]{};
    rows[2][3] = 400;
    rows[2][9] = 900;  // modem
    owner.setProperty("SensorsDeciC", rows, sizeof rows);
    OSDictionary match;
    auto *event = gpu->copyMatchingEvent(&match);
    assert(event && last.value == 40 * 65536);
    event->release();
    gpu->retain();
    gpu->stop(&owner);
    gpu->detach(&owner);
    assert(!gpu->copyEvent(15, nullptr, 0));
    gpu->release();
}

static void batteryLifecycle() {
    using namespace pianopower;
    IOService owner;
    pianohid::publish<PianoPowerHidService>(&owner, kBatteryHidSensors);
    auto read = [&](unsigned i) {
        auto *service = static_cast<IOHIDEventService *>(owner.clients[i]);
        IOHIDEvent *event = service->copyMatchingEvent(nullptr);
        if (!event) return false;
        event->release();
        return true;
    };
    GaugeReading gauges[2]{};
    gauges[0].ok = gauges[1].ok = true;
    gauges[0].voltageMv = 4000;
    gauges[1].voltageMv = 4250;
    gauges[0].tempDeciC = -10;
    gauges[1].tempDeciC = 280;
    gauges[0].currentMa = -500;
    gauges[1].currentMa = -250;
    publishBatteryHidSample(&owner, combinePacks(gauges, 2));
    assert(read(0) && last.value == 28 * 65536);
    assert(read(1) && last.value == -49152);
    assert(read(2) && last.value == 270336);
    owner.removeProperty(kBatteryHidKey);
    assert(!read(0) && !read(1) && !read(2));
    gauges[1].ok = false;
    publishBatteryHidSample(&owner, combinePacks(gauges, 2));
    assert(read(0) && last.value == -65536);
    assert(!read(1));
    assert(read(2) && last.value == 4 * 65536);
    gauges[0].ok = false;
    publishBatteryHidSample(&owner, combinePacks(gauges, 2));
    assert(!read(0) && !read(1) && !read(2));
    gauges[0].ok = gauges[1].ok = true;
    gauges[1].currentMa = 500;
    publishBatteryHidSample(&owner, combinePacks(gauges, 2));
    assert(read(1) && last.value == 0);
}

int main() {
    const int initial = host::objects;
    // 16.16 fixed point of 40.7, 38.9, 37.3, -5, 28 and -0.5 C, 0.825 and -1.423 A, 3.889 and 4.5 V.
    check<PianoThermalHidService>(pianothermal::kThermalHidSensors, {
        {"eACC MTR Temp Sensor0", 0xff00, 5, 15, 0, {{407, 2667315}, {-50, -327680}}},
        {"pACC MTR Temp Sensor0", 0xff00, 5, 15, 0, {{389, 2549350}, {-50, -327680}}},
        {"GPU MTR Temp Sensor0", 0xff00, 5, 15, 0, {{373, 2444493}, {-50, -327680}}},
    }, "SensorsDeciC", thermal);
    check<PianoPowerHidService>(pianopower::kBatteryHidSensors, {
        {"gas gauge battery", 0xff00, 5, 15, 0, {{280, 1835008}, {-5, -32768}}},
        {"Battery Current", 0xff08, 2, 25, 1, {{825, 54067}, {-1423, -93258}}},
        {"Battery Voltage", 0xff08, 3, 25, 2, {{3889, 254870}, {4500, 294912}}},
    }, kBatteryHidKey, battery);
    thermalLifecycle();
    batteryLifecycle();

    // The one that does not attach or start leaves nothing behind, and the others are there.
    for (int *fail : {&host::attachFailAt, &host::startFailAt}) {
        const int objects = host::objects;
        host::attaches = host::starts = 0;
        *fail = 2;
        {
            IOService owner;
            pianohid::publish<PianoThermalHidService>(&owner, pianothermal::kThermalHidSensors);
            assert(owner.clients.size() == 2);
        }
        *fail = 0;
        assert(host::objects == objects);
    }
    assert(host::objects == initial);
    puts("PASS HID sensor services: 6 products, 12 signed vectors, gauge loss and recovery, attach/start cleanup");
}
