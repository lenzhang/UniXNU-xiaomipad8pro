// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The panel's rate agent with displays, modes and preferences of the test's own: the real main() registers, its timer and its display
// callback run on the real run loop's calls. macOS's own store of choices is modelled as SkyLight keeps it: one configuration per
// combination, marked with DefaultConfigVersion while nobody has set it.
#include <ColorSync/ColorSync.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

struct mode { size_t width, pixelWidth, pixelHeight; double rate; };
static struct mode modes[] = {{1600, 3200, 2136, 144}, {1600, 3200, 2136, 120}, {1600, 3200, 2136, 60},
                              {3200, 3200, 2136, 120}, {1280, 2560, 1709, 120}, {1280, 2560, 1709, 144}, {1600, 3200, 2136, 90}};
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
enum { TOUCH = 20, CHARGER, DPU };
static bool linked, docked, identified, scanning, inUse;   // the pen: Bluetooth, the magnets, the coil's answer; the touch driver's two properties
static int appOnly, restored, holds;
static IOServiceInterestCallback says;
static void *saysContext;

// WindowServer's store. set: the combination's configuration is there; ours: WindowServer made it itself.
struct kept { char key[16]; int set, ours; double rate; };
static struct kept kept[8];
static CFTypeRef storeInstead;
static struct kept *slot(void)   // the entry for the online displays in whatever order
{
    char key[16] = {0};
    for (uint32_t i = 0; i < onlineCount; ++i) key[i] = (char)online[i];
    if (key[1] && key[0] > key[1]) { char c = key[0]; key[0] = key[1]; key[1] = c; }
    struct kept *free_ = NULL;
    for (int i = 0; i < 8; ++i) {
        if (kept[i].set && !memcmp(kept[i].key, key, 16)) return &kept[i];
        if (!kept[i].set && !free_) free_ = &kept[i];
    }
    memcpy(free_->key, key, 16);
    return free_;
}
static void choice(bool ours)
{
    struct kept *k = slot();
    k->set = 1, k->ours = ours, k->rate = current->rate;
}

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
    if (o != kCGConfigurePermanently && o != kCGConfigureForAppOnly) return 1;
    current = picked;
    if (o == kCGConfigureForAppOnly) {   // macOS's store keeps the user's
        ++appOnly;
        callback(PANEL, kCGDisplaySetModeFlag, callbackContext);
        return 0;
    }
    choice(false);
    ++configured;
    return 0;
}
static struct mode *at(double rate);
static void t_restore(void)   // also what macOS does when the program that changed it ends
{
    ++restored;
    if (current == at(slot()->rate)) return;
    current = at(slot()->rate);
    if (callback) callback(PANEL, kCGDisplaySetModeFlag, callbackContext);
}
static CGError t_register(CGDisplayReconfigurationCallBack cb, void *context) { callback = cb, callbackContext = context; return 0; }
static CFPropertyListRef t_get(CFStringRef key, CFStringRef app)
{
    CFTypeRef v = CFEqual(app, CFSTR("com.unixnu.piano-panel-rate")) ? CFDictionaryGetValue(store, key) : NULL;
    return v ? CFRetain(v) : NULL;
}
static void t_set(CFStringRef key, CFPropertyListRef v, CFStringRef app)
{
    if (CFEqual(app, CFSTR("com.unixnu.piano-panel-rate"))) CFDictionarySetValue(store, key, v);
}
static Boolean t_sync(CFStringRef app) { (void)app; return true; }

static CFPropertyListRef t_store(CFStringRef key, CFStringRef app, CFStringRef user, CFStringRef host)
{
    if (!CFEqual(key, CFSTR("DisplaySets")) || !CFEqual(app, CFSTR("com.apple.windowserver.displays")) ||
        user != kCFPreferencesCurrentUser || host != kCFPreferencesCurrentHost) return NULL;
    if (storeInstead) return CFRetain(storeInstead);
    const CFDictionaryKeyCallBacks *k = &kCFTypeDictionaryKeyCallBacks;
    const CFDictionaryValueCallBacks *v = &kCFTypeDictionaryValueCallBacks;
    CFMutableArrayRef configs = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
    for (int i = 0; i < 8; ++i) {
        if (!kept[i].set) continue;
        CFMutableArrayRef list = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
        for (int d = 0; kept[i].key[d]; ++d) {
            CFMutableDictionaryRef one = CFDictionaryCreateMutable(NULL, 0, k, v);
            CFUUIDRef uuid = t_uuid((CGDirectDisplayID)kept[i].key[d]);
            CFStringRef name = CFUUIDCreateString(NULL, uuid);
            CFDictionarySetValue(one, CFSTR("UUID"), name);
            CFArrayAppendValue(list, one);
            CFRelease(name), CFRelease(uuid), CFRelease(one);
        }
        CFMutableDictionaryRef config = CFDictionaryCreateMutable(NULL, 0, k, v);
        const int version = 1;
        CFNumberRef n = CFNumberCreate(NULL, kCFNumberIntType, &version);
        CFDictionarySetValue(config, CFSTR("DisplayConfig"), list);
        CFDictionarySetValue(config, CFSTR("ConfigVersion"), n);
        if (kept[i].ours) CFDictionarySetValue(config, CFSTR("DefaultConfigVersion"), n);
        CFArrayAppendValue(configs, config);
        CFRelease(n), CFRelease(list), CFRelease(config);
    }
    CFMutableDictionaryRef sets = CFDictionaryCreateMutable(NULL, 0, k, v);
    CFDictionarySetValue(sets, CFSTR("Configs"), configs);
    CFRelease(configs);
    return sets;
}
static Boolean t_syncStore(CFStringRef app, CFStringRef user, CFStringRef host) { (void)app, (void)user, (void)host; return true; }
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
    if (s == TOUCH) {
        if (CFEqual(key, CFSTR("PianoPenInUse"))) return CFRetain(inUse ? kCFBooleanTrue : kCFBooleanFalse);
        return NULL;
    }
    if (s == CHARGER) {
        const void *names[] = {CFSTR("Docked"), CFSTR("Attached")};
        const void *states[] = {docked ? kCFBooleanTrue : kCFBooleanFalse, docked && identified ? kCFBooleanTrue : kCFBooleanFalse};
        return CFEqual(key, CFSTR("PenCharger")) ? CFDictionaryCreate(a, names, states, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks) : NULL;
    }
    const int *v = CFEqual(key, CFSTR("PianoRefreshRefused")) ? &refusedHz : CFEqual(key, CFSTR("PianoRefreshHz")) ? &panelHz : NULL;
    return s == 8 && v && panelHz ? CFNumberCreate(a, kCFNumberIntType, v) : NULL;
}
static kern_return_t t_drop(io_object_t o) { (void)o; return 0; }
static io_service_t t_service(mach_port_t p, CFDictionaryRef m)
{
    (void)p;
    CFStringRef name = CFDictionaryGetValue(m, CFSTR(kIOProviderClassKey));
    const io_service_t s = CFEqual(name, CFSTR("PianoTouch")) ? TOUCH : CFEqual(name, CFSTR("PianoPenCharger")) ? CHARGER : CFEqual(name, CFSTR("PianoDpu")) ? DPU : 0;
    CFRelease(m);
    return s;
}
static kern_return_t t_tell(io_registry_entry_t s, CFStringRef key, CFTypeRef v)
{
    if (s == TOUCH && CFEqual(key, CFSTR("PianoPenScan"))) scanning = v == kCFBooleanTrue;
    return 0;
}
static kern_return_t t_interest(IONotificationPortRef p, io_service_t s, const io_name_t type, IOServiceInterestCallback call, void *context, io_object_t *out)
{
    (void)p, (void)type, (void)out;
    if (s == TOUCH) says = call, saysContext = context;
    return 0;
}
static kern_return_t t_hold(io_service_t s, task_port_t task, uint32_t type, io_connect_t *out)
{
    (void)task;
    if (s != DPU || type != 0x70656e72) return kIOReturnUnsupported;
    ++holds;
    *out = 30;
    return 0;
}
static kern_return_t t_letGo(io_connect_t c) { holds -= c == 30; return 0; }
static void t_source(CFRunLoopRef l, CFRunLoopSourceRef s, CFRunLoopMode m) { (void)l, (void)s, (void)m; }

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
#define CFPreferencesCopyValue t_store
#define CFPreferencesSynchronize t_syncStore
#define CFRunLoopTimerCreate t_timer
#define CFRunLoopAddTimer t_add
#define CFRunLoopTimerSetNextFireDate t_again
#define CFRunLoopRun t_run
#define IOServiceGetMatchingServices t_services
#define IOIteratorNext t_next
#define IORegistryEntryCreateCFProperty t_property
#define IOObjectRelease t_drop
#define IOServiceGetMatchingService t_service
#define IORegistryEntrySetCFProperty t_tell
#define IOServiceAddInterestNotification t_interest
#define IOServiceOpen t_hold
#define IOServiceClose t_letGo
#define CFRunLoopAddSource t_source
#define CGRestorePermanentDisplayConfiguration t_restore
#define main agent_main
#include "../piano-panel-rate.c"
#undef main

static int checks, failures;
#define CHECK(c) do { ++checks; if (!(c)) { printf("FAIL %s:%d: %s (panel %.0f Hz)\n", __FILE__, __LINE__, #c, current->rate); ++failures; } } while (0)

static struct mode *at(double rate)
{
    for (unsigned i = 0; i < sizeof modes / sizeof *modes; ++i)
        if (modes[i].rate == rate && modes[i].width == 1600) return &modes[i];
    return NULL;
}
// WindowServer has these displays now: the rate it holds for them, or a configuration of its own at the panel's highest.
static void meet(uint32_t a, uint32_t b)
{
    online[0] = a, online[1] = b;
    onlineCount = b ? 2 : 1;
    struct kept *k = slot();
    current = at(k->set ? k->rate : onlyRate ? onlyRate : 144);
    if (!k->set) choice(true);
    if (!callback) return;
    callback(a, kCGDisplayAddFlag, callbackContext);
    callback(b ? b : a, kCGDisplaySetModeFlag, callbackContext);
}
// Somebody picks a rate in System Settings or Piano Monitor.
static void take(double rate)
{
    current = at(rate);
    choice(false);
    if (callback) callback(PANEL, kCGDisplaySetModeFlag, callbackContext);
}
static void rest(void)
{
    CHECK(armed);
    armed = 0;
    fire(NULL, NULL);
    CHECK(open_ == 0);
}
static int noted(void)
{
    int hz = 0;
    CFTypeRef v = CFDictionaryGetValue(store, CFSTR("PreferredRefreshRate"));
    if (v && CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue(v, kCFNumberIntType, &hz);
    return hz;
}
static void note(int hz)
{
    CFNumberRef n = CFNumberCreate(NULL, kCFNumberIntType, &hz);
    CFDictionarySetValue(store, CFSTR("PreferredRefreshRate"), n);
    CFRelease(n);
}
static void login(void) { armed = 0; CHECK(agent_main() == 0 && callback && armed); }
// The pen's side changed: piano-pen-agent tells the touch driver whether to scan (its own penApply), and the driver, whose scan also needs
// the connection, tells its clients when that changed.
static void penMoves(bool bluetooth, bool magnets, bool coil)
{
    linked = bluetooth, docked = magnets, identified = coil;
    penApply(TOUCH, CHARGER);
    const bool now = linked && scanning;
    if (now == inUse) return;
    inUse = now;
    says(saysContext, TOUCH, kIOMessageServicePropertyChange, NULL);
}
static void quiet(void) { while (armed) rest(); }
// The program ended, which gives back its hold and its own change of the rate, and starts again.
static void again(void)
{
    callback = NULL;
    t_restore();
    lowered = unwilling = false;
    hold = IO_OBJECT_NULL;
    holds = 0;
    login();
}
static void fresh(void)
{
    memset(kept, 0, sizeof kept);
    CFDictionaryRemoveAllValues(store);
    callback = NULL;
    configured = 0;
}

static void pen(void)
{
    // the user's 144; the pen on its charger, connected: nothing
    fresh();
    refusedHz = panelHz = 0;
    meet(PANEL, 0);
    take(144);
    login();
    penMoves(true, true, true);
    quiet();
    CHECK(current == at(144) && !inUse && !holds && !appOnly && noted() == 144);
    // its coil's supply pauses: the magnets hold it all the time
    for (int i = 0; i < 3; ++i) {
        penMoves(true, true, false);
        penMoves(true, true, true);
        quiet();
    }
    CHECK(current == at(144) && !inUse && !holds && !appOnly && !restored && !configured);
    // before piano-pen-agent has said a word the driver scans for a connected pen on its charger: nothing either
    inUse = true;
    says(saysContext, TOUCH, kIOMessageServicePropertyChange, NULL);
    quiet();
    CHECK(current == at(144) && !holds && !appOnly);
    penMoves(true, true, true);
    quiet();

    // lifted: 120 at once, the user's rate kept, and macOS's word about the change starts nothing
    penMoves(true, false, false);
    CHECK(current == at(120) && appOnly == 1 && holds == 1 && slot()->rate == 144);
    quiet();
    CHECK(current == at(120) && appOnly == 1 && !configured && noted() == 144);
    // other messages of the driver
    says(saysContext, TOUCH, kIOMessageServiceIsTerminated, NULL);
    says(saysContext, TOUCH, kIOMessageServicePropertyChange, NULL);
    CHECK(!armed && appOnly == 1 && holds == 1);
    // laid down: one change back
    penMoves(true, true, false);
    CHECK(current == at(144) && restored == 1);
    penMoves(true, true, true);
    quiet();
    CHECK(current == at(144) && restored == 1 && !holds && !configured && noted() == 144);

    // off its charger and gone from Bluetooth
    penMoves(true, false, false);
    quiet();
    penMoves(false, false, false);
    quiet();
    CHECK(current == at(144) && appOnly == 2 && restored == 2 && !holds);

    // the user picks another rate with the pen in hand: it stays, now and after
    penMoves(true, false, false);
    quiet();
    take(60);
    quiet();
    CHECK(current == at(60) && appOnly == 3 && holds == 1 && noted() == 60);
    penMoves(true, true, true);
    quiet();
    CHECK(current == at(60) && slot()->rate == 60 && !configured);
    // and 144 with the pen in hand: saved, and there once it is put away
    penMoves(true, false, false);
    quiet();
    CHECK(current == at(60) && appOnly == 3 && holds == 1);
    take(144);
    quiet();
    CHECK(current == at(120) && appOnly == 4 && noted() == 144 && slot()->rate == 144);
    penMoves(true, true, true);
    quiet();
    CHECK(current == at(144) && !configured);
    // 60, 90 and 120 are the pen's too
    const double fine[] = {60, 90, 120};
    for (int i = 0; i < 3; ++i) {
        take(fine[i]);
        quiet();
        const int changes = appOnly, backs = restored;
        penMoves(true, false, false);
        quiet();
        CHECK(current == at(fine[i]) && holds == 1);
        penMoves(true, true, true);
        quiet();
        CHECK(current == at(fine[i]) && appOnly == changes && restored == backs && !holds && noted() == (int)fine[i]);
    }

    // the agent dies while the rate is lowered: macOS gives 144 back, the next one lowers it again and gives it back
    take(144);
    quiet();
    penMoves(true, false, false);
    quiet();
    again();
    CHECK(current == at(144) && slot()->rate == 144);
    quiet();
    CHECK(current == at(120) && holds == 1 && noted() == 144);
    // it died, and the pen was put away before the next one came
    inUse = scanning = false;
    docked = identified = true;
    again();
    const int changes = appOnly;
    quiet();
    CHECK(current == at(144) && appOnly == changes && !holds && !configured);

    // a display met with the pen in hand starts at the user's rate, and the pen has its own meanwhile
    penMoves(true, false, false);
    quiet();
    meet(PANEL, DESK);
    quiet();
    CHECK(current == at(120) && noted() == 144);
    meet(PANEL, 0);
    quiet();
    penMoves(true, true, true);
    quiet();
    CHECK(current == at(144) && noted() == 144);

    // the panel keeps 144: macOS goes back to it, and is asked once for each pen
    penMoves(true, false, false);
    refusedHz = 120, panelHz = 144;
    rest();
    CHECK(current == at(144) && configured == 1 && slot()->rate == 144);
    refusedHz = 0;
    const int asked = appOnly;
    callback(PANEL, kCGDisplaySetModeFlag, callbackContext);
    quiet();
    CHECK(current == at(144) && appOnly == asked && noted() == 144);
    penMoves(true, true, true);
    quiet();
    penMoves(true, false, false);
    quiet();
    CHECK(current == at(120) && appOnly == asked + 1);
    penMoves(true, true, true);
    quiet();
    CHECK(current == at(144) && !holds);
}

int main(void)
{
    store = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    // a fresh macOS: the panel alone at 144, which nobody chose
    fresh();
    meet(PANEL, 0);
    login();
    rest();
    CHECK(current == at(120) && configured == 1 && listed == 1 && !slot()->ours);   // 120 Hz at the same size and scale
    take(120);   // macOS's own word about that change
    rest();
    CHECK(configured == 1 && noted() == 120);

    // a rate somebody picks is there after a restart, and a display not met before starts at it
    const double rates[] = {60, 90, 144, 120};
    for (int i = 0; i < 4; ++i) {
        fresh();
        meet(PANEL, 0);
        login();
        rest();
        take(rates[i]);
        rest();
        CHECK(current == at(rates[i]) && configured == 1 && noted() == (int)rates[i]);
        callback = NULL;
        meet(PANEL, 0);
        login();
        rest();
        CHECK(current == at(rates[i]) && configured == 1);
        meet(PANEL, DESK);
        rest();
        CHECK(current == at(rates[i]) && noted() == (int)rates[i]);
    }

    // 2026-12-31, tablet 2: the first login after an update, a rate already picked and nothing of the agent's own stored. It set 120.
    for (int i = 0; i < 3; ++i) {
        fresh();
        meet(PANEL, 0);
        take(rates[i]);
        login();
        rest();
        CHECK(current == at(rates[i]) && !configured && noted() == (int)rates[i]);
    }
    // an older rate noted from Piano Monitor does not come back over a later one from System Settings
    fresh();
    note(60);
    meet(PANEL, 0);
    take(144);
    login();
    rest();
    CHECK(current == at(144) && !configured && noted() == 144);
    // where macOS made the configuration itself, the one noted is the start
    fresh();
    note(60);
    meet(PANEL, 0);
    login();
    rest();
    CHECK(current == at(60) && configured == 1);

    // each combination keeps its own: 60 beside the desk display, 144 alone
    fresh();
    meet(PANEL, 0);
    login();
    rest();
    take(144);
    rest();
    meet(PANEL, DESK);
    rest();
    take(60);
    rest();
    const int before = configured;
    meet(PANEL, 0);
    rest();
    CHECK(current == at(144) && configured == before);
    meet(DESK, PANEL);   // reported in the other order: the same combination
    rest();
    CHECK(current == at(60) && configured == before);
    // the panel off under the cover: nothing to choose, nothing noted
    note(90);
    online[0] = TV, onlineCount = 1;
    callback(TV, kCGDisplayRemoveFlag, callbackContext);
    rest();
    CHECK(configured == before && noted() == 90);

    // macOS refuses the change: the next word from macOS tries again
    fresh();
    meet(PANEL, 0);
    login();
    refuse = 1;
    rest();
    CHECK(current == at(144) && slot()->ours);
    refuse = 0;
    callback(PANEL, kCGDisplaySetModeFlag, callbackContext);
    rest();
    CHECK(current == at(120));

    // a macOS with one rate: nothing to set
    fresh();
    onlyRate = 120;
    note(60);
    meet(PANEL, 0);
    login();
    rest();
    CHECK(current == at(120) && !configured && noted() == 60);
    onlyRate = 0;

    // stores that are not what they should be: no choice in them, and the rate noted is not one
    const CFTypeRef odd[] = {CFSTR("junk"), CFArrayCreate(NULL, NULL, 0, &kCFTypeArrayCallBacks),
                             CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks)};
    for (int i = 0; i < 3; ++i) {
        fresh();
        CFDictionarySetValue(store, CFSTR("PreferredRefreshRate"), odd[i]);
        meet(PANEL, 0);
        login();
        storeInstead = odd[i];
        rest();
        storeInstead = NULL;
        CHECK(current == at(120) && configured == 1);
    }

    // the user picks 144 and the panel keeps 60: macOS goes back to 60 and stays there
    fresh();
    meet(PANEL, 0);
    take(60);
    login();
    rest();
    refusedHz = 144, panelHz = 60;
    take(144);
    rest();
    CHECK(current == at(60) && configured == 1);
    take(60);
    rest();
    CHECK(current == at(60) && configured == 1 && noted() == 60);
    // the next request is taken
    refusedHz = 0, panelHz = 144;
    take(144);
    rest();
    CHECK(current == at(144) && configured == 1 && noted() == 144);
    pen();
    printf("panel_rate_host: %d of %d checks passed\n", checks - failures, checks);
    return failures != 0;
}
