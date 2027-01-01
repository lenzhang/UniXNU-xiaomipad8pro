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
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <notify.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

struct mode { size_t width, pixelWidth, pixelHeight; double rate; };
#define RATES(w, pw, ph) {w, pw, ph, 144}, {w, pw, ph, 120}, {w, pw, ph, 90}, {w, pw, ph, 60}
static struct mode modes[] = {RATES(1600, 3200, 2136), {3200, 3200, 2136, 120}, RATES(1000, 2000, 1335), RATES(1200, 2400, 1602),
                              RATES(1400, 2800, 1869), RATES(1800, 3600, 2403)};
enum { LARGE = 1800, NORMAL = 1600 };
static const size_t sizes[] = {LARGE, NORMAL, 1400, 1200, 1000};
// What PianoDpu publishes (dpu_flip_host holds these numbers against its refusals); rows 0: an older driver, which says nothing.
struct limit { int hz, rows; };
static const struct limit silent[4] = {{144, 0}, {120, 0}, {90, 0}, {60, 0}}, today[4] = {{144, 2307}, {120, 2562}, {90, 3416}, {60, 2562}};
static const struct limit *limits = silent;
static bool turned;          // the display stands on its short side: macOS's modes are higher than wide
static int stays;            // the driver keeps the panel at this rate, whatever is asked (0: it takes every rate)
static void (*meanwhile)(void);   // what the user does while the agent's change goes on
static int posts;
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
static bool saving;          // Low Power Mode
static notify_handler_t savingSays;

// WindowServer's store. set: the combination's configuration is there; ours: WindowServer made it itself.
struct kept { char key[16]; int set, ours; double rate; size_t width; };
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
    k->set = 1, k->ours = ours, k->rate = current->rate, k->width = current->width;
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
static size_t across(const struct mode *m) { return m->width; }
static size_t down(const struct mode *m) { return (m->pixelHeight * m->width + m->pixelWidth / 2) / m->pixelWidth; }
static size_t t_width(CGDisplayModeRef m) { return turned ? down((struct mode *)m) : across((struct mode *)m); }
static size_t t_height(CGDisplayModeRef m) { return turned ? across((struct mode *)m) : down((struct mode *)m); }
static size_t t_pw(CGDisplayModeRef m) { return turned ? ((struct mode *)m)->pixelHeight : ((struct mode *)m)->pixelWidth; }
static size_t t_ph(CGDisplayModeRef m) { return turned ? ((struct mode *)m)->pixelWidth : ((struct mode *)m)->pixelHeight; }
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
// As WindowServer does: its word waits with the connection's events, and the callback is called while the program takes them.
static CFMachPortCallBack wakes;
static int waiting;
static void told(void)   // the driver gets the mode in force; macOS tells its clients
{
    if (stays) panelHz = stays, refusedHz = current->rate == stays ? 0 : (int)current->rate;
    ++waiting;
    if (callback && wakes) wakes(NULL, NULL, 0, NULL);
}
static int t_connection(void) { return 7; }
static CGError t_port(int cid, mach_port_t *port) { *port = 9; return cid != 7; }
static CGEventRef t_event(int cid)
{
    if (cid != 7 || !waiting) return NULL;
    --waiting;
    callback(PANEL, kCGDisplaySetModeFlag, callbackContext);
    return (CGEventRef)CFRetain(CFSTR("an event"));
}
static void *t_symbol(void *of, const char *name)
{
    (void)of;
    return !strcmp(name, "SLSMainConnectionID") ? (void *)t_connection : !strcmp(name, "SLSGetEventPort") ? (void *)t_port :
           !strcmp(name, "SLEventCreateNextEvent") ? (void *)t_event : NULL;
}
static CFMachPortRef t_listen(CFAllocatorRef a, mach_port_t port, CFMachPortCallBack cb, CFMachPortContext *c, Boolean *freed)
{
    (void)a, (void)c, (void)freed;
    if (port == 9) wakes = cb;
    return NULL;
}
static CFRunLoopSourceRef t_portSource(CFAllocatorRef a, CFMachPortRef p, CFIndex order) { (void)a, (void)p, (void)order; return NULL; }
static CGError t_complete(CGDisplayConfigRef c, CGConfigureOption o)
{
    (void)c;
    --open_;
    if (o != kCGConfigurePermanently && o != kCGConfigureForAppOnly) return 1;
    current = picked;
    if (o == kCGConfigureForAppOnly) ++appOnly;   // macOS's store keeps the user's
    else choice(false), ++configured;
    told();
    if (meanwhile) {
        void (*user)(void) = meanwhile;
        meanwhile = NULL;
        user();
    }
    return 0;
}
static struct mode *sized(size_t width, double rate)
{
    for (unsigned i = 0; i < sizeof modes / sizeof *modes; ++i)
        if (modes[i].rate == rate && modes[i].width == width) return &modes[i];
    return NULL;
}
static void t_restore(void)   // also what macOS does when the program that changed it ends
{
    ++restored;
    struct mode *kept_ = sized(slot()->width, slot()->rate);
    if (current == kept_) return;
    current = kept_;
    told();
}
static uint32_t t_post(const char *name) { posts += !strcmp(name, "com.unixnu.piano-panel-rate.changed"); return 0; }
static uint32_t t_listenFor(const char *name, int *token, dispatch_queue_t queue, notify_handler_t call)
{
    if (strcmp(name, "com.apple.system.lowpowermode") || queue != dispatch_get_main_queue()) return NOTIFY_STATUS_INVALID_NAME;
    *token = 5;
    savingSays = call;   // it holds nothing: no copy
    return NOTIFY_STATUS_OK;
}
static uint32_t t_state(int token, uint64_t *state) { *state = saving; return token == 5 ? NOTIFY_STATUS_OK : NOTIFY_STATUS_INVALID_TOKEN; }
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
            if (kept[i].key[d] == PANEL) {   // points, as on a Mac with 27.2
                struct mode *m = sized(kept[i].width, kept[i].rate);
                const double value[] = {(double)(turned ? down(m) : across(m)), (double)(turned ? across(m) : down(m)), m->rate};
                const void *keys[] = {CFSTR("Wide"), CFSTR("High"), CFSTR("Hz")}, *values[3];
                for (int j = 0; j < 3; ++j) values[j] = CFNumberCreate(NULL, kCFNumberDoubleType, &value[j]);
                CFDictionaryRef info = CFDictionaryCreate(NULL, keys, values, 3, k, v);
                CFDictionarySetValue(one, CFSTR("CurrentInfo"), info);
                for (int j = 0; j < 3; ++j) CFRelease(values[j]);
                CFRelease(info);
            }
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
    if (s == DPU) {
        for (int i = 0; i < 4; ++i) {
            char name[40];
            snprintf(name, sizeof name, "piano-dpu-scale-rows-%d", limits[i].hz);
            CFStringRef published = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
            const bool it = CFEqual(key, published);
            CFRelease(published);
            if (it && limits[i].rows) return CFNumberCreate(a, kCFNumberIntType, &limits[i].rows);
        }
        return NULL;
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
#define CGDisplayModeGetHeight t_height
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
#define notify_post t_post
#define notify_register_dispatch t_listenFor
#define notify_get_state t_state
#define dlsym t_symbol
#define CFMachPortCreateWithPort t_listen
#define CFMachPortCreateRunLoopSource t_portSource
#define main agent_main
#include "../piano-panel-rate.c"
#undef main

static int checks, failures;
#define CHECK(c) do { ++checks; if (!(c)) { printf("FAIL %s:%d: %s (panel %.0f Hz)\n", __FILE__, __LINE__, #c, current->rate); ++failures; } } while (0)

static struct mode *at(double rate) { return sized(NORMAL, rate); }
// WindowServer has these displays now: the rate it holds for them, or a configuration of its own at the panel's highest.
static void meet(uint32_t a, uint32_t b)
{
    online[0] = a, online[1] = b;
    onlineCount = b ? 2 : 1;
    struct kept *k = slot();
    current = k->set ? sized(k->width, k->rate) : at(onlyRate ? onlyRate : 144);
    if (!k->set) choice(true);
    if (!callback) return;
    callback(a, kCGDisplayAddFlag, callbackContext);
    callback(b ? b : a, kCGDisplaySetModeFlag, callbackContext);
}
// Somebody picks a rate in System Settings or Piano Monitor.
static void take(double rate)
{
    current = sized(current->width, rate);
    choice(false);
    told();
}
// Or a size, in System Settings: with the rate it finds.
static void resize(size_t width)
{
    if (current->width == width) return;
    current = sized(width, current->rate);
    choice(false);
    told();
}
// A program's own mode, as long as it runs.
static void plays(size_t width, double rate)
{
    current = sized(width, rate);
    told();
}
static void rest(void)
{
    CHECK(armed);
    armed = 0;
    const int before = posts;
    fire(NULL, NULL);
    CHECK(open_ == 0 && posts == before + 1);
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
static void quiet(void)   // it comes to an end by itself, and soon
{
    int looks = 0;
    while (armed && looks < 8) rest(), ++looks;
    CHECK(!armed);
}
// The program ended, which gives back its hold and its own change of the rate, and starts again.
static void again(void)
{
    callback = NULL;
    t_restore();
    lowered = unwilling = false;
    memset(&last, 0, sizeof last);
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
    lowered = unwilling = false;
    memset(&last, 0, sizeof last);
    refusedHz = panelHz = stays = appOnly = restored = 0;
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

static void saves(bool on) { saving = on; savingSays(5); }

// Low Power Mode: 60 Hz at most, the user's rate kept and back with the mode off; the pen's 120 under it.
static void lowPower(void)
{
    const double rates[] = {60, 90, 120, 144};
    for (int i = 0; i < 4; ++i)
        for (int used = 0; used < 2; ++used) {
            const double plain = used && rates[i] == 144 ? 120 : rates[i];
            fresh();
            meet(PANEL, 0);
            take(rates[i]);
            login();
            penMoves(true, !used, !used);
            quiet();
            saves(true);
            quiet();
            CHECK(current == at(60) && slot()->rate == rates[i] && noted() == (int)rates[i] && !configured && holds == used);
            // macOS says it again, and the display wakes to what macOS keeps
            const int made = appOnly;
            saves(true);
            told();
            quiet();
            CHECK(current == at(60) && appOnly == made);
            t_restore();
            quiet();
            CHECK(current == at(60) && noted() == (int)rates[i]);
            // the pen is lifted or laid down under it
            penMoves(true, used, used);
            quiet();
            CHECK(current == at(60) && holds == !used);
            penMoves(true, !used, !used);
            quiet();
            // the program ends and comes again in the mode
            again();
            quiet();
            CHECK(current == at(60) && slot()->rate == rates[i] && noted() == (int)rates[i]);
            saves(false);
            quiet();
            CHECK(current == at(plain) && slot()->rate == rates[i] && noted() == (int)rates[i] && !configured && holds == used);
            penMoves(true, true, true);
            quiet();
            CHECK(current == at(rates[i]) && !lowered);
        }
    // a rate picked in the mode: kept, and in force with the mode off
    fresh();
    meet(PANEL, 0);
    take(144);
    login();
    quiet();
    saves(true);
    quiet();
    take(90);
    quiet();
    CHECK(current == at(60) && slot()->rate == 90 && noted() == 90);
    // and a size
    resize(1400);
    quiet();
    CHECK(current == sized(1400, 60) && noted() == 90);
    saves(false);
    quiet();
    CHECK(current == sized(1400, 90) && slot()->rate == 90 && noted() == 90);
    // the mode is on at the login
    saving = true;
    fresh();
    meet(PANEL, 0);
    take(120);
    login();
    quiet();
    CHECK(current == at(60) && slot()->rate == 120 && noted() == 120);
    saves(false);
    quiet();
    CHECK(current == at(120) && !lowered);
}

// What the panel has to run: the highest rate up to the one chosen whose limit the size keeps, and with a pen in use not 144.
static double due(size_t width, double chosen, bool withPen)
{
    const int rows = (int)sized(width, 60)->pixelHeight;
    double best = 0;
    for (int i = 0; i < 4; ++i)
        if (limits[i].hz <= chosen && limits[i].hz > best && (!limits[i].rows || rows <= limits[i].rows)) best = limits[i].hz;
    return withPen && best == 144 ? 120 : best;
}
#define STANDS(w, chosen, withPen) do { \
        CHECK(current == sized(w, due(w, chosen, withPen)) && noted() == (int)(chosen)); \
        CHECK(slot()->width == (w) && slot()->rate == due(w, chosen, false) && !slot()->ours); \
        CHECK((lowered != 0) == (due(w, chosen, withPen) != due(w, chosen, false)) && holds == (withPen)); \
    } while (0)
static void penIs(bool used) { penMoves(true, !used, !used); }

// Every size, rate and pen from every other one, with the limits of today's driver and of three others.
static void sizeRatePen(void)
{
    static const struct limit other[3][4] = {{{144, 2200}, {120, 2300}, {90, 3416}, {60, 2562}},    // 120 Hz does not carry the largest: 90 does
                                             {{144, 2136}, {120, 2136}, {90, 2136}, {60, 2500}},    // 60 alone does
                                             {{144, 2500}, {120, 2300}, {90, 2300}, {60, 2500}}};   // never above the rate chosen
    const double rates[] = {60, 90, 120, 144};
    for (int table = 0; table < 4; ++table)
        for (int r = 0; r < 4; ++r)
            for (int from = 0; from < 10; ++from)
                for (int to = 0; to < 10; ++to) {
                    limits = table ? other[table - 1] : today;
                    turned = (from + to) % 3 == 0;
                    fresh();
                    meet(PANEL, 0);
                    take(rates[r]);
                    login();
                    penIs(from % 2);
                    quiet();
                    resize(sizes[from / 2]);
                    quiet();
                    STANDS(sizes[from / 2], rates[r], from % 2);
                    // there, both changes within one look, in either order, or one after the other; and back
                    for (int way = 0; way < 4; ++way) {
                        const int aim = way % 2 ? from : to;
                        if (way < 2) penIs(aim % 2);
                        if (way == 1) quiet();
                        resize(sizes[aim / 2]);
                        if (way == 3) quiet();
                        penIs(aim % 2);
                        quiet();
                        STANDS(sizes[aim / 2], rates[r], aim % 2);
                    }
                    // the display sleeps and wakes: macOS tells of it with nothing changed, or from its store
                    const int made = configured + appOnly;
                    told();
                    quiet();
                    CHECK(configured + appOnly == made);
                    STANDS(sizes[from / 2], rates[r], from % 2);
                    t_restore();
                    quiet();
                    STANDS(sizes[from / 2], rates[r], from % 2);
                    // the next login, or the agent ended and came again: a size's rate is there at once, without a change
                    again();
                    CHECK(current->rate == due(sizes[from / 2], rates[r], false));
                    quiet();
                    STANDS(sizes[from / 2], rates[r], from % 2);
                    penIs(false);
                    quiet();
                    STANDS(sizes[from / 2], rates[r], false);
                }
    limits = today;
    turned = false;
}

static void userResizesBack(void) { resize(NORMAL); }
static void userResizesBackAt144(void) { plays(NORMAL, 144), choice(false); }   // from a list read before the change
static void userInsists(void) { take(144); }
static void userResizesLarge(void) { resize(LARGE); }
static void begin(double rate)
{
    fresh();
    meet(PANEL, 0);
    take(rate);
    login();
    quiet();
}

static void sizeAlone(void)
{
    // as measured on tablet 1 on 2027-01-01: 144 chosen, then the largest size, which ran at 144 with about 25 pictures a second
    limits = today;
    begin(144);
    resize(LARGE);
    CHECK(current == sized(LARGE, 144));
    quiet();
    CHECK(current == sized(LARGE, 120) && slot()->rate == 120 && noted() == 144 && configured == 1 && !appOnly);
    resize(NORMAL);
    CHECK(current == at(120));
    quiet();
    CHECK(current == at(144) && slot()->rate == 144 && noted() == 144 && configured == 2);
    // chosen at the largest size, from a lower rate
    begin(60);
    resize(LARGE);
    quiet();
    take(144);
    quiet();
    STANDS(LARGE, 144, false);
    // and another rate there: that one is the choice, also after the size goes
    take(90);
    quiet();
    STANDS(LARGE, 90, false);
    resize(NORMAL);
    quiet();
    STANDS(NORMAL, 90, false);
    // 120 chosen in Piano Monitor while the size makes it 120: it writes the choice itself
    begin(144);
    resize(LARGE);
    quiet();
    take(120);
    note(120);
    quiet();
    resize(NORMAL);
    quiet();
    STANDS(NORMAL, 120, false);

    // a size or a rate picked while the agent's change goes on, down and up
    void (*const user[])(void) = {userResizesBack, userResizesBackAt144, userInsists};
    for (int i = 0; i < 3; ++i)
        for (int used = 0; used < 2; ++used) {
            begin(144);
            penIs(used);
            resize(LARGE);
            quiet();
            meanwhile = user[i];
            take(144);
            quiet();
            CHECK(!meanwhile);
            STANDS(i < 2 ? NORMAL : LARGE, 144, used);
            resize(LARGE);
            quiet();
            resize(NORMAL);
            meanwhile = userResizesLarge;
            quiet();
            CHECK(!meanwhile);
            STANDS(LARGE, 144, used);
            penIs(false);
            quiet();
        }

    // an older driver says nothing of rows: no size changes a rate
    limits = silent;
    begin(144);
    resize(LARGE);
    quiet();
    CHECK(current == sized(LARGE, 144) && configured == 0);
    limits = today;

    // another combination of displays has its own size, the choice is the same; the other display's modes are never touched
    begin(144);
    resize(LARGE);
    quiet();
    meet(PANEL, DESK);
    quiet();
    CHECK(current == at(144) && noted() == 144);
    resize(LARGE);
    quiet();
    STANDS(LARGE, 144, false);
    resize(NORMAL);
    quiet();
    STANDS(NORMAL, 144, false);
    meet(PANEL, 0);
    quiet();
    STANDS(LARGE, 144, false);
    resize(NORMAL);
    quiet();
    STANDS(NORMAL, 144, false);
    // one with a 120 of the user's own, met while the pen has the panel at 120: that is its choice, and stays when the pen is put away
    meet(PANEL, DESK);
    quiet();
    take(120);
    quiet();
    meet(PANEL, 0);
    quiet();
    STANDS(NORMAL, 144, false);
    penIs(true);
    quiet();
    meet(PANEL, DESK);
    quiet();
    STANDS(NORMAL, 120, true);
    penIs(false);
    quiet();
    STANDS(NORMAL, 120, false);
}

static void refusals(void)
{
    // the panel keeps 144 at the largest size: macOS says so too, and it is asked again only after something changed
    limits = today;
    begin(144);
    stays = 144;
    resize(LARGE);
    quiet();
    CHECK(current == sized(LARGE, 144) && slot()->rate == 144 && noted() == 144 && configured == 2);
    told();
    quiet();
    CHECK(configured == 2);
    stays = refusedHz = panelHz = 0;
    resize(NORMAL);
    quiet();
    resize(LARGE);
    quiet();
    STANDS(LARGE, 144, false);
    // and on the way back it keeps 120
    stays = 120;
    resize(NORMAL);
    quiet();
    CHECK(current == at(120) && slot()->rate == 120 && noted() == 144);
    told();
    const int made = configured;
    quiet();
    CHECK(configured == made);
    stays = refusedHz = panelHz = 0;
    penIs(true);
    penIs(false);
    quiet();
    STANDS(NORMAL, 144, false);
    // macOS refuses the change up: its next word tries again, and the choice is still known
    resize(LARGE);
    quiet();
    resize(NORMAL);
    refuse = 1;
    quiet();
    CHECK(current == at(120) && noted() == 144);
    refuse = 0;
    told();
    quiet();
    STANDS(NORMAL, 144, false);
}

static void games(void)
{
    // a program's own mode is not taken for the user's: not noted, not saved; only a picture the scaler cannot carry gets its lower rate
    limits = today;
    const size_t homes[] = {LARGE, NORMAL};
    for (int c = 0; c < 4; ++c)
    for (int h = 0; h < 2; ++h)
        for (int i = 0; i < 5; ++i)
            for (int r = 0; r < 4; ++r) {
                const double rate = today[r].hz, chosen = today[c].hz;
                begin(chosen);
                resize(homes[h]);
                quiet();
                plays(sizes[i], rate);
                quiet();
                CHECK(current == sized(sizes[i], due(sizes[i], rate, false)));
                CHECK(slot()->width == homes[h] && slot()->rate == due(homes[h], chosen, false) && noted() == (int)chosen);
                t_restore();
                quiet();
                STANDS(homes[h], chosen, false);
            }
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
    lowPower();
    sizeRatePen();
    sizeAlone();
    refusals();
    games();
    printf("panel_rate_host: %d of %d checks passed\n", checks - failures, checks);
    return failures != 0;
}
