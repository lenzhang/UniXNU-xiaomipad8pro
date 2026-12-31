// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The panel's rate agent with displays, modes and preferences of the test's own: the real main() registers, its timer and its display
// callback run on the real run loop's calls. A combination of displays macOS has no choice for starts at 120 Hz or at the rate the
// panel had; one already met keeps whatever the user picked.
#include <ColorSync/ColorSync.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <IOKit/IOKitLib.h>
#include <stdio.h>
#include <string.h>

struct mode { size_t width, pixelWidth, pixelHeight; double rate; };
static struct mode modes[] = {{1600, 3200, 2136, 144}, {1600, 3200, 2136, 120}, {1600, 3200, 2136, 60},
                              {3200, 3200, 2136, 120}, {1280, 2560, 1709, 120}, {1280, 2560, 1709, 144}};
enum { PANEL = 1, DESK = 2, TV = 3 };
static uint32_t online[4], onlineCount;
static struct mode *current, *picked;
static CFMutableDictionaryRef store;
static int configured, open_, refuse, listed, onlyRate;
static int refusedHz, panelHz;   // NativeGopDisplay's two properties (0: not published)
static CGDisplayReconfigurationCallBack callback;
static void *callbackContext;
static CFRunLoopTimerCallBack fire;
static int armed;

static CGError t_online(uint32_t max, CGDirectDisplayID *ids, uint32_t *count)
{
    (void)max;
    memcpy(ids, online, sizeof online[0] * onlineCount);
    *count = onlineCount;
    return 0;
}
static boolean_t t_builtin(CGDirectDisplayID id) { return id == PANEL; }
static CFUUIDRef t_uuid(CGDirectDisplayID id) { return CFUUIDCreateWithBytes(NULL, (UInt8)(9 - id), 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1); }
static CGDisplayModeRef t_mode(CGDirectDisplayID id) { return id == PANEL ? (CGDisplayModeRef)current : NULL; }
static void t_release(CGDisplayModeRef m) { (void)m; }
static double t_rate(CGDisplayModeRef m) { return ((struct mode *)m)->rate; }
static size_t t_width(CGDisplayModeRef m) { return ((struct mode *)m)->width; }
static size_t t_pw(CGDisplayModeRef m) { return ((struct mode *)m)->pixelWidth; }
static size_t t_ph(CGDisplayModeRef m) { return ((struct mode *)m)->pixelHeight; }
static CFArrayRef t_modes(CGDirectDisplayID id, CFDictionaryRef options)
{
    listed += id == PANEL && CFDictionaryGetValue(options, kCGDisplayShowDuplicateLowResolutionModes) == kCFBooleanTrue;
    CFMutableArrayRef a = CFArrayCreateMutable(NULL, 0, NULL);
    for (unsigned i = 0; i < sizeof modes / sizeof *modes; ++i)
        if (!onlyRate || modes[i].rate == onlyRate) CFArrayAppendValue(a, &modes[i]);
    return a;
}
static CGError t_begin(CGDisplayConfigRef *c) { *c = NULL; ++open_; return 0; }
static CGError t_configure(CGDisplayConfigRef c, CGDirectDisplayID id, CGDisplayModeRef m, CFDictionaryRef o)
{
    (void)c, (void)o;
    picked = (struct mode *)m;
    return id != PANEL || refuse;
}
static CGError t_cancel(CGDisplayConfigRef c) { (void)c; --open_; return 0; }
static CGError t_complete(CGDisplayConfigRef c, CGConfigureOption o)
{
    (void)c;
    --open_;
    if (o != kCGConfigurePermanently) return 1;
    current = picked;
    ++configured;
    return 0;
}
static CGError t_register(CGDisplayReconfigurationCallBack cb, void *context) { callback = cb, callbackContext = context; return 0; }
static CFPropertyListRef t_get(CFStringRef key, CFStringRef app)
{
    (void)app;
    CFTypeRef v = CFDictionaryGetValue(store, key);
    return v ? CFRetain(v) : NULL;
}
static void t_set(CFStringRef key, CFPropertyListRef v, CFStringRef app) { (void)app; CFDictionarySetValue(store, key, v); }
static Boolean t_sync(CFStringRef app) { (void)app; return true; }
static CFRunLoopTimerRef t_timer(CFAllocatorRef a, CFAbsoluteTime at, CFTimeInterval every, CFOptionFlags f, CFIndex order,
                                 CFRunLoopTimerCallBack cb, CFRunLoopTimerContext *c)
{
    (void)a, (void)at, (void)every, (void)f, (void)order, (void)c;
    fire = cb;
    armed = 1;
    return NULL;
}
static void t_add(CFRunLoopRef l, CFRunLoopTimerRef t, CFRunLoopMode m) { (void)l, (void)t, (void)m; }
static void t_again(CFRunLoopTimerRef t, CFAbsoluteTime at) { (void)t; armed = at > CFAbsoluteTimeGetCurrent(); }
static void t_run(void) {}
static kern_return_t t_services(mach_port_t p, CFDictionaryRef m, io_iterator_t *it) { (void)p; CFRelease(m); *it = 2; return 0; }
static io_object_t t_next(io_iterator_t it) { static int n; (void)it; return n++ % 3 < 2 ? 7 + (n - 1) % 3 : 0; }   // the external output's, then the panel's
static CFTypeRef t_property(io_registry_entry_t s, CFStringRef key, CFAllocatorRef a, IOOptionBits o)
{
    (void)o;
    const int *v = CFEqual(key, CFSTR("PianoRefreshRefused")) ? &refusedHz : CFEqual(key, CFSTR("PianoRefreshHz")) ? &panelHz : NULL;
    return s == 8 && v && panelHz ? CFNumberCreate(a, kCFNumberIntType, v) : NULL;
}
static kern_return_t t_drop(io_object_t o) { (void)o; return 0; }

#define CGGetOnlineDisplayList t_online
#define CGDisplayIsBuiltin t_builtin
#define CGDisplayCreateUUIDFromDisplayID t_uuid
#define CGDisplayCopyDisplayMode t_mode
#define CGDisplayModeRelease t_release
#define CGDisplayModeGetRefreshRate t_rate
#define CGDisplayModeGetWidth t_width
#define CGDisplayModeGetPixelWidth t_pw
#define CGDisplayModeGetPixelHeight t_ph
#define CGDisplayCopyAllDisplayModes t_modes
#define CGBeginDisplayConfiguration t_begin
#define CGConfigureDisplayWithDisplayMode t_configure
#define CGCancelDisplayConfiguration t_cancel
#define CGCompleteDisplayConfiguration t_complete
#define CGDisplayRegisterReconfigurationCallback t_register
#define CFPreferencesCopyAppValue t_get
#define CFPreferencesSetAppValue t_set
#define CFPreferencesAppSynchronize t_sync
#define CFRunLoopTimerCreate t_timer
#define CFRunLoopAddTimer t_add
#define CFRunLoopTimerSetNextFireDate t_again
#define CFRunLoopRun t_run
#define IOServiceGetMatchingServices t_services
#define IOIteratorNext t_next
#define IORegistryEntryCreateCFProperty t_property
#define IOObjectRelease t_drop
#define main agent_main
#include "../piano-panel-rate.c"
#undef main

static int checks, failures;
#define CHECK(c) do { ++checks; if (!(c)) { printf("FAIL %s:%d: %s (panel %.0f Hz)\n", __FILE__, __LINE__, #c, current->rate); ++failures; } } while (0)

// WindowServer meets DISPLAYS: a combination it has a choice for gets RATE, a new one the panel's highest rate.
static void displays(uint32_t a, uint32_t b, double rate)
{
    online[0] = a, online[1] = b;
    onlineCount = b ? 2 : 1;
    for (int i = 0; i < 3; ++i) if (modes[i].rate == rate) current = &modes[i];
    callback(a, kCGDisplayAddFlag, callbackContext);
    callback(b ? b : a, kCGDisplaySetModeFlag, callbackContext);
}
static void rest(void)
{
    CHECK(armed);
    armed = 0;
    fire(NULL, NULL);
    CHECK(open_ == 0);
}
static CFIndex seen(void)
{
    CFTypeRef v = CFDictionaryGetValue(store, CFSTR("DisplaysWithRate"));
    return v && CFGetTypeID(v) == CFArrayGetTypeID() ? CFArrayGetCount(v) : 0;
}
static void login(void) { gRate = 120; armed = 0; CHECK(agent_main() == 0 && callback && armed); }

int main(void)
{
    store = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    // a fresh macOS: the panel alone at 144
    online[0] = PANEL, onlineCount = 1, current = &modes[0];
    login();
    rest();
    CHECK(current == &modes[1] && configured == 1 && seen() == 1 && listed == 1);   // 120 Hz at the same size and scale
    // the user takes 144 in System Settings: theirs, now and at the next login
    displays(PANEL, 0, 144);
    rest();
    login();
    rest();
    CHECK(current == &modes[0] && configured == 1 && seen() == 1);
    // a display not met before: the rate the panel had, which macOS already chose
    displays(PANEL, DESK, 144);
    rest();
    CHECK(current == &modes[0] && configured == 1 && seen() == 2);
    // the user takes 60 beside that display, unplugs it, has 60 alone and plugs a television in
    displays(PANEL, DESK, 60);
    rest();
    displays(PANEL, 0, 60);
    rest();
    CHECK(configured == 1);
    displays(PANEL, TV, 144);
    rest();
    CHECK(current == &modes[2] && configured == 2 && seen() == 3);
    // the same two displays reported in the other order are the same combination
    displays(TV, PANEL, 144);
    rest();
    CHECK(current == &modes[0] && configured == 2 && seen() == 3);
    // the panel off under the cover: nothing to choose, nothing remembered
    online[0] = TV, onlineCount = 1;
    callback(TV, kCGDisplayRemoveFlag, callbackContext);
    rest();
    CHECK(configured == 2 && seen() == 3);
    // macOS refuses the change: not remembered, so the next word from macOS tries again
    CFDictionaryRemoveAllValues(store);
    login();
    refuse = 1;
    displays(PANEL, 0, 144);
    rest();
    CHECK(current == &modes[0] && seen() == 0);
    refuse = 0;
    displays(PANEL, 0, 144);
    rest();
    CHECK(current == &modes[1] && seen() == 1);
    // a store of the wrong type is replaced
    CFDictionarySetValue(store, CFSTR("DisplaysWithRate"), CFSTR("junk"));
    displays(PANEL, 0, 120);
    rest();
    CHECK(seen() == 1);
    // a PreferredRefreshRate persisted by PianoMonitor's ProMotion preset switcher seeds new display combinations
    CFDictionaryRemoveAllValues(store);
    int pref60 = 60;
    CFNumberRef n60 = CFNumberCreate(NULL, kCFNumberIntType, &pref60);
    CFDictionarySetValue(store, CFSTR("PreferredRefreshRate"), n60);
    CFRelease(n60);
    online[0] = PANEL, onlineCount = 1, current = &modes[0];
    login();
    rest();
    CHECK(current == &modes[2] && seen() == 1);
    // the user then takes 144 in System Settings and plugs a display in: 144 stays, the older preset does not come back
    displays(PANEL, 0, 144);
    rest();
    displays(PANEL, DESK, 144);
    rest();
    CHECK(current == &modes[0] && seen() == 2);
    // a system that had one rate only: nothing is remembered; the first login with four rates starts at the rate Piano Monitor stored
    CFDictionaryRemoveAllValues(store);
    CFDictionarySetValue(store, CFSTR("PreferredRefreshRate"), CFNumberCreate(NULL, kCFNumberIntType, &pref60));
    onlyRate = 120;
    online[0] = PANEL, onlineCount = 1, current = &modes[1];
    login();
    rest();
    CHECK(current == &modes[1] && seen() == 0);
    onlyRate = 0;
    current = &modes[0];
    login();
    rest();
    CHECK(current == &modes[2] && seen() == 1);
    // the user picks 144 and the panel keeps 60: macOS goes back to 60 and stays there
    refusedHz = 144, panelHz = 60;
    const int before = configured;
    displays(PANEL, 0, 144);
    rest();
    CHECK(current == &modes[2] && configured == before + 1);
    displays(PANEL, 0, 60);
    rest();
    CHECK(current == &modes[2] && configured == before + 1);
    // the next request is taken
    refusedHz = 0, panelHz = 144;
    displays(PANEL, 0, 144);
    rest();
    CHECK(current == &modes[0] && configured == before + 1);
    // a new display starts at a rate the panel refuses: back at the one it runs, and that is remembered for the pair
    refusedHz = 144, panelHz = 120;
    displays(PANEL, DESK, 144);
    rest();
    displays(PANEL, DESK, 120);
    rest();
    CHECK(current == &modes[1] && seen() == 2);
    printf("panel_rate_host: %d of %d checks passed\n", checks - failures, checks);
    return failures != 0;
}
