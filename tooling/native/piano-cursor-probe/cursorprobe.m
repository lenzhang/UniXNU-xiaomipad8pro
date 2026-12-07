// SPDX-License-Identifier: GPL-2.0-or-later
//
// cursorprobe: read-only answers for the hardware-cursor gate of the NativeGopDisplay panel (macOS 27). It is the cursor
// fix's tablet read-back: what decides which cursor path QuartzCore and SkyLight take, printed from one process.
//
//   cursorprobe          no arguments; root is not required; it opens no window and changes nothing
//
//   MobileGestalt  IsVirtualDevice: the branch the AppleDisplay constructor takes (a virtual device reads CursorPlane, real
//                  silicon reads IOMFBSupportsGPLite), then ChipID with the two gates of the SCL cursor beside it. The panel
//                  fails the chip gate by design: the fix is the published key, not the identity.
//   provider       the NativeGopDisplay service's published cursor keys, read from the IOKit registry (no user client opened).
//   SkyLight       this process's copy of the cursor state and whether it has a WindowServer connection. Without one the two
//                  answers are the library's defaults, not the display's state.
// The AppleDisplay cursor mode itself (WindowServer's mode word: 2 software, 5 the dedicated cursor plane) is not reachable
// from another process. Its evidence is the driver's log: `swap layers 0x2 first seen`, then `layer 1: WxH 'BGRA' at (x, y)`,
// then plane_moves rising while the pointer moves.

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef CFTypeRef (*CopyAnswer)(CFStringRef);
typedef CFStringRef (*StringAnswer)(CFStringRef);
typedef int64_t (*SInt64Answer)(CFStringRef);
typedef bool (*DeviceOneOfType)(const void *, ...);   // QuartzCore's call shape: further entries by pointer, a null ends the list
typedef int (*ConnectionID)(void);
typedef int (*CursorState)(void);

static void print(CFTypeRef value)
{
    if (!value) {
        puts("(not published)");
        return;
    }
    CFTypeID type = CFGetTypeID(value);
    if (type == CFBooleanGetTypeID()) {
        puts(CFBooleanGetValue(value) ? "Yes" : "No");
        return;
    }
    CFStringRef text = type == CFStringGetTypeID() ? (CFStringRef)CFRetain(value) : CFCopyDescription(value);
    char buffer[512];
    if (text && CFStringGetCString(text, buffer, sizeof buffer, kCFStringEncodingUTF8))
        puts(buffer);
    else
        puts("(not text)");
    if (text)
        CFRelease(text);
}

// The answers of one key through whichever getters the library exports (MGCopyAnswer's result is this process's to release).
static void answer(CopyAnswer copy, StringAnswer string, CFStringRef key)
{
    if (copy) {
        CFTypeRef value = copy(key);
        print(value);
        if (value)
            CFRelease(value);
    } else if (string) {
        print(string(key));
    } else {
        puts("(MobileGestalt exports no answer getter)");
    }
}

static void mobileGestalt(void)
{
    void *library = dlopen("/usr/lib/libMobileGestalt.dylib", RTLD_LAZY | RTLD_LOCAL);
    if (!library) {
        printf("MobileGestalt: not loadable (%s)\n", dlerror());
        return;
    }
    CopyAnswer copy = dlsym(library, "MGCopyAnswer");
    StringAnswer string = dlsym(library, "MGGetStringAnswer");
    SInt64Answer integer = dlsym(library, "MGGetSInt64Answer");
    DeviceOneOfType oneOf = dlsym(library, "MGIsDeviceOneOfType");
    printf("IsVirtualDevice: ");
    answer(copy, string, CFSTR("IsVirtualDevice"));
    printf("ProductType: ");
    answer(copy, string, CFSTR("ProductType"));
    if (!integer) {
        puts("ChipID: (MobileGestalt exports no integer getter)");
    } else {
        const int64_t chip = integer(CFSTR("ChipID"));
        // QuartzCore 27.3 ___CADeviceSupportsSCLCursor_block_invoke (0x18e12bc98): (ChipID | 0x20) == 0x8160, then the allowlist
        // entry its __TEXT.__const holds, a second all-zero entry by pointer on the stack and a null that ends the list. The same
        // call here: MGIsDeviceOneOfType reads its further entries from the caller's stack, so it must not be called bare.
        struct Entry { uint64_t a, b; uint32_t c; };
        const struct Entry allow = {0x0e000003d65ededfull, 0x5a0000046a55d1cdull, 0x079ecf7bu}, none = {0, 0, 0};
        const bool chipGate = (chip | 0x20) == 0x8160;
        const bool deviceGate = oneOf && oneOf(&allow, &none, (const void *)NULL);
        printf("ChipID: 0x%llx\n", (unsigned long long)chip);
        printf("SCL cursor gates: chip %s, device type %s (the panel is expected to fail both: its cursor is not the SCL path)\n",
               chipGate ? "pass" : "fail", oneOf ? (deviceGate ? "pass" : "fail") : "(no MGIsDeviceOneOfType)");
    }
}

// One published value of the service as the registry holds it.
static void property(CFDictionaryRef properties, CFStringRef key)
{
    CFTypeRef value = CFDictionaryGetValue(properties, key);
    char name[64];
    CFStringGetCString(key, name, sizeof name, kCFStringEncodingUTF8);
    printf("  %s: ", name);
    print(value);
}

static void provider(void)
{
    CFMutableDictionaryRef matching = IOServiceMatching("NativeGopDisplay");
    io_iterator_t services;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, matching, &services) != KERN_SUCCESS) {   // consumes matching
        puts("provider: no IOKit access");
        return;
    }
    io_service_t service;
    unsigned count = 0;
    while ((service = IOIteratorNext(services)) != IO_OBJECT_NULL) {
        CFMutableDictionaryRef properties = NULL;
        const kern_return_t status = IORegistryEntryCreateCFProperties(service, &properties, kCFAllocatorDefault, kNilOptions);
        IOObjectRelease(service);
        if (status != KERN_SUCCESS || !properties)
            continue;
        CFTypeRef external = CFDictionaryGetValue(properties, CFSTR("external"));
        printf("provider NativeGopDisplay #%u (external %s):\n", ++count,
               external && CFBooleanGetValue(external) ? "yes" : "no");
        property(properties, CFSTR("IOMFBSupportsGPLite"));
        property(properties, CFSTR("IOMFBRGBSupportsCursorOnSCLregionKey"));
        property(properties, CFSTR("IOMFBNumLayers"));   // the dictionary: MaxNumLayers
        CFRelease(properties);
    }
    IOObjectRelease(services);
    if (!count)
        puts("provider: no NativeGopDisplay service");
}

static void skyLight(void)
{
    void *library = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY | RTLD_LOCAL);
    if (!library) {
        printf("SkyLight: not loadable (%s)\n", dlerror());
        return;
    }
    ConnectionID connection = dlsym(library, "SLSMainConnectionID");
    CursorState hardware = dlsym(library, "SLSHardwareCursorActive");
    CursorState drawn = dlsym(library, "SLCursorIsDrawnInFramebuffer");
    const int cid = connection ? connection() : -1;
    printf("WindowServer connection: %d%s\n", cid, cid > 0 ? "" : " (none: the two lines below are SkyLight's defaults)");
    printf("SLSHardwareCursorActive (this process's copy): %d\n", hardware ? hardware() : -1);
    printf("SLCursorIsDrawnInFramebuffer (this process's copy): %d\n", drawn ? drawn() : -1);
}

int main(void)
{
    mobileGestalt();
    provider();
    skyLight();
    puts("AppleDisplay cursor mode (WindowServer's own mode word, 2 software / 5 dedicated cursor plane): not reachable from "
         "another process; read the driver's log (swap layers 0x2, layer 1, plane_moves)");
    return 0;
}
