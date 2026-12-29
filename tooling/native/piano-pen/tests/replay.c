// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
// Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4
// PenSession's linked/resting/disconnected cases through the actual agent.
// Link only CoreFoundation. All HID, DPU transport and Quartz calls live here.
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/hid/IOHIDManager.h>
#include <assert.h>
#include <string.h>
#define kIOMainPortDefault 0
#define kCGDisplayShowDuplicateLowResolutionModes CFSTR("duplicates")
#define main agent
#define CFRunLoopRun replay
static void replay(void);
#include "../piano-pen-rate.c"
#undef main

extern void boot(void), choose(unsigned), quiet(void), closePen(void *), power(bool);
extern void *connectPen(unsigned);
extern unsigned scan(void);
extern bool steady(void);

static unsigned checks, opens, closes, releases, restores, sets, cancelled, queries;
#define CHECK(x) do { ++checks; if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); exit(1); } } while (0)
static void *connection;
static bool readError, unavailable, deny, failConfigure, failCommit, offline, inRange, refuseManager;
static IOHIDDeviceCallback attachPen, detachPen;
static IOHIDValueCallback input;
static Session *session;
static CGDisplayReconfigurationCallBack notify;
static CFRunLoopTimerRef timer;
static IOHIDDeviceRef device = (IOHIDDeviceRef)"pen";
static IOHIDElementRef element;
static IOHIDValueRef sample = (IOHIDValueRef)"range";

IOHIDManagerRef IOHIDManagerCreate(CFAllocatorRef a, IOOptionBits options)
{
    (void)a; CHECK(!options);
    return (IOHIDManagerRef)CFRetain(kCFBooleanTrue);
}
static int number(CFDictionaryRef m, CFStringRef key)
{
    int n;
    CHECK(CFNumberGetValue(CFDictionaryGetValue(m, key), kCFNumberIntType, &n));
    return n;
}
void IOHIDManagerSetDeviceMatching(IOHIDManagerRef mgr, CFDictionaryRef m)
{
    CHECK(mgr && CFDictionaryGetValue(m, CFSTR(kIOHIDBuiltInKey)) == kCFBooleanTrue);
    CHECK(number(m, CFSTR(kIOHIDDeviceUsagePageKey)) == 0x0d && number(m, CFSTR(kIOHIDDeviceUsageKey)) == 2);
}
void IOHIDManagerSetInputValueMatching(IOHIDManagerRef mgr, CFDictionaryRef m)
{
    CHECK(mgr && number(m, CFSTR(kIOHIDElementUsagePageKey)) == 0x0d && number(m, CFSTR(kIOHIDElementUsageKey)) == 0x32);
}
void IOHIDManagerRegisterDeviceMatchingCallback(IOHIDManagerRef m, IOHIDDeviceCallback f, void *ctx)
{ CHECK(m && ctx); attachPen = f; session = ctx; }
void IOHIDManagerRegisterDeviceRemovalCallback(IOHIDManagerRef m, IOHIDDeviceCallback f, void *ctx)
{ CHECK(m && ctx == session); detachPen = f; }
void IOHIDManagerRegisterInputValueCallback(IOHIDManagerRef m, IOHIDValueCallback f, void *ctx)
{ CHECK(m && ctx == session); input = f; }
void IOHIDManagerScheduleWithRunLoop(IOHIDManagerRef m, CFRunLoopRef r, CFStringRef mode) { CHECK(m && r && mode); }
void IOHIDManagerUnscheduleFromRunLoop(IOHIDManagerRef m, CFRunLoopRef r, CFStringRef mode) { CHECK(m && r && mode); }
IOReturn IOHIDManagerOpen(IOHIDManagerRef m, IOOptionBits o) { CHECK(m && !o); return refuseManager; }
IOReturn IOHIDManagerClose(IOHIDManagerRef m, IOOptionBits o) { CHECK(m && !o); return 0; }
CFArrayRef IOHIDDeviceCopyMatchingElements(IOHIDDeviceRef d, CFDictionaryRef m, IOOptionBits o)
{
    CHECK(d == device && !m && !o);
    element = (IOHIDElementRef)kCFBooleanTrue;
    const void *list[] = {kCFBooleanFalse, element};
    return CFArrayCreate(NULL, list, 2, &kCFTypeArrayCallBacks);
}
uint32_t IOHIDElementGetUsagePage(IOHIDElementRef e) { CHECK(e); return 0x0d; }
uint32_t IOHIDElementGetUsage(IOHIDElementRef e) { return e == element ? 0x32 : 0x30; }
IOHIDElementRef IOHIDValueGetElement(IOHIDValueRef v) { return v == sample ? element : NULL; }
CFIndex IOHIDValueGetIntegerValue(IOHIDValueRef v) { CHECK(v == sample); return inRange; }
IOReturn IOHIDDeviceGetValue(IOHIDDeviceRef d, IOHIDElementRef e, IOHIDValueRef *v)
{ CHECK(d == device && e == element); *v = sample; return readError; }

CFMutableDictionaryRef IOServiceMatching(const char *name)
{ CHECK(!strcmp(name, "PianoDpu")); return NULL; }
io_service_t IOServiceGetMatchingService(mach_port_t port, CFDictionaryRef m)
{ CHECK(!port && !m); return !unavailable; }
kern_return_t IOServiceOpen(io_service_t d, task_port_t task, uint32_t type, io_connect_t *out)
{
    CHECK(d && task && !connection);
    if (deny) return kIOReturnNotPrivileged;
    connection = connectPen(type);
    if (!connection) return kIOReturnUnsupported;
    ++opens;
    *out = 1;
    return 0;
}
kern_return_t IOServiceClose(io_connect_t c)
{ CHECK(c && connection); ++closes; closePen(connection); connection = NULL; return 0; }
kern_return_t IOObjectRelease(io_object_t service) { CHECK(service); ++releases; return 0; }

typedef struct { unsigned hz, width, height, pixels, rows; } Mode;
static Mode user, live, pending;
static void selectRate(unsigned hz)
{
    user = live = (Mode){hz, 1600, 1068, 3200, 2136};
    choose(hz);
}
CGError CGGetOnlineDisplayList(uint32_t max, CGDirectDisplayID *ids, uint32_t *n)
{
    ++queries;
    *n = offline ? 1 : 2;
    if (ids) { CHECK(max >= *n); ids[0] = 7; if (!offline) ids[1] = 8; }
    return 0;
}
boolean_t CGDisplayIsBuiltin(CGDirectDisplayID id) { return id == 8; }
CGDisplayModeRef CGDisplayCopyDisplayMode(CGDirectDisplayID id) { CHECK(id == 8); return (CGDisplayModeRef)&live; }
void CGDisplayModeRelease(CGDisplayModeRef m) { CHECK(m == (CGDisplayModeRef)&live); }
double CGDisplayModeGetRefreshRate(CGDisplayModeRef m) { return ((Mode *)m)->hz - 0.125; }
size_t CGDisplayModeGetWidth(CGDisplayModeRef m) { return ((Mode *)m)->width; }
size_t CGDisplayModeGetHeight(CGDisplayModeRef m) { return ((Mode *)m)->height; }
size_t CGDisplayModeGetPixelWidth(CGDisplayModeRef m) { return ((Mode *)m)->pixels; }
size_t CGDisplayModeGetPixelHeight(CGDisplayModeRef m) { return ((Mode *)m)->rows; }
CFArrayRef CGDisplayCopyAllDisplayModes(CGDirectDisplayID id, CFDictionaryRef options)
{
    CHECK(id == 8 && options);
    static Mode wrong = {120, 1600, 1068, 1600, 1068}, normal = {120, 1600, 1068, 3200, 2136};
    const void *list[] = {&wrong, &normal};
    return CFArrayCreate(NULL, list, 2, NULL);
}
CGError CGBeginDisplayConfiguration(CGDisplayConfigRef *ref) { *ref = (CGDisplayConfigRef)&pending; return 0; }
CGError CGConfigureDisplayWithDisplayMode(CGDisplayConfigRef c, CGDirectDisplayID id, CGDisplayModeRef m, CFDictionaryRef opts)
{
    CHECK(c && id == 8 && !opts);
    pending = *(Mode *)m;
    CHECK(pending.pixels == live.pixels && pending.rows == live.rows);
    return failConfigure;
}
CGError CGCancelDisplayConfiguration(CGDisplayConfigRef c) { CHECK(c); ++cancelled; return 0; }
CGError CGCompleteDisplayConfiguration(CGDisplayConfigRef c, CGConfigureOption option)
{
    CHECK(c && option == kCGConfigureForAppOnly);
    if (failCommit) return 1;
    ++sets; live = pending; choose(live.hz); return 0;
}
void CGRestorePermanentDisplayConfiguration(void) { ++restores; live = user; choose(user.hz); }
CGError CGDisplayRegisterReconfigurationCallback(CGDisplayReconfigurationCallBack cb, void *ctx)
{ CHECK(cb && ctx); notify = cb; timer = ctx; return 0; }
CGError CGDisplayRemoveReconfigurationCallback(CGDisplayReconfigurationCallBack cb, void *ctx)
{ CHECK(cb == notify && timer == ctx); notify = NULL; return 0; }

extern void penReports(void (*value)(bool));
static void proximity(bool on)
{
    inRange = on;
    input(session, 0, NULL, sample);
}
static void fromPiano(bool on)
{
    proximity(on);
    CHECK(scan() == 120 && steady() == on);
}
static void displayChanged(void)
{
    notify(7, 0, timer);
    notify(8, 0, timer);
    CFRunLoopTimerContext ctx = {0};
    CFRunLoopTimerGetContext(timer, &ctx);
    settled(timer, ctx.info);
}
static void replay(void)
{
    boot();
    attachPen(session, 0, NULL, device);
    CHECK(!opens && !steady());
    input(session, kIOReturnError, NULL, sample);
    input(session, 0, NULL, (IOHIDValueRef)"wrong");
    CHECK(!opens);
    penReports(fromPiano);
    CHECK(opens == 1 && closes == 1);
    proximity(true);
    proximity(true);
    CHECK(opens == 2 && scan() == 120 && steady());
    power(false);
    CHECK(scan() == 30);
    power(true);
    readError = true;
    displayChanged();
    readError = false;
    quiet();
    CHECK(scan() == 120 && opens == 2);
    const unsigned rates[] = {120, 60, 50, 48, 30, 90, 144};
    for (size_t i = 0; i < sizeof rates / sizeof *rates; ++i) {
        selectRate(rates[i]);
        displayChanged();
        quiet();
        CHECK(scan() == rates[i] && !sets && !restores);
    }
    detachPen(session, 0, NULL, device);
    CHECK(!connection && closes == 2 && scan() == 144 && !queries);
    proximity(true);
    CHECK(!connection);
    attachPen(session, 0, NULL, device); // already hovering on reattach
    CHECK(connection && scan() == 144);
    proximity(false);
    CHECK(!connection && !restores);
    // Synthetic conflict data belongs only to this test. The desktop
    // must never commit a temporary choice as the user's preference.
    static const Conflict conflicts[] = {{144, 120}, {90, 120}, {0, 0}};
    session->rates = conflicts;
    proximity(true);
    CHECK(sets == 1 && scan() == 120 && user.hz == 144);
    displayChanged();
    CHECK(sets == 1);
    selectRate(90);
    displayChanged();
    CHECK(sets == 2 && scan() == 120 && user.hz == 90);
    proximity(false);
    CHECK(restores == 1 && scan() == 90 && live.hz == 90);
    proximity(true);
    selectRate(48);
    displayChanged();
    CHECK(scan() == 48);
    detachPen(session, 0, NULL, device);
    CHECK(scan() == 48 && !connection && restores == 2);
    selectRate(144);
    attachPen(session, 0, NULL, device);
    CHECK(scan() == 120);
    offline = true;
    displayChanged();
    CHECK(scan() == 144 && restores == 3);
    offline = false;
    displayChanged();
    CHECK(scan() == 120);
    proximity(false);
    CHECK(scan() == 144 && restores == 4);
    failConfigure = true;
    proximity(true);
    proximity(false);
    CHECK(cancelled == 1 && restores == 4 && scan() == 144);
    failConfigure = false;
    failCommit = true;
    proximity(true);
    proximity(false);
    CHECK(restores == 4 && scan() == 144);
    failCommit = false;
    unavailable = true;
    proximity(true);
    proximity(false);
    unavailable = false;
    deny = true;
    proximity(true);
    CHECK(!connection && scan() == 144);
    proximity(false);
    deny = false;
    proximity(true); // leave while held, exercise cleanup
    CHECK(connection && scan() == 120);
}

int main(void)
{
    refuseManager = true;
    CHECK(agent() == 1 && !connection);
    refuseManager = false;
    CHECK(agent() == 0 && !connection && !notify);
    CHECK(opens == closes && releases == opens + 1 && restores == 5 && scan() == 144);
    printf("pen desktop PASS %u checks, %u balanced opens, %u app-only commits, %u restores\n", checks, opens, sets, restores);
    return 0;
}
