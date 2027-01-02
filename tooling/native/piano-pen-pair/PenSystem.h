// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// What piano-pen-pair asks of the system: the registry, Bluetooth's permission, a central manager. tests/pen_pair_app.m has its own.
#pragma once
#import <CoreBluetooth/CoreBluetooth.h>
#import <IOKit/IOKitLib.h>
#include <sys/sysctl.h>
#include "PenLog.h"
#include "PenPair.h"

typedef struct {
    bool driver, docked, attached, known;
    uint8_t address[6];
    char charger[96];          // chargerSays()
} Dock;

static id property(io_service_t service, NSString *key) {
    return CFBridgingRelease(IORegistryEntryCreateCFProperty(service, (__bridge CFStringRef)key, kCFAllocatorDefault, 0));
}

// Why the charger stopped and whether its chip ever answered, for the log and the user's report: numbers and a word, no address.
static void chargerSays(NSDictionary *state, char out[static 96]) {
    NSString *(^number)(NSString *) = ^(NSString *key) {
        NSNumber *value = state[key];
        return [value isKindOfClass:NSNumber.class] ? [NSString stringWithFormat:@"%lld", value.longLongValue] : @"none";
    };
    NSString *stop = state[@"StopReason"];
    snprintf(out, 96, "stop=%.16s error=%s chip_answer_ms=%s supply_errors=%s bus_errors=%s", [stop isKindOfClass:NSString.class] ? stop.UTF8String : "none",
             number(@"LastError").UTF8String, number(@"ChipAnswerMs").UTF8String, number(@"SupplyErrors").UTF8String, number(@"I2CErrors").UTF8String);
}

static Dock readDock(NSString **phase) {
    Dock dock = {0};
    const io_service_t charger = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoPenCharger"));
    if (!charger) return dock;
    dock.driver = true;
    NSDictionary *state = property(charger, @"PenCharger");
    IOObjectRelease(charger);
    if (![state isKindOfClass:NSDictionary.class]) return dock;
    dock.docked = [state[@"Docked"] boolValue];
    dock.attached = [state[@"Attached"] boolValue];
    NSString *address = state[@"BleMacAddress"];
    dock.known = [address isKindOfClass:NSString.class] && penAddress(address.UTF8String, dock.address);
    chargerSays(state, dock.charger);
    *phase = [state[@"Phase"] description];
    return dock;
}

static unsigned number(io_service_t service, NSString *key) {
    NSNumber *value = property(service, key);
    return [value isKindOfClass:NSNumber.class] ? value.unsignedIntValue : 0;
}

static NSString *hex(NSData *data) {
    NSMutableString *text = [NSMutableString string];
    for (NSUInteger i = 0; i < data.length && i < 512; ++i) [text appendFormat:@"%02x", ((const uint8_t *)data.bytes)[i]];
    return text;
}

// The HID devices of a pen. SEEN keeps those already printed. One the driver would take, or any by name, to show what is missing in it: the
// report map says all of that, and is the same in every pen of its kind.
static bool penHid(NSMutableSet<NSNumber *> *seen) {
    io_iterator_t devices = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOHIDDevice"), &devices)) return false;
    bool found = false;
    io_service_t device;
    while ((device = IOIteratorNext(devices))) {
        NSString *name = property(device, @"Product");
        NSData *map = property(device, @"ReportDescriptor");
        if (![map isKindOfClass:NSData.class]) map = nil;
        const unsigned vendor = number(device, @"VendorID"), product = number(device, @"ProductID");
        const bool takes = penAccepted(vendor, product, map.bytes, map.length);
        if (takes || ([name isKindOfClass:NSString.class] && penNamed(name.UTF8String))) {
            found = true;
            uint64_t entry = 0;
            IORegistryEntryGetRegistryEntryID(device, &entry);
            if (![seen containsObject:@(entry)]) {
                [seen addObject:@(entry)];
                say(@"hid: vid=0x%04x pid=0x%04x kind=\"%s\" driver_takes_it=%d transport=%@ max_input=%@ report_map_bytes=%lu report_map=%@",
                    vendor, product, penKindAt(penKindIndex(product))->name, takes, property(device, @"Transport"),
                    property(device, @"MaxInputReportSize"), (unsigned long)map.length, hex(map));
            }
        }
        IOObjectRelease(device);
    }
    IOObjectRelease(devices);
    return found;
}

// PianoPenReports opened the pen's reports.
static bool penTaken(void) {
    const io_service_t reports = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoPenReports"));
    if (reports) IOObjectRelease(reports);
    return reports;
}

static bool penScanned(void) {
    const io_service_t touch = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoTouch"));
    if (!touch) return false;
    NSNumber *value = property(touch, @"PianoPenInUse");
    IOObjectRelease(touch);
    return [value isKindOfClass:NSNumber.class] && value.boolValue;
}

// What the touch driver has of the pen: its kind, its Bluetooth reports counted by ID, its frames on the panel (PianoTouch::penStatus).
static void sayPen(void) {
    char line[1024] = "";
    size_t size = sizeof line;
    if (!sysctlbyname("machdep.piano_touch_pen", line, &size, NULL, 0) && line[0]) say(@"touch: %s", line);
    else say(@"touch: no word of a pen from the touch driver");
}

// The receiver since boot, every device counted (docs/drivers/bluetooth.md, "Radio health"): a deaf radio or one that yields to AirDrop
// misses a pen that does advertise.
static void sayRadio(void) {
    const io_service_t radio = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoBluetooth"));
    if (!radio) return;
    say(@"radio: le_reports=%@ by_strength=%@ airdrop={%@}", property(radio, @"piano-bt-radio-le-reports"),
        property(radio, @"piano-bt-radio-le-rssi"), property(radio, @"piano-bt-wifi-ch6-coex"));
    IOObjectRelease(radio);
}

// This tablet's Bluetooth address, six octets, most significant first, which PianoBluetooth gave the controller (PianoBluetooth.cpp). The pen
// listens for it. Never printed.
static NSData *penHostAddress(void) {
    const io_registry_entry_t chosen = IORegistryEntryFromPath(kIOMainPortDefault, "IODeviceTree:/chosen");
    if (!chosen) return nil;
    NSData *address = property(chosen, @"mac-address-bluetooth0");
    IOObjectRelease(chosen);
    if (![address isKindOfClass:NSData.class] || address.length != 6) return nil;
    unsigned any = 0;
    for (unsigned i = 0; i < 6; ++i) any |= ((const uint8_t *)address.bytes)[i];
    return any ? address : nil;
}

static CBManagerAuthorization penAuthorization(void) { return CBManager.authorization; }

static CBCentralManager *penCentral(id<CBCentralManagerDelegate> delegate) {
    return [[CBCentralManager alloc] initWithDelegate:delegate queue:nil options:@{CBCentralManagerOptionShowPowerAlertKey: @NO}];
}

static Class penAgentClass(void) { return NSClassFromString(@"CBPairingAgent"); }

static NSString *penLogDirectory(void) { return [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Logs"]; }
