// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
// Origin: yzddmr6/onepluspad-2pro-macos userland/panel-rate/erhai-panel-rate.c, 00d408a6f5abbe0b86a834854471387dba3e5d9d.
//
// The built-in panel's refresh rate where macOS has no choice of the user's to go by. macOS keeps a choice per combination of displays
// and starts a new one at the panel's highest rate, whatever the driver prefers. This agent starts it at 120 Hz (or the rate picked in Piano Monitor), or at the rate the
// panel had when a display came or went. What the user then picks in System Settings stays theirs: each combination is touched once.
// A rate the panel refused (PianoRefreshRefused) is not left standing in macOS: it goes back to the one the panel runs.
// PianoHelper starts it in each desktop session (tooling/userland/startup-jobs/tasks.h).
#include <ColorSync/ColorSync.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <IOKit/IOKitLib.h>
#include <stdlib.h>

// Not DisplaysSeen: the releases that offered 120 Hz alone filled that one without anybody having chosen a rate.
#define SEEN CFSTR("DisplaysWithRate")
#define PREFERRED_RATE CFSTR("PreferredRefreshRate")
#define MONITOR_RATE_DOMAIN CFSTR("com.unixnu.piano-panel-rate")
static double gRate = 120;

static double loadPreferredRate(double fallback)
{
    double picked = fallback;
    const CFStringRef domains[2] = { MONITOR_RATE_DOMAIN, kCFPreferencesCurrentApplication };
    for (int i = 0; i < 2; ++i) {
        CFPropertyListRef val = CFPreferencesCopyAppValue(PREFERRED_RATE, domains[i]);
        if (val) {
            double num = 0;
            if (CFGetTypeID(val) == CFNumberGetTypeID() &&
                CFNumberGetValue((CFNumberRef)val, kCFNumberDoubleType, &num) &&
                num >= 30 && num <= 240) {
                picked = num;
                CFRelease(val);
                break;
            }
            CFRelease(val);
        }
    }
    return picked;
}

static int byName(const void *a, const void *b)
{
    return (int)CFStringCompare(*(const CFStringRef *)a, *(const CFStringRef *)b, 0);
}

// The online displays' UUIDs in one string, and the built-in one among them (0: none).
static CFStringRef copyDisplays(CGDirectDisplayID *panel)
{
    CGDirectDisplayID ids[16];
    CFStringRef names[16];
    uint32_t count = 0, n = 0;
    *panel = 0;
    if (CGGetOnlineDisplayList(16, ids, &count)) return NULL;
    for (uint32_t i = 0; i < count; ++i) {
        CFUUIDRef uuid = CGDisplayCreateUUIDFromDisplayID(ids[i]);
        if (CGDisplayIsBuiltin(ids[i])) *panel = ids[i];
        if (!uuid) continue;
        names[n++] = CFUUIDCreateString(NULL, uuid);
        CFRelease(uuid);
    }
    qsort(names, n, sizeof names[0], byName);
    CFMutableStringRef all = CFStringCreateMutable(NULL, 0);
    for (uint32_t i = 0; i < n; ++i) {
        CFStringAppend(all, names[i]);
        CFRelease(names[i]);
    }
    return all;
}

static bool isRate(CGDisplayModeRef mode, double rate)
{
    const double d = CGDisplayModeGetRefreshRate(mode) - rate;
    return d > -1 && d < 1;
}

// The rate NativeGopDisplay kept on the panel because it could not take the one asked last (0: it took it).
static double keptRate(void)
{
    double kept = 0;
    io_iterator_t it;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("NativeGopDisplay"), &it)) return 0;
    for (io_service_t s; (s = IOIteratorNext(it)); IOObjectRelease(s)) {
        double value[2] = {0, 0};
        const CFStringRef names[2] = {CFSTR("PianoRefreshRefused"), CFSTR("PianoRefreshHz")};
        for (int i = 0; i < 2; ++i) {
            CFTypeRef v = IORegistryEntryCreateCFProperty(s, names[i], NULL, 0);
            if (!v) continue;
            if (CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue(v, kCFNumberDoubleType, &value[i]);
            CFRelease(v);
        }
        if (value[0] > 0) kept = value[1];
    }
    IOObjectRelease(it);
    return kept;
}

// The same size at gRate, kept by macOS as a choice in System Settings is. False also where the size has no second rate: nothing chosen.
static bool setRate(CGDirectDisplayID panel, CGDisplayModeRef now)
{
    const void *key = kCGDisplayShowDuplicateLowResolutionModes, *yes = kCFBooleanTrue;
    CFDictionaryRef options =
        CFDictionaryCreate(NULL, &key, &yes, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFArrayRef modes = CGDisplayCopyAllDisplayModes(panel, options);
    CFRelease(options);
    if (!modes) return false;
    bool done = false;
    const bool there = isRate(now, gRate);
    for (CFIndex i = 0; i < CFArrayGetCount(modes) && !done; ++i) {
        CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
        CGDisplayConfigRef config;
        if (isRate(m, gRate) == there || CGDisplayModeGetWidth(m) != CGDisplayModeGetWidth(now) ||
            CGDisplayModeGetPixelWidth(m) != CGDisplayModeGetPixelWidth(now) ||
            CGDisplayModeGetPixelHeight(m) != CGDisplayModeGetPixelHeight(now))
            continue;
        if (there) {
            done = true;
            break;
        }
        if (CGBeginDisplayConfiguration(&config)) continue;
        if (CGConfigureDisplayWithDisplayMode(config, panel, m, NULL)) CGCancelDisplayConfiguration(config);
        else done = !CGCompleteDisplayConfiguration(config, kCGConfigurePermanently);
    }
    CFRelease(modes);
    return done;
}

static void settled(CFRunLoopTimerRef timer, void *context)
{
    (void)timer;
    (void)context;
    CGDirectDisplayID panel;
    CFStringRef displays = copyDisplays(&panel);
    CGDisplayModeRef now = displays && panel ? CGDisplayCopyDisplayMode(panel) : NULL;
    const double kept = now ? keptRate() : 0;
    if (kept && !isRate(now, kept)) {
        gRate = kept;
        setRate(panel, now);   // its own change comes back through changed()
        CGDisplayModeRelease(now);
        now = NULL;
    }
    if (now) {
        CFPropertyListRef old = CFPreferencesCopyAppValue(SEEN, kCFPreferencesCurrentApplication);
        CFMutableArrayRef seen = old && CFGetTypeID(old) == CFArrayGetTypeID() ? CFArrayCreateMutableCopy(NULL, 0, old)
                                                                              : CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
        if (CFArrayContainsValue(seen, CFRangeMake(0, CFArrayGetCount(seen)), displays)) {
            gRate = CGDisplayModeGetRefreshRate(now);
        } else if (setRate(panel, now)) {
            CFArrayAppendValue(seen, displays);
            CFPreferencesSetAppValue(SEEN, seen, kCFPreferencesCurrentApplication);
            CFPreferencesAppSynchronize(kCFPreferencesCurrentApplication);
        }
        CFRelease(seen);
        if (old) CFRelease(old);
        CGDisplayModeRelease(now);
    }
    if (displays) CFRelease(displays);
}

// macOS tells a reconfiguration display by display and in more than one step: a second after the last word it is over.
static void changed(CGDirectDisplayID display, CGDisplayChangeSummaryFlags flags, void *timer)
{
    (void)display;
    (void)flags;
    CFRunLoopTimerSetNextFireDate(timer, CFAbsoluteTimeGetCurrent() + 1);
}

int main(void)
{
    gRate = loadPreferredRate(gRate);   // the start only: from here the rate follows the panel, whoever changed it last
    CFRunLoopTimerRef timer = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent() + 1, 1e10, 0, 0, settled, NULL);
    CFRunLoopAddTimer(CFRunLoopGetMain(), timer, kCFRunLoopDefaultMode);
    if (CGDisplayRegisterReconfigurationCallback(changed, timer)) return 1;
    CFRunLoopRun();
    return 0;
}
