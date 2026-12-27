// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
// Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4
// userland/panel-rate/erhai-panel-rate.c and userland/stylus/PenSession.h.
// Piano's built-in pen supplies Digitizer/In Range, including hover. The
// connection keeps the selected timing steady even over a still picture.
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/hid/IOHIDManager.h>
#include <IOKit/hid/IOHIDUsageTables.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct { double selected, temporary; } Conflict;
// No NT36532E panel rate has shown lost pen input on Piano. The scan
// code in a type-29 packet is not evidence about a panel mode.
static const Conflict piano[] = {{0, 0}};  // end of list

typedef struct {
    const Conflict *rates;
    IOHIDDeviceRef device;
    IOHIDElementRef range;
    io_connect_t hold;
    bool near, lowered;
} Session;

static bool isRate(CGDisplayModeRef mode, double rate)
{
    const double d = CGDisplayModeGetRefreshRate(mode) - rate;
    return d > -1 && d < 1;
}

// The same size at another rate.
static bool setRate(CGDirectDisplayID panel, CGDisplayModeRef now, double rate)
{
    if (isRate(now, rate)) return true;
    const void *key = kCGDisplayShowDuplicateLowResolutionModes, *yes = kCFBooleanTrue;
    CFDictionaryRef options =
        CFDictionaryCreate(NULL, &key, &yes, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFArrayRef modes = CGDisplayCopyAllDisplayModes(panel, options);
    if (options) CFRelease(options);
    if (!modes) return false;
    bool done = false;
    for (CFIndex i = 0; i < CFArrayGetCount(modes) && !done; ++i) {
        CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
        CGDisplayConfigRef config;
        if (!isRate(m, rate) || CGDisplayModeGetWidth(m) != CGDisplayModeGetWidth(now) ||
            CGDisplayModeGetHeight(m) != CGDisplayModeGetHeight(now) ||
            CGDisplayModeGetPixelWidth(m) != CGDisplayModeGetPixelWidth(now) ||
            CGDisplayModeGetPixelHeight(m) != CGDisplayModeGetPixelHeight(now) || CGBeginDisplayConfiguration(&config))
            continue;
        if (CGConfigureDisplayWithDisplayMode(config, panel, m, NULL)) CGCancelDisplayConfiguration(config);
        else done = !CGCompleteDisplayConfiguration(config, kCGConfigureForAppOnly);
    }
    CFRelease(modes);
    return done;
}

static CGDirectDisplayID panelID(void)
{
    uint32_t count;
    if (CGGetOnlineDisplayList(0, NULL, &count) || !count) return 0;
    CGDirectDisplayID *ids = calloc(count, sizeof(*ids)), panel = 0;
    if (ids && !CGGetOnlineDisplayList(count, ids, &count)) {
        for (uint32_t i = 0; i < count; ++i)
            if (CGDisplayIsBuiltin(ids[i])) { panel = ids[i]; break; }
    }
    free(ids);
    return panel;
}

// Never save a rate ourselves. System Settings can replace the user's
// choice while the hold is active. Only unwind our own app-only change.
static void refresh(Session *s)
{
    if (!s->near) {
        if (s->lowered) CGRestorePermanentDisplayConfiguration();
        s->lowered = false;
        if (s->hold) IOServiceClose(s->hold);
        s->hold = IO_OBJECT_NULL;
        return;
    }
    if (!s->hold) {
        io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoDpu"));
        if (!service) return;
        io_connect_t client;
        IOReturn rc = IOServiceOpen(service, mach_task_self(), 0x70656e72, &client);  // 'penr'
        IOObjectRelease(service);
        if (rc) {
            fprintf(stderr, "piano-pen-rate: open failed (%#x)\n", rc);
            return;
        }
        s->hold = client;
    }
    if (!s->rates->selected) return;
    CGDirectDisplayID panel = panelID();
    CGDisplayModeRef now = panel ? CGDisplayCopyDisplayMode(panel) : NULL;
    if (!now) {
        if (s->lowered) CGRestorePermanentDisplayConfiguration();
        s->lowered = false;
        return;
    }
    for (const Conflict *r = s->rates; r->selected; ++r) {
        if (!isRate(now, r->selected)) continue;
        if (setRate(panel, now, r->temporary)) s->lowered = true;
        else fprintf(stderr, "piano-pen-rate: temporary mode unavailable\n");
        break;
    }
    CGDisplayModeRelease(now);
}

static void rangeChanged(void *context, IOReturn result, void *sender, IOHIDValueRef value)
{
    (void)sender;
    Session *s = context;
    if (result || !value || IOHIDValueGetElement(value) != s->range) return;
    bool near = IOHIDValueGetIntegerValue(value) != 0;
    if (near == s->near) return;
    s->near = near;
    refresh(s);
}

static void sampleRange(Session *s)
{
    IOHIDValueRef value;
    // A display reconfiguration can outlive the HID read on wake. A
    // failed read is not a range exit. Removal explicitly ends the hold.
    if (s->device && s->range && !IOHIDDeviceGetValue(s->device, s->range, &value) && value)
        s->near = IOHIDValueGetIntegerValue(value) != 0;
    refresh(s);
}

static void removed(void *context, IOReturn result, void *sender, IOHIDDeviceRef device)
{
    (void)sender;
    (void)result;
    Session *s = context;
    if (device != s->device) return;
    if (s->range) CFRelease(s->range);
    s->range = NULL;
    s->device = NULL;
    s->near = false;
    refresh(s);
}

static void matched(void *context, IOReturn result, void *sender, IOHIDDeviceRef device)
{
    Session *s = context;
    if (result) return;
    CFArrayRef elements = IOHIDDeviceCopyMatchingElements(device, NULL, kIOHIDOptionsTypeNone);
    if (!elements) return;
    for (CFIndex i = 0; i < CFArrayGetCount(elements); ++i) {
        IOHIDElementRef e = (IOHIDElementRef)CFArrayGetValueAtIndex(elements, i);
        if (IOHIDElementGetUsagePage(e) != kHIDPage_Digitizer || IOHIDElementGetUsage(e) != kHIDUsage_Dig_InRange) continue;
        if (s->device) removed(s, 0, sender, s->device);
        s->device = device;
        s->range = (IOHIDElementRef)CFRetain(e);
        sampleRange(s);
        break;
    }
    CFRelease(elements);
}

static void settled(CFRunLoopTimerRef timer, void *context)
{
    (void)timer;
    sampleRange(context);
}

// macOS tells a reconfiguration display by display and in more than one step: a second after the last word it is over.
static void changed(CGDirectDisplayID display, CGDisplayChangeSummaryFlags flags, void *timer)
{
    (void)display;
    (void)flags;
    CFRunLoopTimerSetNextFireDate(timer, CFAbsoluteTimeGetCurrent() + 1);
}

static CFDictionaryRef matching(CFStringRef pageKey, CFStringRef usageKey, int usage, bool builtin)
{
    int page = kHIDPage_Digitizer;
    CFNumberRef p = CFNumberCreate(NULL, kCFNumberIntType, &page);
    CFNumberRef u = CFNumberCreate(NULL, kCFNumberIntType, &usage);
    const void *keys[] = {pageKey, usageKey, CFSTR(kIOHIDBuiltInKey)};
    const void *values[] = {p, u, kCFBooleanTrue};
    CFDictionaryRef match = CFDictionaryCreate(NULL, keys, values, builtin ? 3 : 2,
                                              &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFRelease(p);
    CFRelease(u);
    return match;
}

int main(void)
{
    Session s = {.rates = piano};
    IOHIDManagerRef manager = IOHIDManagerCreate(NULL, kIOHIDOptionsTypeNone);
    if (!manager) return 1;
    CFDictionaryRef pens = matching(CFSTR(kIOHIDDeviceUsagePageKey), CFSTR(kIOHIDDeviceUsageKey), kHIDUsage_Dig_Pen, true);
    CFDictionaryRef range = matching(CFSTR(kIOHIDElementUsagePageKey), CFSTR(kIOHIDElementUsageKey), kHIDUsage_Dig_InRange, false);
    IOHIDManagerSetDeviceMatching(manager, pens);
    IOHIDManagerSetInputValueMatching(manager, range);
    CFRelease(pens);
    CFRelease(range);
    IOHIDManagerRegisterDeviceMatchingCallback(manager, matched, &s);
    IOHIDManagerRegisterDeviceRemovalCallback(manager, removed, &s);
    IOHIDManagerRegisterInputValueCallback(manager, rangeChanged, &s);
    CFRunLoopRef loop = CFRunLoopGetMain();
    IOHIDManagerScheduleWithRunLoop(manager, loop, kCFRunLoopDefaultMode);
    int status = 1;
    if (!IOHIDManagerOpen(manager, kIOHIDOptionsTypeNone)) {
        CFRunLoopTimerContext context = {.info = &s};
        // Same reconfiguration settle interval and distant repeat as erhai-panel-rate.
        CFRunLoopTimerRef timer = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent() + 1, 1e10, 0, 0, settled, &context);
        if (timer && !CGDisplayRegisterReconfigurationCallback(changed, timer)) {
            CFRunLoopAddTimer(loop, timer, kCFRunLoopDefaultMode);
            CFRunLoopRun();
            CGDisplayRemoveReconfigurationCallback(changed, timer);
            CFRunLoopTimerInvalidate(timer);
            status = 0;
        }
        if (timer) CFRelease(timer);
        IOHIDManagerClose(manager, kIOHIDOptionsTypeNone);
    }
    IOHIDManagerUnscheduleFromRunLoop(manager, loop, kCFRunLoopDefaultMode);
    removed(&s, 0, NULL, s.device);
    CFRelease(manager);
    return status;
}
