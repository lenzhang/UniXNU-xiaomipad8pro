// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// What piano-pen-pair asks of the system: the registry, Bluetooth's permission, a central manager. tests/pen_pair_app.m has its own.
#pragma once
#import <CoreBluetooth/CoreBluetooth.h>
#import <IOKit/IOKitLib.h>
#include "PenLog.h"
#include "PenPair.h"

typedef struct {
    bool driver, docked, attached, known;
    uint8_t address[6];
} Dock;

static id property(io_service_t service, NSString *key) {
    return CFBridgingRelease(IORegistryEntryCreateCFProperty(service, (__bridge CFStringRef)key, kCFAllocatorDefault, 0));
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
    *phase = [state[@"Phase"] description];
    return dock;
}

// The IDs the touch driver takes a pen by (PianoPenReports in tooling/k27/kext/PianoTouch.json).
static bool penIds(io_service_t device) {
    NSNumber *vendor = property(device, @"VendorID"), *product = property(device, @"ProductID");
    return [vendor isKindOfClass:NSNumber.class] && [product isKindOfClass:NSNumber.class] && vendor.intValue == kPenVendor &&
           product.intValue == kPenProduct;
}

// The HID devices of the pen. SEEN keeps those already printed. The identity is printed for any pen by name, to show one whose IDs differ.
static bool penHid(NSMutableSet<NSNumber *> *seen) {
    io_iterator_t devices = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOHIDDevice"), &devices)) return false;
    bool found = false;
    io_service_t device;
    while ((device = IOIteratorNext(devices))) {
        NSString *name = property(device, @"Product");
        const bool ids = penIds(device);
        if (ids || ([name isKindOfClass:NSString.class] && penNamed(name.UTF8String))) {
            found = true;
            uint64_t entry = 0;
            IORegistryEntryGetRegistryEntryID(device, &entry);
            if (![seen containsObject:@(entry)]) {
                [seen addObject:@(entry)];
                NSData *map = property(device, @"ReportDescriptor");
                NSNumber *vendor = property(device, @"VendorID"), *product = property(device, @"ProductID");
                say(@"hid: vid=0x%04x pid=0x%04x ids_match_driver=%d transport=%@ max_input=%@ report_map_bytes=%lu",
                    [vendor isKindOfClass:NSNumber.class] ? vendor.unsignedIntValue : 0u,
                    [product isKindOfClass:NSNumber.class] ? product.unsignedIntValue : 0u, ids, property(device, @"Transport"),
                    property(device, @"MaxInputReportSize"), [map isKindOfClass:NSData.class] ? (unsigned long)map.length : 0ul);
            }
        }
        IOObjectRelease(device);
    }
    IOObjectRelease(devices);
    return found;
}

// Whether an object of the class is somewhere under DEVICE. A walk that the registry changed under starts again, three times at most.
static bool penBelow(io_service_t device, const char *class) {
    io_iterator_t below = IO_OBJECT_NULL;
    if (IORegistryEntryCreateIterator(device, kIOServicePlane, kIORegistryIterateRecursively, &below)) return false;
    bool found = false;
    for (int walk = 0; walk < 3 && !found; ++walk) {
        io_registry_entry_t entry;
        while (!found && (entry = IOIteratorNext(below))) {
            found = IOObjectConformsTo(entry, class);
            IOObjectRelease(entry);
        }
        if (found || IOIteratorIsValid(below)) break;
        IOIteratorReset(below);
    }
    IOObjectRelease(below);
    return found;
}

// PianoPenReports took the pen. Up to v1.3.3 its start() does not call registerService(): it works, but matching finds only registered
// services. Then it is looked for where it must be, under the HID device it opened.
static bool penTaken(void) {
    static const char class[] = "PianoPenReports";
    const io_service_t reports = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(class));
    if (reports) {
        IOObjectRelease(reports);
        return true;
    }
    io_iterator_t devices = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOHIDDevice"), &devices)) return false;
    bool taken = false;
    io_service_t device;
    while ((device = IOIteratorNext(devices))) {
        taken = taken || (penIds(device) && penBelow(device, class));
        IOObjectRelease(device);
    }
    IOObjectRelease(devices);
    static bool told;
    if (taken && !told) say(@"driver: under the HID device, not registered");
    told = told || taken;
    return taken;
}

static bool penScanned(void) {
    const io_service_t touch = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoTouch"));
    if (!touch) return false;
    NSNumber *value = property(touch, @"PianoPenInUse");
    IOObjectRelease(touch);
    return [value isKindOfClass:NSNumber.class] && value.boolValue;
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

static CBManagerAuthorization penAuthorization(void) { return CBManager.authorization; }

// macOS ends a program that asks for Bluetooth without the text for its question.
static bool penCanAsk(void) { return [NSBundle.mainBundle objectForInfoDictionaryKey:@"NSBluetoothAlwaysUsageDescription"] != nil; }

static CBCentralManager *penCentral(id<CBCentralManagerDelegate> delegate) {
    return [[CBCentralManager alloc] initWithDelegate:delegate queue:nil options:@{CBCentralManagerOptionShowPowerAlertKey: @NO}];
}

static Class penAgentClass(void) { return NSClassFromString(@"CBPairingAgent"); }

static NSString *penLogDirectory(void) { return [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Logs"]; }
