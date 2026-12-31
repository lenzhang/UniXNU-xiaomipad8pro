// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// PenSystem.h over a made-up registry: who counts as the pen's HID device and when the driver has taken it, registered or not. No service
// of the host is asked for. Every object handed out must come back.
#import <CoreBluetooth/CoreBluetooth.h>
#import <IOKit/IOKitLib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } ++checks; } while (0)
static unsigned checks;

// An entry's handle is its index + 1, an iterator's is kIterator + its index.
enum { kEntries = 8, kIterator = 100, kIterators = 4 };
typedef struct {
    const char *class;
    int parent;                 // a handle, 0 for none
    bool registered;
    int vendor, product;        // 0: no such property
    const char *name;
} Entry;
static Entry entries[kEntries];
static struct { bool used, stale; int next, root; const char *class; } iterators[kIterators];
static int held, walks, changes;    // CHANGES: how many walks the registry changes under
static bool noIterator, wrongType;

static bool under(int entry, int root) {
    for (int at = entries[entry - 1].parent; at; at = entries[at - 1].parent) if (at == root) return true;
    return false;
}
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
        if (entries[i].class && entries[i].registered && !strcmp(entries[i].class, class)) {
            ++held;
            return (io_service_t)(i + 1);
        }
    return IO_OBJECT_NULL;
}
static io_iterator_t iterate(int root, const char *class) {
    for (int i = 0; i < kIterators; ++i)
        if (!iterators[i].used) {
            iterators[i].used = true;
            iterators[i].stale = false;
            iterators[i].next = 0;
            iterators[i].root = root;
            iterators[i].class = class;
            ++held;
            return (io_iterator_t)(kIterator + i);
        }
    abort();
}
static kern_return_t fakeMatchAll(mach_port_t port, CFDictionaryRef matching, io_iterator_t *out) {
    (void)port;
    CHECK(!strcmp(asked(matching), "IOHIDDevice"));
    *out = iterate(0, "IOHIDDevice");
    return KERN_SUCCESS;
}
static kern_return_t fakeWalk(io_registry_entry_t entry, const io_name_t plane, IOOptionBits options, io_iterator_t *out) {
    CHECK(!strcmp(plane, kIOServicePlane) && options == kIORegistryIterateRecursively);
    if (noIterator) return kIOReturnNoMemory;
    ++walks;
    *out = iterate((int)entry, NULL);
    return KERN_SUCCESS;
}
static io_object_t fakeNext(io_iterator_t handle) {
    const int at = (int)handle - kIterator;
    if (iterators[at].root && changes > 0 && !iterators[at].stale) {
        --changes;
        iterators[at].stale = true;
    }
    if (iterators[at].stale) return IO_OBJECT_NULL;
    while (iterators[at].next < kEntries) {
        const int i = iterators[at].next++;
        if (!entries[i].class) continue;
        const bool wanted = iterators[at].root ? under(i + 1, iterators[at].root)
                                               : entries[i].registered && !strcmp(entries[i].class, iterators[at].class);
        if (!wanted) continue;
        ++held;
        return (io_object_t)(i + 1);
    }
    return IO_OBJECT_NULL;
}
static boolean_t fakeValid(io_iterator_t handle) { return !iterators[handle - kIterator].stale; }
static void fakeReset(io_iterator_t handle) {
    ++walks;
    iterators[handle - kIterator].stale = false;
    iterators[handle - kIterator].next = 0;
}
static boolean_t fakeConforms(io_object_t entry, const io_name_t class) { return !strcmp(entries[entry - 1].class, class); }
static kern_return_t fakeRelease(io_object_t object) {
    CHECK(held > 0);
    --held;
    if (object >= kIterator) iterators[object - kIterator].used = false;
    return KERN_SUCCESS;
}
static CFTypeRef fakeRead(io_registry_entry_t handle, CFStringRef key, CFAllocatorRef a, IOOptionBits o) {
    (void)a, (void)o;
    const Entry entry = entries[handle - 1];
    NSString *name = (__bridge NSString *)key;
    if ([name isEqual:@"VendorID"] && entry.vendor) return wrongType ? CFBridgingRetain(@"0x22") : CFBridgingRetain(@(entry.vendor));
    if ([name isEqual:@"ProductID"] && entry.product) return CFBridgingRetain(@(entry.product));
    if ([name isEqual:@"Product"] && entry.name) return CFBridgingRetain(@(entry.name));
    return NULL;
}
static kern_return_t fakeId(io_registry_entry_t entry, uint64_t *out) {
    *out = 0x1000 + entry;
    return KERN_SUCCESS;
}
#define IOServiceGetMatchingService fakeMatch
#define IOServiceGetMatchingServices fakeMatchAll
#define IORegistryEntryCreateIterator fakeWalk
#define IOIteratorNext fakeNext
#define IOIteratorIsValid fakeValid
#define IOIteratorReset fakeReset
#define IOObjectConformsTo fakeConforms
#define IOObjectRelease fakeRelease
#define IORegistryEntryCreateCFProperty fakeRead
#define IORegistryEntryGetRegistryEntryID fakeId
#include "../PenSystem.h"

// The pen as the tablet has it: device 1, its interface 2, the driver 3. Another HID device 4 with an interface 5.
static void tablet(void) {
    memset(entries, 0, sizeof entries);
    entries[0] = (Entry){"IOHIDDevice", 0, true, kPenVendor, kPenProduct, PEN_NAME};
    entries[1] = (Entry){"IOHIDInterface", 1, true, 0, 0, NULL};
    entries[2] = (Entry){"PianoPenReports", 2, false, 0, 0, NULL};
    entries[3] = (Entry){"IOHIDDevice", 0, true, 0x05ac, 0x0281, "Keyboard"};
    entries[4] = (Entry){"IOHIDInterface", 4, true, 0, 0, NULL};
    walks = changes = 0;
    noIterator = wrongType = false;
}
static bool takes(void) {
    const bool taken = penTaken();
    CHECK(held == 0);
    return taken;
}

int main(void) {
    @autoreleasepool {
        tablet();
        CHECK(takes() && walks == 1);           // v1.3.2: started, not registered; the keyboard is not walked
        entries[2].registered = true;
        walks = 0;
        CHECK(takes() && !walks);               // registered: matching is enough

        tablet();
        entries[2].class = NULL;
        CHECK(!takes());                        // a HID device without the driver
        tablet();
        entries[2].parent = 5;
        CHECK(!takes());                        // under another device
        tablet();
        entries[0].class = NULL;
        CHECK(!takes() && !walks);              // no pen at all
        tablet();
        entries[0].product = 0x4d81;
        CHECK(!takes() && !walks);              // a pen of that name the driver does not take
        tablet();
        wrongType = true;
        CHECK(!takes() && !walks);
        tablet();
        noIterator = true;
        CHECK(!takes());
        tablet();
        changes = 2;
        CHECK(takes() && walks == 3);           // the registry changed under two walks
        tablet();
        changes = 100;
        CHECK(!takes() && walks <= 4);          // and under all of them: the next tick asks again

        tablet();
        NSMutableSet *seen = [NSMutableSet set];
        CHECK(penHid(seen) && seen.count == 1 && held == 0);
        CHECK(penHid(seen) && seen.count == 1 && held == 0);
        entries[0].vendor = 0;                  // by its name, without IDs
        CHECK(penHid([NSMutableSet set]) && held == 0);
        entries[0].name = NULL;
        CHECK(!penHid([NSMutableSet set]) && held == 0);

        NSString *phase = nil;
        CHECK(!readDock(&phase).driver && !penScanned() && held == 0);
        sayRadio();
        (void)penAuthorization, (void)penCanAsk, (void)penCentral, (void)penAgentClass, (void)penLogDirectory;
        (void)penLogOpen, (void)penLeave;
    }
    printf("pen_system_host: %u checks passed\n", checks);
}
