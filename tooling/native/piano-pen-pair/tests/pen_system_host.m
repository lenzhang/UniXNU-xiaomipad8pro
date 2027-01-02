// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// PenSystem.h over a made-up registry: who counts as the pen's HID device and when the driver has taken it. No service of the host is
// asked for. Every object handed out must come back.
#import <CoreBluetooth/CoreBluetooth.h>
#import <IOKit/IOKitLib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../../../package/PianoTouch/tests/PenMaps.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } ++checks; } while (0)
static unsigned checks;

// An entry's handle is its index + 1; there is one iterator.
enum { kEntries = 4, kIterator = 100 };
typedef struct {
    const char *class;
    int vendor, product;        // 0: no such property
    const char *name;
    const uint8_t *map;
    size_t mapBytes;
} Entry;
static Entry entries[kEntries];
static int held, next;
static bool wrongType;

static const char *asked(CFDictionaryRef matching) {
    NSDictionary *all = CFBridgingRelease(matching);
    static char name[64];
    strlcpy(name, [all[@kIOProviderClassKey] UTF8String], sizeof name);
    return name;
}
static io_service_t fakeMatch(mach_port_t port, CFDictionaryRef matching) {
    (void)port;
    const char *class = asked(matching);
    for (int i = 0; i < kEntries; ++i)
        if (entries[i].class && !strcmp(entries[i].class, class)) {
            ++held;
            return (io_service_t)(i + 1);
        }
    return IO_OBJECT_NULL;
}
static kern_return_t fakeMatchAll(mach_port_t port, CFDictionaryRef matching, io_iterator_t *out) {
    (void)port;
    CHECK(!strcmp(asked(matching), "IOHIDDevice"));
    next = 0;
    ++held;
    *out = kIterator;
    return KERN_SUCCESS;
}
static io_object_t fakeNext(io_iterator_t handle) {
    CHECK(handle == kIterator);
    while (next < kEntries) {
        const int i = next++;
        if (!entries[i].class || strcmp(entries[i].class, "IOHIDDevice")) continue;
        ++held;
        return (io_object_t)(i + 1);
    }
    return IO_OBJECT_NULL;
}
static kern_return_t fakeRelease(io_object_t object) {
    CHECK(held > 0);
    --held;
    (void)object;
    return KERN_SUCCESS;
}
static CFTypeRef fakeRead(io_registry_entry_t handle, CFStringRef key, CFAllocatorRef a, IOOptionBits o) {
    (void)a, (void)o;
    const Entry entry = entries[handle - 1];
    NSString *name = (__bridge NSString *)key;
    if ([name isEqual:@"VendorID"] && entry.vendor) return wrongType ? CFBridgingRetain(@"0x22") : CFBridgingRetain(@(entry.vendor));
    if ([name isEqual:@"ProductID"] && entry.product) return CFBridgingRetain(@(entry.product));
    if ([name isEqual:@"ReportDescriptor"] && entry.map) return CFDataCreate(NULL, entry.map, (CFIndex)entry.mapBytes);
    if ([name isEqual:@"Product"] && entry.name) return CFBridgingRetain(@(entry.name));
    return NULL;
}
static kern_return_t fakeId(io_registry_entry_t entry, uint64_t *out) {
    *out = 0x1000 + entry;
    return KERN_SUCCESS;
}
#define IOServiceGetMatchingService fakeMatch
#define IOServiceGetMatchingServices fakeMatchAll
#define IOIteratorNext fakeNext
#define IOObjectRelease fakeRelease
#define IORegistryEntryCreateCFProperty fakeRead
#define IORegistryEntryGetRegistryEntryID fakeId
#include "../PenSystem.h"

// The pen as the tablet has it, its driver, and another HID device.
static void tablet(void) {
    memset(entries, 0, sizeof entries);
    entries[0] = (Entry){"IOHIDDevice", 0x05ac, 0x0281, "Keyboard", NULL, 0};
    entries[1] = (Entry){"IOHIDDevice", kPenVendor, kPenProductM80p, PEN_NAME, NULL, 0};
    entries[2] = (Entry){"PianoPenReports", 0, 0, NULL, NULL, 0};
    wrongType = false;
}

// The charger's words in the log and in the user's report: what decides why a pen gets no power, and never its address.
static void chargerLine(void) {
    char text[96];
    chargerSays(@{@"StopReason": @"bus", @"LastError": @(-6), @"SupplyErrors": @0, @"I2CErrors": @4, @"BleMacAddress": @"address"}, text);
    CHECK(!strcmp(text, "stop=bus error=-6 chip_answer_ms=none supply_errors=0 bus_errors=4"));
    chargerSays(@{@"StopReason": @"bus", @"LastError": @(-6), @"SupplyErrors": @0, @"I2CErrors": @1, @"ChipAnswerMs": @40}, text);
    CHECK(!strcmp(text, "stop=bus error=-6 chip_answer_ms=40 supply_errors=0 bus_errors=1"));
    chargerSays(@{@"StopReason": @5, @"LastError": @"no number"}, text);
    CHECK(!strcmp(text, "stop=none error=none chip_answer_ms=none supply_errors=none bus_errors=none"));
}

int main(void) {
    @autoreleasepool {
        chargerLine();
        tablet();
        CHECK(penTaken() && held == 0);
        entries[2].class = NULL;
        CHECK(!penTaken() && held == 0);

        NSMutableSet *seen = [NSMutableSet set];
        CHECK(penHid(seen) && seen.count == 1 && held == 0);
        CHECK(penHid(seen) && seen.count == 1 && held == 0);
        entries[1].vendor = 0;                  // by its name, without IDs
        CHECK(penHid([NSMutableSet set]) && held == 0);
        entries[1].name = NULL;
        CHECK(!penHid([NSMutableSet set]) && held == 0);
        tablet();
        entries[1].name = NULL;                 // by its IDs, without a name
        CHECK(penHid([NSMutableSet set]) && held == 0);
        // A pen of the vendor nobody has shown us, without a name: by its report map; a keyboard of the vendor is none.
        entries[1] = (Entry){"IOHIDDevice", kPenVendor, 0x1234, NULL, kProMap, sizeof kProMap};
        CHECK(penHid([NSMutableSet set]) && held == 0);
        entries[1] = (Entry){"IOHIDDevice", kPenVendor, 0x1234, NULL, kKeyboardMap, sizeof kKeyboardMap};
        CHECK(!penHid([NSMutableSet set]) && held == 0);
        entries[1] = (Entry){"IOHIDDevice", kPenVendor, kPenProductP81c, NULL, kProMap, sizeof kProMap};
        CHECK(penHid([NSMutableSet set]) && held == 0);
        CHECK([hex([NSData dataWithBytes:kProMap length:4]) isEqual:@"05010902"]);
        tablet();
        entries[1].name = NULL;
        wrongType = true;
        CHECK(!penHid([NSMutableSet set]) && held == 0);

        NSString *phase = nil;
        CHECK(!readDock(&phase).driver && !penScanned() && held == 0);
        sayRadio();
        sayPen();
        (void)penHostAddress, (void)penAuthorization, (void)penCentral, (void)penAgentClass, (void)penLogDirectory;
        (void)penLogOpen, (void)penLeave;
    }
    printf("pen_system_host: %u checks passed\n", checks);
}
