// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
// Origin: yzddmr6/onepluspad-2pro-macos userland/panel-rate/erhai-panel-rate.c, 00d408a6f5abbe0b86a834854471387dba3e5d9d.
//
// The built-in panel's refresh rate where nobody has chosen one. macOS keeps a choice per combination of displays in
// com.apple.windowserver.displays and starts a new combination at the panel's highest rate, whatever the driver prefers. This agent
// starts it at the rate taken last, 120 Hz where none was. A combination somebody has set, in System Settings or in Piano Monitor, is
// macOS's own business and is left alone.
// A rate the panel refused (PianoRefreshRefused) is not left standing in macOS: it goes back to the one the panel runs.
// PianoHelper starts it in each desktop session (tooling/userland/startup-jobs/tasks.h).
#include <ColorSync/ColorSync.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <IOKit/IOKitLib.h>
#include <stdlib.h>

#define OWN CFSTR("com.unixnu.piano-panel-rate")
#define LAST_RATE CFSTR("PreferredRefreshRate")

// The rate chosen last, wherever it was chosen: where a combination of displays not met before starts.
static double lastRate(double fallback)
{
    double rate = 0;
    CFPropertyListRef v = CFPreferencesCopyAppValue(LAST_RATE, OWN);
    if (v && CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue(v, kCFNumberDoubleType, &rate);
    if (v) CFRelease(v);
    return rate >= 30 && rate <= 240 ? rate : fallback;
}

static void noteRate(double rate)
{
    const int hz = (int)(rate + 0.5);
    if (hz == (int)(lastRate(0) + 0.5)) return;
    CFNumberRef n = CFNumberCreate(NULL, kCFNumberIntType, &hz);
    CFPreferencesSetAppValue(LAST_RATE, n, OWN);
    CFPreferencesAppSynchronize(OWN);
    CFRelease(n);
}

static int byName(const void *a, const void *b)
{
    return (int)CFStringCompare(*(const CFStringRef *)a, *(const CFStringRef *)b, 0);
}

static CFStringRef copyJoined(CFStringRef *names, uint32_t n)
{
    qsort(names, n, sizeof names[0], byName);
    CFMutableStringRef all = CFStringCreateMutable(NULL, 0);
    for (uint32_t i = 0; i < n; ++i) CFStringAppend(all, names[i]);
    return all;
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
    CFStringRef all = copyJoined(names, n);
    for (uint32_t i = 0; i < n; ++i) CFRelease(names[i]);
    return all;
}

static CFTypeRef member(CFTypeRef of, CFStringRef key, CFTypeID type)
{
    CFTypeRef v = of && CFGetTypeID(of) == CFDictionaryGetTypeID() ? CFDictionaryGetValue(of, key) : NULL;
    return v && CFGetTypeID(v) == type ? v : NULL;
}

// Whether macOS holds a choice for these displays that it did not make itself. WindowServer marks a configuration of its own making with
// DefaultConfigVersion; the first change through the display API, which System Settings and Piano Monitor use, takes the mark away
// (SkyLight's configuration_engine::apply_command [binary, 26C91]).
static bool chosen(CFStringRef displays)
{
    const CFStringRef store = CFSTR("com.apple.windowserver.displays");
    CFPreferencesSynchronize(store, kCFPreferencesCurrentUser, kCFPreferencesCurrentHost);
    CFPropertyListRef sets = CFPreferencesCopyValue(CFSTR("DisplaySets"), store, kCFPreferencesCurrentUser, kCFPreferencesCurrentHost);
    CFArrayRef configs = member(sets, CFSTR("Configs"), CFArrayGetTypeID());
    bool found = false;
    for (CFIndex i = 0; configs && !found && i < CFArrayGetCount(configs); ++i) {
        CFTypeRef config = CFArrayGetValueAtIndex(configs, i);
        CFArrayRef list = member(config, CFSTR("DisplayConfig"), CFArrayGetTypeID());
        CFStringRef names[16];
        const CFIndex n = list ? CFArrayGetCount(list) : 0;
        if (n > 16 || member(config, CFSTR("DefaultConfigVersion"), CFNumberGetTypeID())) continue;
        CFIndex k = 0;
        while (k < n && (names[k] = member(CFArrayGetValueAtIndex(list, k), CFSTR("UUID"), CFStringGetTypeID()))) ++k;
        if (!n || k < n) continue;
        CFStringRef these = copyJoined(names, (uint32_t)n);
        found = CFEqual(these, displays);
        CFRelease(these);
    }
    if (sets) CFRelease(sets);
    return found;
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

// The same size at this rate, kept by macOS as a choice in System Settings is.
static void setRate(CGDirectDisplayID panel, CGDisplayModeRef now, double rate)
{
    const void *key = kCGDisplayShowDuplicateLowResolutionModes, *yes = kCFBooleanTrue;
    CFDictionaryRef options =
        CFDictionaryCreate(NULL, &key, &yes, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFArrayRef modes = CGDisplayCopyAllDisplayModes(panel, options);
    CFRelease(options);
    if (!modes) return;
    bool done = isRate(now, rate);
    for (CFIndex i = 0; i < CFArrayGetCount(modes) && !done; ++i) {
        CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
        CGDisplayConfigRef config;
        if (!isRate(m, rate) || CGDisplayModeGetWidth(m) != CGDisplayModeGetWidth(now) ||
            CGDisplayModeGetPixelWidth(m) != CGDisplayModeGetPixelWidth(now) ||
            CGDisplayModeGetPixelHeight(m) != CGDisplayModeGetPixelHeight(now))
            continue;
        if (CGBeginDisplayConfiguration(&config)) continue;
        if (CGConfigureDisplayWithDisplayMode(config, panel, m, NULL)) CGCancelDisplayConfiguration(config);
        else done = !CGCompleteDisplayConfiguration(config, kCGConfigurePermanently);
    }
    CFRelease(modes);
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
        setRate(panel, now, kept);   // its own change comes back through changed()
        CGDisplayModeRelease(now);
        now = NULL;
    }
    if (now) {
        if (chosen(displays)) {
            noteRate(CGDisplayModeGetRefreshRate(now));
        } else {
            setRate(panel, now, lastRate(120));
        }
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
    CFRunLoopTimerRef timer = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent() + 1, 1e10, 0, 0, settled, NULL);
    CFRunLoopAddTimer(CFRunLoopGetMain(), timer, kCFRunLoopDefaultMode);
    if (CGDisplayRegisterReconfigurationCallback(changed, timer)) return 1;
    CFRunLoopRun();
    return 0;
}
