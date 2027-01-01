// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
// Origin: yzddmr6/onepluspad-2pro-macos userland/panel-rate/erhai-panel-rate.c, 00d408a6f5abbe0b86a834854471387dba3e5d9d, and the pen's
// rate of b72876d1bfd75c59c6f1eef31f7c83d7c3530713.
//
// The built-in panel's refresh rate where nobody has chosen one. macOS keeps a choice per combination of displays in
// com.apple.windowserver.displays and starts a new combination at the panel's highest rate, whatever the driver prefers. This agent
// starts it at the rate taken last, 120 Hz where none was. A combination somebody has set, in System Settings or in Piano Monitor, is
// macOS's own business and is left alone.
// A rate the panel refused (PianoRefreshRefused) is not left standing in macOS: it goes back to the one the panel runs.
// At 144 Hz the touch controller sends nothing of the pen (public issue 37) and has no command for it. The stock touch driver tells the
// system's compositor when a connected pen is off its charger; here 144 Hz becomes 120 Hz for that time. The change is this program's
// own, never saved: macOS keeps the user's rate, and takes it back by itself if this program ends.
// A desktop of another size goes through the display core's scaler, whose clock carries fewer rows at 144 Hz than at 120; what it does not
// carry the CPU composes, about 25 pictures a second. A size too tall for the rate chosen gets the highest one that carries it. This is
// saved, so that the login window and the next start have it too; the rate chosen is noted here and comes back with a size that carries
// it. PianoDpu says how many rows each rate carries: no size and no rate is known here. Pen and size hold together: 144 Hz needs both gone.
// In Low Power Mode the panel runs at 60 Hz at most, as a MacBook's does: an app that draws at every refresh then draws half as often. This
// too is the program's own and never saved.
// PianoHelper starts it in each desktop session (tooling/userland/startup-jobs/tasks.h).
#include <ColorSync/ColorSync.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <math.h>
#include <notify.h>
#include <stdlib.h>
#include "../piano-pen/PenSession.h"

#define OWN CFSTR("com.unixnu.piano-panel-rate")
#define LAST_RATE CFSTR("PreferredRefreshRate")
#define RATE_SETTLED "com.unixnu.piano-panel-rate.changed"   // Piano Monitor reads the rate and why again
#define PEN_RATE 120   // 144 Hz is the one rate above it
#define SAVER_RATE 60
#define SAVER "com.apple.system.lowpowermode"   // powerd's; its state is 1 in Low Power Mode

static io_service_t touch, charger, dpu;
static io_connect_t hold;   // while open, PianoDpu keeps the panel at its rate over a still picture too
static CFRunLoopTimerRef look;
static int saver = NOTIFY_TOKEN_INVALID;
static double lowered;      // the panel is at this rate for the pen or Low Power Mode (0: it is not)
static bool unwilling;      // the panel refused a rate: none is asked for until the size, the displays or that limit change
// The last look: these displays, this size, the most the pen and Low Power Mode allow, and the rate it found or set.
static struct { CFStringRef displays; size_t rows; double most, rate; } last;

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

static bool isRate(CGDisplayModeRef mode, double rate)
{
    const double d = CGDisplayModeGetRefreshRate(mode) - rate;
    return d > -1 && d < 1;
}

static double number(CFTypeRef v)
{
    double d = 0;
    if (v && CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue(v, kCFNumberDoubleType, &d);
    return d;
}

// Whether the panel shows something else than macOS keeps for it: a program changed the mode for as long as it runs, as a game does.
// Width and height together: a turned display swaps them.
static bool passing(CFTypeRef kept, CGDisplayModeRef now)
{
    CFTypeRef info = member(kept, CFSTR("CurrentInfo"), CFDictionaryGetTypeID());
    const double wide = number(member(info, CFSTR("Wide"), CFNumberGetTypeID())), high = number(member(info, CFSTR("High"), CFNumberGetTypeID())),
                 hz = number(member(info, CFSTR("Hz"), CFNumberGetTypeID()));
    const double size = wide + high - (double)(CGDisplayModeGetWidth(now) + CGDisplayModeGetHeight(now));
    return wide && high && hz && (size < -3 || size > 3 || hz < CGDisplayModeGetRefreshRate(now) - 2 || hz > CGDisplayModeGetRefreshRate(now) + 2);
}

// What macOS holds for these displays. NOBODYS: nothing, or a configuration of its own making, which WindowServer marks with
// DefaultConfigVersion; the first change through the display API, which System Settings and Piano Monitor use, takes the mark away
// (SkyLight's configuration_engine::apply_command [binary, 26C91]). PASSING: a choice, with another mode over it for now.
enum standing { NOBODYS, CHOSEN, PASSING };
static enum standing standing(CFStringRef displays, CGDirectDisplayID panel, CGDisplayModeRef now)
{
    const CFStringRef store = CFSTR("com.apple.windowserver.displays");
    CFPreferencesSynchronize(store, kCFPreferencesCurrentUser, kCFPreferencesCurrentHost);
    CFPropertyListRef sets = CFPreferencesCopyValue(CFSTR("DisplaySets"), store, kCFPreferencesCurrentUser, kCFPreferencesCurrentHost);
    CFArrayRef configs = member(sets, CFSTR("Configs"), CFArrayGetTypeID());
    CFUUIDRef uuid = CGDisplayCreateUUIDFromDisplayID(panel);
    CFStringRef own = uuid ? CFUUIDCreateString(NULL, uuid) : CFSTR("");
    enum standing found = NOBODYS;
    for (CFIndex i = 0; configs && !found && i < CFArrayGetCount(configs); ++i) {
        CFTypeRef config = CFArrayGetValueAtIndex(configs, i), kept = NULL;
        CFArrayRef list = member(config, CFSTR("DisplayConfig"), CFArrayGetTypeID());
        CFStringRef names[16];
        const CFIndex n = list ? CFArrayGetCount(list) : 0;
        if (n > 16 || member(config, CFSTR("DefaultConfigVersion"), CFNumberGetTypeID())) continue;
        CFIndex k = 0;
        for (; k < n && (names[k] = member(CFArrayGetValueAtIndex(list, k), CFSTR("UUID"), CFStringGetTypeID())); ++k)
            if (CFEqual(names[k], own)) kept = CFArrayGetValueAtIndex(list, k);
        if (!n || k < n) continue;
        CFStringRef these = copyJoined(names, (uint32_t)n);
        if (CFEqual(these, displays)) found = passing(kept, now) ? PASSING : CHOSEN;
        CFRelease(these);
    }
    if (uuid) CFRelease(uuid);
    CFRelease(own);
    if (sets) CFRelease(sets);
    return found;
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
            value[i] = number(v);
            if (v) CFRelease(v);
        }
        if (value[0] > 0) kept = value[1];
    }
    IOObjectRelease(it);
    return kept;
}

// The pen is connected and off its charger. The charger is asked too: until piano-pen-agent has spoken, the driver scans for a pen on it.
static bool penInUse(void) { return penProperty(touch, CFSTR("PianoPenInUse")) && !penDocked(charger); }

static bool savesPower(void)
{
    uint64_t on = 0;
    return !notify_get_state(saver, &on) && on == 1;
}

static void holdRate(bool on)
{
    if (!on && hold) {
        IOServiceClose(hold);
        hold = IO_OBJECT_NULL;
    } else if (on && !hold) {
        if (IOServiceOpen(dpu, mach_task_self(), 0x70656e72, &hold)) hold = IO_OBJECT_NULL;   // 'penr' (PenClient.h)
    }
}

static CFArrayRef copyModes(CGDirectDisplayID panel)
{
    const void *key = kCGDisplayShowDuplicateLowResolutionModes, *yes = kCFBooleanTrue;
    CFDictionaryRef options =
        CFDictionaryCreate(NULL, &key, &yes, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFArrayRef modes = CGDisplayCopyAllDisplayModes(panel, options);
    CFRelease(options);
    return modes;
}

static bool sameSize(CGDisplayModeRef a, CGDisplayModeRef b)
{
    return CGDisplayModeGetWidth(a) == CGDisplayModeGetWidth(b) && CGDisplayModeGetPixelWidth(a) == CGDisplayModeGetPixelWidth(b) &&
           CGDisplayModeGetPixelHeight(a) == CGDisplayModeGetPixelHeight(b);
}

// The desktop's rows on the panel, which is wider than high however the display is turned.
static size_t rowsOf(CGDisplayModeRef mode)
{
    const size_t w = CGDisplayModeGetPixelWidth(mode), h = CGDisplayModeGetPixelHeight(mode);
    return w < h ? w : h;
}

// Whether the display core scales a desktop of so many rows at this rate (PianoDpu's own test, DpuFlip.h scaleRows). True where PianoDpu
// says nothing: an older driver, or no scaler.
static bool carries(size_t rows, double rate)
{
    CFStringRef key = CFStringCreateWithFormat(NULL, NULL, CFSTR("piano-dpu-scale-rows-%d"), (int)(rate + 0.5));
    CFTypeRef v = IORegistryEntryCreateCFProperty(dpu, key, NULL, 0);
    const double most = number(v);
    CFRelease(key);
    if (v) CFRelease(v);
    return !most || (double)rows <= most;
}

// The rate chosen, or the highest one below it that carries this size.
static double carried(CGDirectDisplayID panel, CGDisplayModeRef now, double rate)
{
    const size_t rows = rowsOf(now);
    if (carries(rows, rate)) return rate;
    double best = 0;
    CFArrayRef modes = copyModes(panel);
    for (CFIndex i = 0; modes && i < CFArrayGetCount(modes); ++i) {
        CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
        const double hz = CGDisplayModeGetRefreshRate(m);
        if (sameSize(m, now) && hz > best && hz < rate && carries(rows, hz)) best = hz;
    }
    if (modes) CFRelease(modes);
    return best ? best : rate;
}

// The same size at this rate. kCGConfigurePermanently: kept by macOS as a choice in System Settings is.
static bool setRate(CGDirectDisplayID panel, CGDisplayModeRef now, double rate, CGConfigureOption option)
{
    bool done = isRate(now, rate);
    CFArrayRef modes = copyModes(panel);
    for (CFIndex i = 0; modes && i < CFArrayGetCount(modes) && !done; ++i) {
        CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
        CGDisplayConfigRef config;
        if (!isRate(m, rate) || !sameSize(m, now) || CGBeginDisplayConfiguration(&config)) continue;
        if (CGConfigureDisplayWithDisplayMode(config, panel, m, NULL)) CGCancelDisplayConfiguration(config);
        else done = !CGCompleteDisplayConfiguration(config, option);
    }
    if (modes) CFRelease(modes);
    return done;
}

// macOS tells a reconfiguration display by display and in more than one step: a second after the last word it is over.
static void lookSoon(void) { CFRunLoopTimerSetNextFireDate(look, CFAbsoluteTimeGetCurrent() + 1); }

static void panelSettled(CGDirectDisplayID panel, CGDisplayModeRef now, CFStringRef displays, double most)
{
    // Each change made here comes back through changed().
    const double rate = CGDisplayModeGetRefreshRate(now), kept = keptRate();
    const bool here = last.displays && CFEqual(last.displays, displays);
    const bool news = !here || last.rows != rowsOf(now) || last.most != most;
    if (kept && !isRate(now, kept)) {
        unwilling = true;
        lowered = 0;
        if (setRate(panel, now, kept, kCGConfigurePermanently)) last.rate = kept;
        return;
    }
    if (news) unwilling = false;
    if (!isRate(now, lowered)) lowered = 0;   // somebody chose since
    if (lowered) {
        if (!news) return;   // nobody's choice: nothing to note
        // The pen is put away, Low Power Mode is off, or the size or the displays are others: what macOS keeps is in force again, and is
        // looked at then.
        lowered = 0;
        CGRestorePermanentDisplayConfiguration();
        lookSoon();
        return;
    }

    // A rate that stands as it was left is no choice, also at another size: System Settings changes the size and takes along the rate it
    // finds. Nor is the one this size makes of the rate chosen.
    double chosen = lastRate(PEN_RATE);
    const enum standing found = standing(displays, panel, now);
    const bool mine = (here && isRate(now, last.rate)) || isRate(now, carried(panel, now, chosen));
    if (found == CHOSEN && (!mine || isRate(now, chosen))) noteRate(chosen = rate);
    if (!here) {
        if (last.displays) CFRelease(last.displays);
        last.displays = CFRetain(displays);
    }
    last.rows = rowsOf(now), last.most = most, last.rate = rate;

    // A program's own mode is not saved as if the user had chosen it, and keeps its rate if that is carried.
    const double best = carried(panel, now, found == PASSING ? rate : chosen);
    if (!isRate(now, best)) {
        if (!unwilling && setRate(panel, now, best, found == PASSING ? kCGConfigureForAppOnly : kCGConfigurePermanently)) last.rate = best;
        return;
    }
    if (!unwilling && rate > most + 1 && setRate(panel, now, most, kCGConfigureForAppOnly)) last.rate = lowered = most;
}

static void settled(CFRunLoopTimerRef timer, void *context)
{
    (void)timer;
    (void)context;
    const bool pen = penInUse();
    holdRate(pen);
    CGDirectDisplayID panel;
    CFStringRef displays = copyDisplays(&panel);
    CGDisplayModeRef now = displays && panel ? CGDisplayCopyDisplayMode(panel) : NULL;
    if (now) {
        panelSettled(panel, now, displays, savesPower() ? SAVER_RATE : pen ? PEN_RATE : HUGE_VAL);
        CGDisplayModeRelease(now);
    }
    if (displays) CFRelease(displays);
    notify_post(RATE_SETTLED);
}

static void changed(CGDirectDisplayID display, CGDisplayChangeSummaryFlags flags, void *context)
{
    (void)display;
    (void)flags;
    (void)context;
    lookSoon();
}

// WindowServer's word of a change waits among the events of this program's connection until somebody takes them, which AppKit does in an
// app. Here nobody did, and changed() was never called [tablet 1, 26C91]. SkyLight's calls; without them only the login is looked at.
static int (*connection)(void);
static CGEventRef (*nextEvent)(int);

static void takeEvents(CFMachPortRef port, void *message, CFIndex size, void *context)
{
    (void)port;
    (void)message;
    (void)size;
    (void)context;
    for (CGEventRef event; (event = nextEvent(connection()));) CFRelease(event);
}

static void listen(void)
{
    CGError (*eventPort)(int, mach_port_t *) = dlsym(RTLD_DEFAULT, "SLSGetEventPort");
    connection = dlsym(RTLD_DEFAULT, "SLSMainConnectionID");
    nextEvent = dlsym(RTLD_DEFAULT, "SLEventCreateNextEvent");
    mach_port_t port = MACH_PORT_NULL;
    if (!eventPort || !connection || !nextEvent || eventPort(connection(), &port) || !port) return;
    CFMachPortRef events = CFMachPortCreateWithPort(NULL, port, takeEvents, NULL, NULL);
    CFRunLoopAddSource(CFRunLoopGetMain(), CFMachPortCreateRunLoopSource(NULL, events, 0), kCFRunLoopDefaultMode);
}

static void touchSays(void *context, io_service_t service, natural_t type, void *argument)
{
    (void)service;
    (void)argument;
    if (type == kIOMessageServicePropertyChange) settled(NULL, context);
}

int main(void)
{
    look = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent() + 1, 1e10, 0, 0, settled, NULL);
    CFRunLoopAddTimer(CFRunLoopGetMain(), look, kCFRunLoopDefaultMode);
    if (CGDisplayRegisterReconfigurationCallback(changed, NULL)) return 1;
    listen();
    dpu = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoDpu"));
    touch = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoTouch"));
    charger = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoPenCharger"));
    notify_register_dispatch(SAVER, &saver, dispatch_get_main_queue(), ^(int token) { (void)token; settled(NULL, NULL); });
    IONotificationPortRef port = IONotificationPortCreate(kIOMainPortDefault);
    static io_object_t interest;
    IOServiceAddInterestNotification(port, touch, kIOGeneralInterest, touchSays, NULL, &interest);
    CFRunLoopAddSource(CFRunLoopGetMain(), IONotificationPortGetRunLoopSource(port), kCFRunLoopDefaultMode);
    CFRunLoopRun();
    return 0;
}
