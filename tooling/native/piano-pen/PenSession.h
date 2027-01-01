// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Origin: https://github.com/yzddmr6/onepluspad-2pro-macos commit 8ba1bacd308cd8c9f370867ffa0f331450a854c4,
// userland/stylus/PenSession.h and what ErhaiPen.m and erhai-pen.c both did with the registry. Adapted for piano: the pens are
// ordinary Bluetooth keyboard-class devices that macOS pairs and connects itself, so the donor's vendor GATT commands have nothing to do
// here; what is left is when the panel may look for the pen, and who the pen is.
#pragma once
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <stdbool.h>
#include "../../../package/PianoTouch/PenKind.h"

#define kPenApp CFSTR("com.unixnu.piano.pen")
#define kPenChoice CFSTR("Scan")   // the user's: absent or true for on

static inline bool penFlag(CFTypeRef value, bool missing) {
    return value && CFGetTypeID(value) == CFBooleanGetTypeID() ? CFBooleanGetValue(value) : missing;
}

static inline bool penProperty(io_service_t service, CFStringRef key) {
    CFTypeRef value = IORegistryEntryCreateCFProperty(service, key, NULL, 0);
    const bool on = penFlag(value, false);
    if (value) CFRelease(value);
    return on;
}

// The touch driver has the numbers of this tablet's panel for a pen: only then it has the property at all (PianoTouch::publishPen).
static inline bool penNumbers(io_service_t touch) {
    CFTypeRef value = IORegistryEntryCreateCFProperty(touch, CFSTR("PianoPenScan"), NULL, 0);
    if (value) CFRelease(value);
    return value;
}

// The product of the pen that REPORTS, a PianoPenReports, has; -1 without one.
static inline int penProduct(io_service_t reports) {
    int product = -1;
    CFTypeRef value = IORegistryEntrySearchCFProperty(reports, kIOServicePlane, CFSTR("ProductID"), NULL,
                                                      kIORegistryIterateRecursively | kIORegistryIterateParents);
    if (value && CFGetTypeID(value) == CFNumberGetTypeID()) CFNumberGetValue(value, kCFNumberIntType, &product);
    if (value) CFRelease(value);
    return product;
}

static inline bool penChosen(void) {
    CFPreferencesAppSynchronize(kPenApp);
    CFTypeRef value = CFPreferencesCopyAppValue(kPenChoice, kPenApp);
    const bool on = penFlag(value, true);
    if (value) CFRelease(value);
    return on;
}

// PianoPenCharger's: the magnets say that the pen lies on the tablet's edge (package/PianoPower/PenCharger), as the stock touch driver is
// told. Not "Attached", which ends with each pause of the coil's supply. False without the charger's driver.
static inline bool penDocked(io_service_t charger) {
    CFTypeRef state = IORegistryEntryCreateCFProperty(charger, CFSTR("PenCharger"), NULL, 0);
    const bool docked = state && CFGetTypeID(state) == CFDictionaryGetTypeID() && penFlag(CFDictionaryGetValue(state, CFSTR("Docked")), false);
    if (state) CFRelease(state);
    return docked;
}

// Tells the touch driver whether it may scan: it does while the pen is also connected. A docked pen never writes, whatever the user chose.
static inline kern_return_t penApply(io_service_t touch, io_service_t charger) {
    return IORegistryEntrySetCFProperty(touch, CFSTR("PianoPenScan"), penChosen() && !penDocked(charger) ? kCFBooleanTrue : kCFBooleanFalse);
}
