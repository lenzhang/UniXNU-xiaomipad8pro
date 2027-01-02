// SPDX-License-Identifier: BSD-2-Clause-Patent
// piano-osk.m against stand-ins for everything it can change or ask: the preferences, Universal Access, the notifications,
// the I/O Registry, the login session. The names are replaced before the program is compiled, so nothing here can
// reach this Mac's own.
#import <AppKit/AppKit.h>
#import <Carbon/Carbon.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOReturn.h>
#include <IOKit/hid/IOHIDKeys.h>
#include <IOKit/hid/IOHIDLib.h>
#include <IOKit/hid/IOHIDUsageTables.h>
#include <IOKit/hidsystem/IOHIDLib.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <notify.h>
#include <os/log.h>
#include "OskPolicy.h"

#define TOUCH_KEYBOARD_ID "com.unixnu.inputmethod.touchkeyboard"
#define TOUCH_KEYBOARD_PRODUCT "PianoTouchKeyboard"
#define TOUCH_KEYBOARD_APP "/Library/Input Methods/PianoTouchKeyboard.app"
#define UA "com.apple.universalaccess|"
#define OWN "com.unixnu.piano|"
#define MARK OWN "systemKeyboardTurnedOff"
#define PINYIN "com.apple.inputmethod.SCIM"
#undef assert
#define assert(e) ((e) ? (void)0 : (fprintf(stderr, "osk_daemon_host.m:%d: %s\n", __LINE__, #e), exit(1)))

static struct {
    __unsafe_unretained NSString *name;
    uid_t uid;
    bool locked, switchControl, cover, probing;
    int switchReads, switchWrites, refuses, badSyncs;  // of the system keyboard's switch; so many writes do nothing, so many synchronizations fail
    bool denyScreen, denyActivity, denyWakeHid, denyListenAccess;
    bool displayOff, noDisplayService, cgDisplayAsleep, unsealed;
    int screenOpens, screenCloses, wakeOpens, wakeCloses, openWakeDevices, declarations, releases;
    uint64_t nowNs;
    IOHIDValueCallback tip;
    uint64_t modeState, pageState;
    int modePosts;
} world;
static NSMutableDictionary<NSString *, id> *prefs;
static NSMutableArray<NSString *> *writes;
static NSMutableDictionary<NSNumber *, NSDictionary *> *devices;  // the HID devices in the registry
static NSMutableDictionary<NSString *, NSMutableDictionary *> *sources;
static NSMutableArray<dispatch_block_t> *later;
static NSMutableArray<NSNumber *> *iterator;
static notify_handler_t hostPageHandler, hostByHandHandler;
static const io_service_t kCover = 1, kDisplay = 2, kRootDomain = 3;

#pragma mark Preferences and Universal Access

static NSString *at(CFStringRef key, CFStringRef domain) { return [NSString stringWithFormat:@"%@|%@", domain, key]; }
static CFPropertyListRef copyValue(CFStringRef key, CFStringRef domain) { return CFBridgingRetain(prefs[at(key, domain)]); }
static Boolean boolValue(CFStringRef key, CFStringRef domain, Boolean *valid) {
    if (valid) *valid = prefs[at(key, domain)] != nil;
    return [prefs[at(key, domain)] boolValue];
}
static void setValue(CFStringRef key, CFPropertyListRef value, CFStringRef domain) {
    prefs[at(key, domain)] = (__bridge id)value;
    [writes addObject:at(key, domain)];
}
static Boolean synchronize(CFStringRef domain) {
    if (![(__bridge NSString *)domain isEqual:@"com.apple.universalaccess"] || !world.badSyncs) return true;
    --world.badSyncs;
    return false;
}

static bool systemKeyboard(void) { return [prefs[@UA "virtualKeyboardOnOff"] boolValue]; }
static Boolean uaIsEnabled(void) { ++world.switchReads; return systemKeyboard(); }
static Boolean uaSwitchControl(void) { return world.switchControl; }
static int mkbDeviceLockState(CFDictionaryRef options) {
    (void)options;
    return world.unsealed ? 0 : 1;
}
// What Apple's function does with its arguments (W-243; the sister port's 486cc9b0).
static void uaSetEnabled(Boolean enabled, Boolean dwell, Boolean assistiveControl, Boolean dwellToo) {
    assert(assistiveControl && dwellToo && !enabled);
    ++world.switchWrites;
    if (world.refuses) {
        --world.refuses;
        return;
    }
    setValue(CFSTR("virtualKeyboardOnOff"), enabled ? kCFBooleanTrue : kCFBooleanFalse, CFSTR("com.apple.universalaccess"));
    const bool change = [prefs[@UA "dwellEnabled"] boolValue] != dwell;
    if (change) setValue(CFSTR("dwellEnabled"), dwell ? kCFBooleanTrue : kCFBooleanFalse, CFSTR("com.apple.universalaccess"));
}
static void *openLibrary(const char *path, int mode) { (void)path, (void)mode; return &world; }
static void *symbol(void *library, const char *name) {
    assert(library == &world);
    if (!strcmp(name, "UAVirtualKeyboardIsEnabled")) return (void *)uaIsEnabled;
    if (!strcmp(name, "UAVirtualKeyboardSetEnabled")) return (void *)uaSetEnabled;
    if (!strcmp(name, "MKBGetDeviceLockState")) return (void *)mkbDeviceLockState;
    assert(!strcmp(name, "UASwitchControlIsEnabled"));
    return (void *)uaSwitchControl;
}

#pragma mark Input sources (kept as guards so fault injections touching TIS are caught immediately)

__unused static CFArrayRef sourceList(CFDictionaryRef filter, Boolean all) {
    assert(all);
    NSDictionary *want = (__bridge NSDictionary *)filter;
    NSString *identifier = want[(__bridge id)kTISPropertyBundleID] ?: want[(__bridge id)kTISPropertyInputSourceID];
    return CFBridgingRetain(sources[identifier] ? @[sources[identifier]] : @[]);
}
static OSStatus setSource(TISInputSourceRef source, CFStringRef key, bool on) {
    NSMutableDictionary *s = (__bridge NSMutableDictionary *)(void *)source;
    s[(__bridge id)key] = @(on);
    [writes addObject:[NSString stringWithFormat:@"input source %@", s[@"id"]]];
    return noErr;
}
__unused static OSStatus enableSourceOnly(TISInputSourceRef s) { return setSource(s, kTISPropertyInputSourceIsEnabled, true); }
__unused static OSStatus disableSource(TISInputSourceRef s) { return setSource(s, kTISPropertyInputSourceIsEnabled, false); }
static void addSource(NSString *identifier) { sources[identifier] = [@{@"id": identifier} mutableCopy]; }

#pragma mark Darwin notifications

static uint32_t hostNotifyCheck(const char *name, int *token) { (void)name; *token = 11; return 0; }
static uint32_t hostNotifyDispatch(const char *name, int *token, dispatch_queue_t queue, notify_handler_t handler) {
    (void)queue;
    if (!strcmp(name, OSK_BY_HAND_NAME)) {  // the desktop's alone
        assert(world.uid);
        *token = 13;
        hostByHandHandler = [handler copy];
        return 0;
    }
    assert(!world.uid && !strcmp(name, OSK_PAGE_NAME));
    *token = 12;
    hostPageHandler = [handler copy];
    return 0;
}
static uint32_t hostNotifyGetState(int token, uint64_t *state) {
    assert(token == 11 || token == 12);
    *state = token == 11 ? world.modeState : world.pageState;
    return 0;
}
// piano-osk writes its own state and no other.
static uint32_t hostNotifySetState(int token, uint64_t state) {
    assert(token == 11);
    world.modeState = state;
    return 0;
}
static uint32_t hostNotifyPost(const char *name) {
    char own[64];
    snprintf(own, sizeof(own), OSK_MODE_FORMAT, world.uid);
    assert(!strcmp(name, own));
    ++world.modePosts;
    return 0;
}

#pragma mark The registry

static id property(io_registry_entry_t entry, CFStringRef key) {
    NSString *k = (__bridge NSString *)key;
    if (entry == kCover) return !world.probing && [k isEqual:@"piano-keyboard-attached"] ? @(world.cover) : nil;
    if (entry == kDisplay) {
        if (world.noDisplayService) return nil;
        if ([k isEqual:@"piano-display-power"]) return @(!world.displayOff);
        if ([k isEqual:@"piano-display-power-messages"]) return @YES;
        return nil;
    }
    if (entry == kRootDomain) return nil;
    return devices[@(entry)][k];
}
static CFTypeRef createProperty(io_registry_entry_t entry, CFStringRef key, CFAllocatorRef a, IOOptionBits o) {
    (void)a, (void)o;
    return CFBridgingRetain(property(entry, key));
}
static CFTypeRef searchProperty(io_registry_entry_t entry, const io_name_t plane, CFStringRef key, CFAllocatorRef a, IOOptionBits o) {
    (void)plane;
    return createProperty(entry, key, a, o);
}
static kern_return_t entryID(io_registry_entry_t entry, uint64_t *identifier) { *identifier = entry; return KERN_SUCCESS; }
static kern_return_t className(io_object_t entry, io_name_t name) { (void)entry; strlcpy(name, "IOHIDDevice", sizeof(io_name_t)); return KERN_SUCCESS; }
static kern_return_t retainObject(io_object_t entry) { (void)entry; return KERN_SUCCESS; }
static kern_return_t releaseObject(io_object_t entry) { (void)entry; return KERN_SUCCESS; }
static io_object_t nextObject(io_iterator_t it) {
    (void)it;
    if (!iterator.count) return 0;
    const io_object_t next = iterator.firstObject.unsignedIntValue;
    [iterator removeObjectAtIndex:0];
    return next;
}
static kern_return_t addInterest(IONotificationPortRef port, io_service_t service, const io_name_t type, IOServiceInterestCallback callback,
                                 void *context, io_object_t *notification) {
    (void)port, (void)type, (void)callback, (void)context;
    assert(service == kCover || service == kDisplay || service == kRootDomain);
    *notification = service + 10;
    return KERN_SUCCESS;
}

#pragma mark Wake HID devices and one-shot user activity

@interface HostHidDevice : NSObject
@property io_service_t entry;
@property (strong) NSDictionary *props;
@property BOOL isScreen;
@property BOOL opened;
@property IOHIDValueCallback valueCallback;
@property void *valueContext;
@property IOHIDReportCallback reportCallback;
@property void *reportContext;
@end
@implementation HostHidDevice
@end
static NSMutableDictionary<NSNumber *, HostHidDevice *> *openWakeByEntry;

static IOHIDAccessType checkHidAccess(IOHIDRequestType type) {
    assert(type == kIOHIDRequestTypeListenEvent);
    return world.denyListenAccess ? kIOHIDAccessTypeDenied : kIOHIDAccessTypeGranted;
}
static IOHIDDeviceRef createHidDevice(CFAllocatorRef allocator, io_service_t service) {
    (void)allocator;
    NSDictionary *props = devices[@(service)];
    if (!props) return NULL;
    HostHidDevice *dev = [HostHidDevice new];
    dev.entry = service;
    dev.props = props;
    dev.isScreen = [props[@kIOHIDProductKey] isEqual:@"Piano Touch Screen (native)"] &&
                   [props[@kIOHIDPrimaryUsagePageKey] isEqual:@13] &&
                   [props[@kIOHIDPrimaryUsageKey] isEqual:@4];
    return (IOHIDDeviceRef)CFBridgingRetain(dev);
}
static bool inHidCallback;
static IOReturn openHidDevice(IOHIDDeviceRef ref, IOOptionBits options) {
    HostHidDevice *dev = (__bridge HostHidDevice *)(void *)ref;
    assert(dev && !options);
    if (dev.isScreen) {
        ++world.screenOpens;
        if (world.denyScreen) return kIOReturnNotPermitted;
        dev.opened = YES;
        return kIOReturnSuccess;
    }
    ++world.wakeOpens;
    if (world.denyWakeHid) return kIOReturnNotPermitted;
    dev.opened = YES;
    ++world.openWakeDevices;
    openWakeByEntry[@(dev.entry)] = dev;
    return kIOReturnSuccess;
}
static void matchTips(IOHIDDeviceRef ref, CFDictionaryRef matching) {
    HostHidDevice *dev = (__bridge HostHidDevice *)(void *)ref;
    NSDictionary *match = (__bridge NSDictionary *)matching;
    assert(dev && dev.isScreen && [match[@kIOHIDElementUsagePageKey] isEqual:@13] && [match[@kIOHIDElementUsageKey] isEqual:@0x42]);
}
static void matchMultiple(IOHIDDeviceRef ref, CFArrayRef multiple) {
    HostHidDevice *dev = (__bridge HostHidDevice *)(void *)ref;
    NSArray *arr = (__bridge NSArray *)multiple;
    assert(dev && !dev.isScreen && arr.count > 0);
}
static void registerHidValue(IOHIDDeviceRef ref, IOHIDValueCallback callback, void *context) {
    HostHidDevice *dev = (__bridge HostHidDevice *)(void *)ref;
    assert(dev && (!context || !dev.isScreen));
    if (dev.isScreen) world.tip = callback;
    else dev.valueCallback = callback, dev.valueContext = context;
}
static void registerHidReport(IOHIDDeviceRef ref, uint8_t *report, CFIndex reportLength, IOHIDReportCallback callback, void *context) {
    HostHidDevice *dev = (__bridge HostHidDevice *)(void *)ref;
    assert(dev && !dev.isScreen && report && reportLength >= 21 && !context);
    dev.reportCallback = callback;
}
static void checkLoop(IOHIDDeviceRef ref, CFRunLoopRef loop, CFStringRef mode) {
    assert(ref && loop == CFRunLoopGetMain() && CFEqual(mode, kCFRunLoopDefaultMode));
}
static IOReturn closeHidDevice(IOHIDDeviceRef ref, IOOptionBits options) {
    HostHidDevice *dev = (__bridge HostHidDevice *)(void *)ref;
    assert(dev && !options && dev.opened);
    assert(!inHidCallback);  // IOKit goes on with the device after its callback
    dev.opened = NO;
    if (dev.isScreen) {
        assert(!world.tip);
        ++world.screenCloses;
    } else {
        assert(!dev.valueCallback && !dev.reportCallback);
        [openWakeByEntry removeObjectForKey:@(dev.entry)];
        --world.openWakeDevices;
        ++world.wakeCloses;
    }
    return kIOReturnSuccess;
}
typedef struct {
    IOHIDElementCookie cookie;
    uint32_t page;
    uint32_t usage;
    CFIndex value;
} HostHidValue;
static CGDirectDisplayID mainDisplayID(void) { return 1; }
static boolean_t displayIsAsleep(CGDirectDisplayID display) {
    assert(display == 1);
    return world.cgDisplayAsleep;
}
static uint64_t touchClock(clockid_t clock) {
    assert(clock == CLOCK_MONOTONIC_RAW);
    return world.nowNs;
}
static IOReturn declareActivity(CFStringRef name, IOPMUserActiveType type, IOPMAssertionID *assertion) {
    assert(CFEqual(name, CFSTR("PianoTouch")) && type == kIOPMUserActiveLocal && *assertion == kIOPMNullAssertionID);
    *assertion = ++world.declarations;
    return world.denyActivity ? kIOReturnError : kIOReturnSuccess;
}
static IOReturn releaseActivity(IOPMAssertionID assertion) {
    assert(!world.denyActivity && assertion == (IOPMAssertionID)world.declarations);
    ++world.releases;
    return kIOReturnSuccess;
}

@interface HostWorkspace : NSObject
+ (instancetype)sharedWorkspace;
- (NSNotificationCenter *)notificationCenter;
@end
@implementation HostWorkspace
+ (instancetype)sharedWorkspace { return [self new]; }
- (NSNotificationCenter *)notificationCenter { return [NSNotificationCenter new]; }
@end

static uid_t userID(void) { return world.uid; }
static CFDictionaryRef copySession(void) { return CFBridgingRetain(@{@"CGSSessionScreenIsLocked": @(world.locked)}); }
static void after(dispatch_time_t when, dispatch_queue_t queue, dispatch_block_t block) {
    (void)queue;
    assert(when > dispatch_time(DISPATCH_TIME_NOW, 4 * NSEC_PER_SEC));
    [later addObject:block];
}

#define CFPreferencesCopyAppValue copyValue
#define CFPreferencesGetAppBooleanValue boolValue
#define CFPreferencesSetAppValue setValue
#define CFPreferencesAppSynchronize synchronize
#define dlopen openLibrary
#define dlsym symbol
#define TISCreateInputSourceList sourceList
#define TISEnableInputSource enableSourceOnly
#define TISDisableInputSource disableSource
#define notify_register_check hostNotifyCheck
#define notify_register_dispatch hostNotifyDispatch
#define notify_get_state hostNotifyGetState
#define notify_set_state hostNotifySetState
#define notify_post hostNotifyPost
#define IORegistryEntryCreateCFProperty createProperty
#define IORegistryEntrySearchCFProperty searchProperty
#define IORegistryEntryGetRegistryEntryID entryID
#define IOObjectGetClass className
#define IOObjectRetain retainObject
#define IOObjectRelease releaseObject
#define IOIteratorNext nextObject
#define IOServiceAddInterestNotification addInterest
#define IOHIDCheckAccess checkHidAccess
#define IOHIDDeviceCreate createHidDevice
#define IOHIDDeviceOpen openHidDevice
#define IOHIDDeviceSetInputValueMatching matchTips
#define IOHIDDeviceSetInputValueMatchingMultiple matchMultiple
#define IOHIDDeviceRegisterInputValueCallback registerHidValue
#define IOHIDDeviceRegisterInputReportCallback registerHidReport
#define IOHIDDeviceScheduleWithRunLoop checkLoop
#define IOHIDDeviceUnscheduleFromRunLoop checkLoop
#define IOHIDDeviceClose closeHidDevice
#define IOHIDValueGetElement(v) ((IOHIDElementRef)(v))
#define IOHIDElementGetCookie(e) (((const HostHidValue *)(e))->cookie)
#define IOHIDElementGetUsagePage(e) (((const HostHidValue *)(e))->page)
#define IOHIDElementGetUsage(e) (((const HostHidValue *)(e))->usage)
#define IOHIDValueGetIntegerValue(v) (((const HostHidValue *)(v))->value)
#define CGMainDisplayID mainDisplayID
#define CGDisplayIsAsleep displayIsAsleep
#define clock_gettime_nsec_np touchClock
#define IOPMAssertionDeclareUserActivity declareActivity
#define IOPMAssertionRelease releaseActivity
#define NSWorkspace HostWorkspace
#define getuid userID
#define geteuid userID
#define CGSessionCopyCurrentDictionary copySession
#define dispatch_after(when, queue, ...) after(when, queue, __VA_ARGS__)
#define main programMain
#ifndef PROGRAM
#define PROGRAM "../piano-osk.m"
#endif
#include PROGRAM
#undef main
#undef dispatch_after

static void clearWakeDevices(void) {
    for (unsigned i = 0; i < kMaxWakeDevices; ++i) {
        WakeHidEntry *entry = &gWakeDevices[i];
        if (!entry->inUse) continue;
        closeWakeEntry(entry);
        IOObjectRelease(entry->service);
        memset(entry, 0, sizeof(*entry));
    }
}

#pragma mark What happens

static NSDictionary *touchKeyboardDict(uid_t uid) {
    return @{@kIOHIDProductKey: @TOUCH_KEYBOARD_PRODUCT, @kIOHIDSerialNumberKey: @(uid).stringValue,
             @kIOHIDBuiltInKey: @YES, @kIOHIDPrimaryUsagePageKey: @1, @kIOHIDPrimaryUsageKey: @6};
}
static void pump(double seconds) {
    const CFAbsoluteTime end = CFAbsoluteTimeGetCurrent() + seconds;
    while (CFAbsoluteTimeGetCurrent() < end) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, true);
}
static void deviceComes(io_service_t entry, NSDictionary *what) {
    devices[@(entry)] = what;
    [iterator addObject:@(entry)];
    hidMatchedCallback(NULL, 0);
    pump(0.01);
}
static void deviceGoes(io_service_t entry) {
    [devices removeObjectForKey:@(entry)];
    [iterator addObject:@(entry)];
    hidTerminatedCallback(NULL, 0);
    pump(0.01);
}
static void touchDeviceComes(uid_t uid) { deviceComes(1000 + uid, touchKeyboardDict(uid)); }
static void touchDeviceGoes(uid_t uid) { deviceGoes(1000 + uid); }
// piano-unlockd's word of the page; it stays there for a piano-osk that starts later.
static void setPage(enum OskPage page) {
    world.pageState = page;
    if (hostPageHandler) hostPageHandler(12);
    pump(0.01);
}
static void setCover(bool on) {
    world.probing = false;
    world.cover = on;
    coverInterestCallback(NULL, kCover, kIOMessageServicePropertyChange, NULL);
    pump(0.01);
}
static void setLocked(bool on) {
    world.locked = on;
    lockCallback(NULL, NULL, on ? SCREEN_LOCKED : SCREEN_UNLOCKED, NULL, NULL);
    pump(0.01);
}
static enum OskMode touchMode(void) { return (enum OskMode)(world.modeState & OSK_MODE_BITS); }
static bool touchKeyboard(void) { return touchMode() == OSK_AUTO; }
static bool touchLockKeyboard(void) { return touchMode() == OSK_ALWAYS; }
// Any keyboard on the glass at the login window or on the lock screen.
static bool anyKeyboard(void) { return systemKeyboard() || (devices[@(1000 + world.uid)] && touchLockKeyboard()); }

static void endSession(void) {
    stopWatchingScreen();
    clearWakeDevices();
    [later removeAllObjects];
    pump(0.01);
}

// The program starts in a session of this user, as its main does after it has set up its notifications.
static void begin(uid_t uid) {
    stopWatchingScreen();
    clearWakeDevices();
    world.uid = uid;
    world.modeState = 0;
    hostPageHandler = hostByHandHandler = nil;
    gRunning = gLocked = gByHand = gCoverAttached = gCoverKnown = false;
    gKeybagLocked = true;
    gDisplayOff = gDisplayKnown = gDisplayMarked = false;
    gCoverService = gCoverInterest = 0;
    gDisplayService = gDisplayInterest = 0;
    gRootDomainService = gRootDomainInterest = 0;
    gExternalCount = 0;
    gMode = -1;
    gPageToken = NOTIFY_TOKEN_INVALID;
    gWake = (OskWake){0};
    gActive = true;
    openNotifications();
    [iterator addObject:@(kCover)];
    drainCoverIterator(0, false);
    [iterator addObject:@(kDisplay)];
    drainDisplayIterator(0);
    [iterator addObject:@(kRootDomain)];
    drainRootDomainIterator(0);
    [iterator addObjectsFromArray:devices.allKeys];
    drainHidMatched(0, false);
    readLocked();
    refreshKeybagLocked();
    refreshDisplayOff();
    removeOldMarks();
    gRunning = true;
    syncWakeDevices();
    startPolicy();
    turnSystemKeyboardOffOnce();
    pump(0.02);
}

// Our own marks alone, and once the switch of the system's keyboard: whatever else is written is somebody else's.
static void onlyOurs(void) {
    for (NSString *write in writes)
        if (![write hasPrefix:@OWN "osk"] && ![write isEqual:@MARK] && !([write isEqual:@UA "virtualKeyboardOnOff"] && world.switchWrites)) {
            fprintf(stderr, "%s: an unrelated setting was written: %s\n", world.name.UTF8String, write.UTF8String);
            exit(1);
        }
}

static void fresh(NSString *name) {
    endSession();
    world = (typeof(world)){.name = name};
    prefs = [NSMutableDictionary new], writes = [NSMutableArray new], devices = [NSMutableDictionary new], sources = [NSMutableDictionary new];
    later = [NSMutableArray new], iterator = [NSMutableArray new], openWakeByEntry = [NSMutableDictionary new];
    addSource(@PINYIN), addSource(@PINYIN ".ITABC");
    printf("  %s\n", name.UTF8String);
}

#pragma mark The tests

static void tip(unsigned cookie, bool down, unsigned ms) {
    HostHidValue value = {cookie, kHIDPage_Digitizer, kHIDUsage_Dig_TipSwitch, down};
    world.nowNs = (uint64_t)ms * NSEC_PER_MSEC;
    assert(world.tip);
    world.tip(NULL, kIOReturnSuccess, gScreen, (IOHIDValueRef)&value);
}

static void setDisplayPower(bool on) {
    world.displayOff = !on;
    displayInterestCallback(NULL, kDisplay, kIOMessageServicePropertyChange, NULL);
    pump(0.01);
}

static void hidInput(io_service_t entry, uint32_t page, uint32_t usage, CFIndex val, unsigned ms) {
    HostHidDevice *dev = openWakeByEntry[@(entry)];
    assert(dev && dev.valueCallback);
    HostHidValue value = {1, page, usage, val};
    world.nowNs = (uint64_t)ms * NSEC_PER_MSEC;
    inHidCallback = true;
    dev.valueCallback(dev.valueContext, kIOReturnSuccess, (__bridge void *)dev, (IOHIDValueRef)&value);
    inHidCallback = false;
}

static void mtReport(io_service_t entry, const uint8_t *bytes, CFIndex length, unsigned ms) {
    HostHidDevice *dev = openWakeByEntry[@(entry)];
    assert(dev && dev.reportCallback);
    world.nowNs = (uint64_t)ms * NSEC_PER_MSEC;
    dev.reportCallback(NULL, kIOReturnSuccess, (__bridge void *)dev, kIOHIDReportTypeInput, bytes[0], (uint8_t *)bytes, length);
}

static void rootUserActive(unsigned ms) {
    world.nowNs = (uint64_t)ms * NSEC_PER_MSEC;
    rootDomainCallback(NULL, kRootDomain, PM_REQUEST_USER_ACTIVE, NULL);
}

static void testTouchWake(void) {
    NSDictionary *screen = @{@kIOHIDProductKey: @"Piano Touch Screen (native)", @kIOHIDPrimaryUsagePageKey: @13,
                             @kIOHIDPrimaryUsageKey: @4};
    fresh(@"touch wake at login, including a screen republished during a hold");
    devices[@20] = screen;
    begin(0);
    assert(world.screenOpens == 1 && !world.declarations && touchLockKeyboard());
    tip(15, true, 0);
    assert(world.declarations == 1 && world.releases == 1);
    tip(32, true, 999);
    tip(15, false, 1000);
    tip(32, true, 2000);  // suppressed finger is still down
    assert(world.declarations == 1);
    deviceComes(21, screen);
    deviceGoes(20);
    tip(32, true, 2001);
    assert(world.declarations == 2 && world.releases == 2);
    deviceGoes(21);
    assert(world.screenCloses == 2 && !world.tip);

    fresh(@"touch wake in a locked session, including denied HID and power calls");
    begin(501);
    NSMutableDictionary *other = screen.mutableCopy;
    other[@kIOHIDProductKey] = @"Other screen";
    deviceComes(22, other);
    other = screen.mutableCopy;
    other[@kIOHIDPrimaryUsageKey] = @5;
    deviceComes(23, other);
    assert(!world.screenOpens);
    world.denyScreen = true;
    deviceComes(24, screen);
    assert(world.screenOpens == 1 && !world.tip && touchKeyboard());
    deviceGoes(24);
    world.denyScreen = false;
    deviceComes(25, screen);
    tip(15, true, 0);
    setLocked(true);
    assert(touchLockKeyboard());
    [later removeAllObjects];
    tip(15, true, 1000);
    tip(15, false, 1001);
    sessionActive(false);
    tip(15, true, 1002);
    assert(!world.declarations);
    sessionActive(true);
    [later removeAllObjects];
    world.denyActivity = true;
    tip(15, true, 1003);
    tip(15, false, 1004);
    tip(15, true, 2002);
    assert(world.declarations == 1 && !world.releases && !later.count);
    world.denyActivity = false;
    tip(15, false, 2003);
    tip(15, true, 2003);
    assert(world.declarations == 2 && world.releases == 1 && touchLockKeyboard());
    setLocked(false);
    tip(15, false, 3003);
    tip(15, true, 3003);
    assert(world.declarations == 2 && !later.count);
    deviceGoes(25);
    assert(world.screenCloses == 1 && !world.tip);
}

static void testInputWake(void) {
    NSDictionary *coverKeyboard = @{@kIOHIDProductKey: @"Piano Keyboard Cover", @kIOHIDTransportKey: @"I2C",
                                    @kIOHIDBuiltInKey: @YES, @kIOHIDPrimaryUsagePageKey: @1, @kIOHIDPrimaryUsageKey: @6};
    NSDictionary *coverTouchpad = @{@kIOHIDProductKey: @"Piano Keyboard Touchpad", @kIOHIDTransportKey: @"I2C",
                                    @kIOHIDBuiltInKey: @YES, @kIOHIDPrimaryUsagePageKey: @1, @kIOHIDPrimaryUsageKey: @2};
    NSDictionary *coverMt = @{@kIOHIDProductKey: @"Piano Keyboard Cover Multitouch", @kIOHIDTransportKey: @"I2C",
                              @kIOHIDBuiltInKey: @YES, @kIOHIDPrimaryUsagePageKey: @1, @kIOHIDPrimaryUsageKey: @2};
    NSDictionary *buttons = @{@kIOHIDProductKey: @"Piano Buttons", @kIOHIDTransportKey: @"SPMI",
                              @kIOHIDBuiltInKey: @YES, @kIOHIDPrimaryUsagePageKey: @12, @kIOHIDPrimaryUsageKey: @1};
    NSDictionary *usbMouse = @{@kIOHIDProductKey: @"USB Mouse", @kIOHIDTransportKey: @"USB",
                               @kIOHIDPrimaryUsagePageKey: @1, @kIOHIDPrimaryUsageKey: @2};

    fresh(@"display-off wake from magnetic cover keyboard, trackpad, multitouch and power key (W-369)");
    devices[@30] = coverKeyboard;
    devices[@31] = coverTouchpad;
    devices[@32] = coverMt;
    devices[@33] = buttons;
    devices[@34] = usbMouse;
    begin(501);
    assert(world.openWakeDevices == 0 && world.wakeOpens == 0 && !world.declarations);
    rootUserActive(100);
    assert(!world.declarations);

    setDisplayPower(false);
    assert(gDisplayOff && world.openWakeDevices == 5 && world.wakeOpens == 5);
    hidInput(30, kHIDPage_KeyboardOrKeypad, 0, 1, 200);
    hidInput(30, kHIDPage_KeyboardOrKeypad, kHIDUsage_KeyboardA, 0, 210);
    assert(!world.declarations);
    hidInput(30, kHIDPage_KeyboardOrKeypad, kHIDUsage_KeyboardA, 1, 300);
    assert(world.declarations == 1 && world.releases == 1);
    hidInput(31, kHIDPage_GenericDesktop, kHIDUsage_GD_X, 8, 1299);
    assert(world.declarations == 1);
    hidInput(31, kHIDPage_GenericDesktop, kHIDUsage_GD_X, 8, 1300);
    assert(world.declarations == 2 && world.releases == 2);
    uint8_t mt[21] = {0x02, 0x00, 0, 0, 0, 0, 0, 0x03, 0x31, 0, 0, 0};
    mt[15] = (uint8_t)(7u << 5);
    mtReport(32, mt, sizeof(mt), 2300);
    assert(world.declarations == 2);
    mt[15] = (uint8_t)(3u << 5);
    mtReport(32, mt, sizeof(mt), 2300);
    assert(world.declarations == 3 && world.releases == 3);
    hidInput(33, kHIDPage_Consumer, kHIDUsage_Csmr_Power, 0, 3300);
    assert(world.declarations == 3);
    hidInput(33, kHIDPage_Consumer, kHIDUsage_Csmr_Power, 1, 3300);
    assert(world.declarations == 4 && world.releases == 4);
    rootUserActive(4300);
    assert(world.declarations == 5 && world.releases == 5);

    setDisplayPower(true);
    assert(!gDisplayOff && world.openWakeDevices == 0 && world.wakeCloses == 5);

    setLocked(true);
    assert(world.openWakeDevices == 5);
    hidInput(33, kHIDPage_Consumer, kHIDUsage_Csmr_Power, 1, 5300);
    rootUserActive(5300);
    assert(world.declarations == 5);
    hidInput(34, kHIDPage_Button, 1, 1, 5300);
    assert(world.declarations == 6 && world.releases == 6);

    setDisplayPower(false);
    sessionActive(false);
    assert(world.openWakeDevices == 0);
    rootUserActive(6300);
    assert(world.declarations == 6);
    sessionActive(true);
    assert(world.openWakeDevices == 5);
    deviceGoes(32);
    assert(world.openWakeDevices == 4);
    setDisplayPower(true);
    setLocked(false);
    assert(world.openWakeDevices == 0);

    fresh(@"unentitled fallback skips keyboard IOHIDDeviceOpen without prompting TCC while pointer and root-domain still wake");
    world.denyListenAccess = true;
    world.displayOff = true;
    devices[@40] = coverKeyboard;
    devices[@41] = coverTouchpad;
    devices[@42] = buttons;
    begin(0);
    assert(world.openWakeDevices == 2 && !openWakeByEntry[@40] && openWakeByEntry[@41] && openWakeByEntry[@42]);
    rootUserActive(0);
    assert(world.declarations == 1 && world.releases == 1);
    hidInput(41, kHIDPage_GenericDesktop, kHIDUsage_GD_Y, -4, 1000);
    assert(world.declarations == 2 && world.releases == 2);
}

static NSDictionary *bluetoothKeyboard(void) {
    const uint8_t keys[] = {0x05, 7, 0x19, 0, 0x29, 0x65, 0x81, 0};
    return @{@kIOHIDProductKey: @"Keyboard", @kIOHIDTransportKey: @"Bluetooth Low Energy", @kIOHIDPrimaryUsagePageKey: @1, @kIOHIDPrimaryUsageKey: @6,
             @kIOHIDReportDescriptorKey: [NSData dataWithBytes:keys length:sizeof(keys)]};
}

// So many seconds pass: every timer there is runs, and none starts another.
static void timePasses(void) {
    for (dispatch_block_t next in later.copy) next();
    [later removeAllObjects];
    pump(0.01);
    assert(!later.count);
}

// W-487: a restart with the touch lock on. The page is up before piano-osk and before PianoTouchKeyboard, and whatever comes or waits, no
// keyboard of any kind stands on the PIN; only the field for the system password has one.
static void testUnlockPage(void) {
    for (int order = 0; order < 2; ++order) {
        fresh(order ? @"PIN page before piano-osk and PianoTouchKeyboard" : @"PIN page before PianoTouchKeyboard's device");
        if (order) world.pageState = OSK_PAGE_PAD;
        world.probing = order;  // nor has the cover reported
        begin(0);
        if (!order) setPage(OSK_PAGE_PAD);
        assert(!anyKeyboard());
        timePasses();
        assert(!anyKeyboard());
        touchDeviceComes(0);
        timePasses(), timePasses();
        assert(!anyKeyboard() && touchMode() == OSK_MANUAL && !world.switchWrites);
        setDisplayPower(false), setDisplayPower(true), lookAgain("wake");
        touchDeviceGoes(0), touchDeviceComes(0);
        assert(!anyKeyboard());

        // The system password is chosen, and the PIN again.
        setPage(OSK_PAGE_PASSWORD);
        assert(touchLockKeyboard() && anyKeyboard());
        setPage(OSK_PAGE_PAD);
        assert(!anyKeyboard());
        setPage(OSK_PAGE_PASSWORD);

        // The cover, or an external keyboard, types the password.
        setCover(true);
        assert(!anyKeyboard() && touchMode() == OSK_HARDWARE);
        setCover(false);
        assert(touchLockKeyboard());
        deviceComes(200, bluetoothKeyboard());
        assert(!anyKeyboard() && touchMode() == OSK_FINGER);  // beside an external one ours waits for a finger
        deviceGoes(200);
        assert(touchLockKeyboard());

        // piano-osk starts again beside the password and beside the PIN: the page's word is still there.
        begin(0);
        if (order) timePasses();
        assert(touchLockKeyboard());
        setPage(OSK_PAGE_PAD);
        begin(0);
        timePasses();
        assert(!anyKeyboard());

        // The page is gone and Apple's login window stands there.
        setPage(OSK_PAGE_NONE);
        assert(touchLockKeyboard());
        onlyOurs();
    }

    fresh(@"another user's session does not look at the page");
    world.pageState = OSK_PAGE_PAD;
    begin(501);
    setLocked(true);
    assert(touchLockKeyboard() && !hostPageHandler);
}

static void testAccessories(void) {
    fresh(@"pen and virtual keyboard, cover and external keyboard");
    const uint8_t button[] = {0x05, 7, 0x19, 0x70, 0x29, 0x70, 0x81, 0};
    NSMutableDictionary *pen = bluetoothKeyboard().mutableCopy;
    pen[@kIOHIDReportDescriptorKey] = [NSData dataWithBytes:button length:sizeof(button)];
    devices[@200] = pen;
    begin(501);
    assert(!gExternalCount && touchKeyboard() && !later.count);
    NSMutableDictionary *software = bluetoothKeyboard().mutableCopy;
    software[@kIOHIDTransportKey] = @"Virtual";
    deviceComes(201, software);
    NSMutableDictionary *accessory = bluetoothKeyboard().mutableCopy;
    [accessory removeObjectForKey:@kIOHIDReportDescriptorKey];
    deviceComes(203, accessory);
    NSDictionary *usbDebugKeyboard = @{@kIOHIDProductKey: @"Piano USB Keyboard",
                                       @kIOHIDTransportKey: @"USB",
                                       @kIOHIDPrimaryUsagePageKey: @1,
                                       @kIOHIDPrimaryUsageKey: @6,
                                       @kIOHIDProductIDKey: @20565,
                                       @kIOHIDReportDescriptorKey: bluetoothKeyboard()[@kIOHIDReportDescriptorKey]};
    deviceComes(204, usbDebugKeyboard);
    touchDeviceComes(501), touchDeviceComes(502);  // ours and another user's: neither is a keyboard beside ours
    setCover(false);  // service present, cover detached
    assert(!gExternalCount && touchKeyboard() && !later.count);
    setCover(true);
    assert(touchMode() == OSK_HARDWARE);
    deviceComes(202, bluetoothKeyboard());
    setCover(false);
    assert(gExternalCount == 1 && touchMode() == OSK_HARDWARE);
    // Locked with only an external keyboard, which may be in the next room: a finger is to raise ours.
    setLocked(true);
    assert(touchMode() == OSK_FINGER);
    setCover(true);
    assert(touchMode() == OSK_HARDWARE);
    setCover(false);
    setLocked(false);
    assert(touchMode() == OSK_HARDWARE);
    deviceGoes(202);
    assert(!gExternalCount && touchKeyboard() && !later.count);
    setLocked(true);
    assert(touchLockKeyboard());
    onlyOurs();
}

// A device of this maker, model and bus. Its first collection is its primary one.
static NSDictionary *hidDevice(unsigned vendor, unsigned product, NSString *transport, bool letters, NSArray<NSArray<NSNumber *> *> *collections) {
    NSMutableDictionary *what = [NSMutableDictionary new];
    NSMutableArray *pairs = [NSMutableArray new];
    for (NSArray<NSNumber *> *c in collections) [pairs addObject:@{@kIOHIDDeviceUsagePageKey: c[0], @kIOHIDDeviceUsageKey: c[1]}];
    what[@kIOHIDDeviceUsagePairsKey] = pairs;
    what[@kIOHIDPrimaryUsagePageKey] = collections[0][0], what[@kIOHIDPrimaryUsageKey] = collections[0][1];
    what[@kIOHIDProductKey] = @"Device", what[@kIOHIDTransportKey] = transport;
    what[@kIOHIDVendorIDKey] = @(vendor), what[@kIOHIDProductIDKey] = @(product);
    if (letters) what[@kIOHIDReportDescriptorKey] = bluetoothKeyboard()[@kIOHIDReportDescriptorKey];
    return what;
}
static void key(io_service_t entry, uint32_t usage) {
    hidInput(entry, kHIDPage_KeyboardOrKeypad, usage, 1, 0), hidInput(entry, kHIDPage_KeyboardOrKeypad, usage, 0, 0);
    pump(0.01);
}

// W-666: a mouse that describes a whole keyboard is none until it types, and what has typed is one for good.
static void testPointers(void) {
    NSArray *const mouseToo = @[@[@1, @6], @[@1, @2], @[@1, @1]];  // as the mouse of upstream's issue 1364 has them
    NSArray *const keys = @[@[@1, @6]], *const mouse = @[@[@1, @2], @[@1, @1], @[@12, @1]];
    NSDictionary *const plainMouse = hidDevice(0x25a7, 0xfaa3, @"Bluetooth", true, mouseToo);

    fresh(@"a mouse with a keyboard part that never types");
    begin(501);
    deviceComes(300, plainMouse);
    assert(touchKeyboard() && world.modePosts == 1 && world.openWakeDevices == 1);
    // Its buttons: back (Alt Left), copy (Control C, in one report), a digit, Return.
    hidInput(300, 7, kHIDUsage_KeyboardLeftAlt, 1, 0), key(300, kHIDUsage_KeyboardLeftArrow), hidInput(300, 7, kHIDUsage_KeyboardLeftAlt, 0, 0);
    hidInput(300, 7, kHIDUsage_KeyboardC, 1, 0), hidInput(300, 7, kHIDUsage_KeyboardLeftControl, 1, 0);
    hidInput(300, 7, kHIDUsage_KeyboardC, 0, 0), hidInput(300, 7, kHIDUsage_KeyboardLeftControl, 0, 0);
    key(300, kHIDUsage_Keyboard1), key(300, kHIDUsage_KeyboardReturnOrEnter);
    assert(touchKeyboard());
    setLocked(true);
    assert(touchLockKeyboard());
    setLocked(false);
    setDisplayPower(false), setDisplayPower(true), lookAgain("wake");
    assert(touchKeyboard() && world.openWakeDevices == 1);
    sessionActive(false);
    assert(!world.openWakeDevices);
    sessionActive(true);
    assert(touchKeyboard() && world.openWakeDevices == 1);
    setCover(true);
    assert(touchMode() == OSK_HARDWARE);
    setCover(false);
    // A real keyboard beside it, and another mouse: both as before.
    deviceComes(301, hidDevice(0x05ac, 0x029c, @"Bluetooth", true, keys));
    assert(touchMode() == OSK_HARDWARE && world.openWakeDevices == 1);
    deviceComes(302, hidDevice(0x046d, 0xb034, @"Bluetooth", false, mouse));
    assert(touchMode() == OSK_HARDWARE && world.openWakeDevices == 1);
    deviceGoes(301);
    assert(touchKeyboard());
    deviceGoes(300), deviceComes(300, plainMouse);
    begin(501);
    assert(touchKeyboard() && !world.declarations);
    for (NSString *write in writes) assert(![write containsString:@"oskTyped"]);
    onlyOurs();

    for (int usb = 0; usb < 2; ++usb) {
        fresh(usb ? @"a USB keyboard with a trackpad" : @"a Bluetooth keyboard with a trackpad");
        NSDictionary *const combo = hidDevice(0x17ef, 0x60ee, usb ? @"USB" : @"Bluetooth Low Energy", true, usb ? @[@[@1, @6], @[@13, @5]] : mouseToo);
        devices[@300] = combo;
        begin(501);
        assert(touchKeyboard() && world.openWakeDevices == 1);
        key(300, kHIDUsage_KeyboardA);
        assert(touchMode() == OSK_HARDWARE && !world.openWakeDevices);  // from now on nobody listens
        setDisplayPower(false), setDisplayPower(true), lookAgain("wake");
        assert(touchMode() == OSK_HARDWARE && !world.openWakeDevices);
        setLocked(true);
        assert(touchMode() == OSK_FINGER);
        setLocked(false);
        // Away and back, after a restart too, and its twin: known from the first moment.
        deviceGoes(300);
        assert(touchKeyboard());
        deviceComes(303, combo);
        assert(touchMode() == OSK_HARDWARE && !world.openWakeDevices);
        begin(501);
        assert(touchMode() == OSK_HARDWARE && !world.openWakeDevices);
        // Another model is not, nor the same one on another bus.
        deviceGoes(303);
        deviceComes(304, plainMouse);
        deviceComes(305, hidDevice(0x17ef, 0x60ee, @"Other", true, mouseToo));
        assert(touchKeyboard() && world.openWakeDevices == 2);
        onlyOurs();
    }

    for (int first = 0; first < 2; ++first) {
        fresh(first ? @"a receiver, its mouse first" : @"a receiver, its keyboard first");
        NSDictionary *const receiverKeys = hidDevice(0x046d, 0xc52b, @"USB", true, keys), *const receiverMouse = hidDevice(0x046d, 0xc52b, @"USB", false, mouse);
        begin(501);
        if (first) deviceComes(310, receiverMouse);
        deviceComes(311, receiverKeys);
        if (!first) deviceComes(310, receiverMouse);
        assert(touchKeyboard() && world.openWakeDevices == 1);
        // A second one of the same model: what one has typed counts for both.
        deviceComes(312, receiverKeys), deviceComes(313, receiverMouse);
        assert(touchKeyboard() && world.openWakeDevices == 2);
        key(311, kHIDUsage_KeyboardZ);
        assert(touchMode() == OSK_HARDWARE && !world.openWakeDevices);
        deviceGoes(311), deviceGoes(310);
        assert(touchMode() == OSK_HARDWARE);
        deviceGoes(312), deviceGoes(313);
        assert(touchKeyboard());
    }

    fresh(@"login window: the mouse leaves the keyboard there, the first letter of a real one makes ours wait for a finger");
    devices[@300] = plainMouse;
    devices[@301] = hidDevice(0x17ef, 0x60ee, @"Bluetooth", true, mouseToo);
    begin(0);
    assert(touchLockKeyboard());
    key(301, kHIDUsage_KeyboardP);
    assert(touchMode() == OSK_FINGER && world.openWakeDevices == 2);  // still open: a key lights the display there
    begin(0);
    assert(touchMode() == OSK_FINGER);
    deviceGoes(301);
    assert(touchLockKeyboard());
    onlyOurs();

    fresh(@"a keyboard that tells no maker counts while it is there, and is not kept");
    begin(501);
    deviceComes(300, hidDevice(0, 0, @"Bluetooth", true, mouseToo));
    key(300, kHIDUsage_KeyboardA);
    assert(touchMode() == OSK_HARDWARE);
    deviceGoes(300), deviceComes(300, hidDevice(0, 0, @"Bluetooth", true, mouseToo));
    assert(touchKeyboard());

    fresh(@"without the right to listen nothing is opened, and the keyboard still comes");
    world.denyListenAccess = true;
    devices[@300] = plainMouse;
    begin(501);
    assert(touchKeyboard() && !world.wakeOpens);
}

static void testDesktop(void) {
    fresh(@"desktop and its lock screen");
    begin(501);
    assert(touchKeyboard() && world.modePosts == 1);
    setCover(false), lookAgain("wake");
    assert(world.modePosts == 1);  // nothing new, nothing said
    setCover(true);
    assert(touchMode() == OSK_HARDWARE);
    setCover(false);
    deviceComes(201, @{@kIOHIDReportDescriptorKey: bluetoothKeyboard()[@kIOHIDReportDescriptorKey],
                       @kIOHIDTransportKey: @"Bluetooth Low Energy", @kIOHIDPrimaryUsagePageKey: @13, @kIOHIDPrimaryUsageKey: @2,
                       @kIOHIDDeviceUsagePairsKey: @[@{@kIOHIDDeviceUsagePageKey: @1, @kIOHIDDeviceUsageKey: @6}]});
    deviceComes(202, @{@kIOHIDReportDescriptorKey: bluetoothKeyboard()[@kIOHIDReportDescriptorKey],
                       @kIOHIDTransportKey: @"USB", @kIOHIDBuiltInKey: @YES, @kIOHIDPrimaryUsagePageKey: @1, @kIOHIDPrimaryUsageKey: @6});
    assert(touchKeyboard() && gExternalCount == 0);

    // Locked, with PianoTouchKeyboard there or not: ours is asked for and nothing else, however long it takes.
    setLocked(true);
    assert(touchLockKeyboard() && !later.count);
    setCover(true);
    assert(touchMode() == OSK_HARDWARE);
    setCover(false);
    assert(touchLockKeyboard());
    setLocked(false);
    assert(touchKeyboard());

    // Switch Control draws a keyboard of its own.
    world.switchControl = true;
    lookAgain("wake");
    assert(touchMode() == OSK_MANUAL);
    setLocked(true);
    assert(touchMode() == OSK_MANUAL && !world.switchWrites);
    onlyOurs();
}

// Piano Monitor's switch (W-657): at once, kept over a restart, for the desktop alone.
static void testByHand(void) {
    void (^const choose)(bool) = ^(bool byHand) {
        prefs[@"com.unixnu.piano-osk|byHand"] = @(byHand);
        hostByHandHandler(13);
    };
    fresh(@"by the icon alone, as the user chose");
    begin(501);
    assert(touchKeyboard());
    choose(true);
    assert(touchMode() == OSK_MANUAL && world.modePosts == 2);
    for (int start = 0; start < 2; ++start) {
        setCover(true);
        assert(touchMode() == OSK_HARDWARE);
        setCover(false);
        assert(touchMode() == OSK_MANUAL);
        setDisplayPower(false), setDisplayPower(true), lookAgain("wake");
        assert(touchMode() == OSK_MANUAL);
        setLocked(true);
        assert(touchLockKeyboard());
        setLocked(false);
        assert(touchMode() == OSK_MANUAL);
        begin(501);
        assert(touchMode() == OSK_MANUAL);
    }
    choose(false);
    assert(touchKeyboard());
    onlyOurs();

    fresh(@"the login window does not ask for it");
    prefs[@"com.unixnu.piano-osk|byHand"] = @YES;
    begin(0);
    assert(touchLockKeyboard() && !hostByHandHandler);
}

// The input sources are the user's: Pinyin is neither added to an account without it nor taken from one that has it.
static void testInputSources(void) {
    for (int has = 0; has <= 1; ++has) {
        fresh(has ? @"an account with Pinyin" : @"a new account, without Pinyin");
        NSString *const pinyin[] = {@PINYIN, @PINYIN ".ITABC"};
        for (int i = 0; i < 2; ++i) sources[pinyin[i]][(__bridge id)kTISPropertyInputSourceIsEnabled] = @(has);
        begin(501);
        setCover(true), setCover(false);
        assert(touchKeyboard());
        for (int i = 0; i < 2; ++i) assert([sources[pinyin[i]][(__bridge id)kTISPropertyInputSourceIsEnabled] boolValue] == has);
        onlyOurs();
    }
}

static void testLoginWindow(void) {
    fresh(@"Apple's own login window");
    begin(0);
    assert(touchLockKeyboard() && !later.count);  // asked for before it is there: it reads that when it starts
    touchDeviceComes(0), touchDeviceGoes(0), touchDeviceComes(0);
    assert(touchLockKeyboard() && !later.count);
    setCover(true);
    assert(touchMode() == OSK_HARDWARE);
    onlyOurs();

    for (int answer = 0; answer < 3; ++answer) {
        fresh(@"waiting for the first cover report");
        world.probing = true;
        begin(0);
        assert(!gCoverKnown && touchMode() == OSK_MANUAL && later.count == 1);
        if (answer < 2) {
            setCover(answer);
            assert(gCoverKnown && touchMode() == (answer ? OSK_HARDWARE : OSK_ALWAYS));
        }
        timePasses();
        assert(gCoverKnown && touchMode() == (answer == 1 ? OSK_HARDWARE : OSK_ALWAYS));
        setCover(true);
        assert(touchMode() == OSK_HARDWARE);
    }
}

// Waking and the session's turn look at everything again; a session behind another one's does nothing.
static void testLookAgain(void) {
    fresh(@"awake, before the word of the lock");
    begin(501);
    setCover(true);
    world.cover = false;
    world.locked = true;
    lookAgain("wake");
    assert(touchLockKeyboard());
    // The lock's end is its own notice's.
    world.locked = false;
    lookAgain("wake");
    assert(touchLockKeyboard());
    setLocked(false);
    assert(touchKeyboard());

    fresh(@"another user's turn");
    begin(501);
    sessionActive(false);
    const int posts = world.modePosts;
    setCover(true), setCover(false), setLocked(true);
    assert(world.modePosts == posts && touchKeyboard());
    sessionActive(true);
    assert(touchLockKeyboard());
    setLocked(false);
    assert(touchKeyboard());
    onlyOurs();
}

// What earlier versions left: their marks go at each start, the system keyboard goes off once, and then its switch is the user's.
static void testLeftovers(void) {
    static NSString *const old[] = {@"oskSessionProvisioned", @"oskLoginWindowProvisioned", @"oskLoginWindowUnavailable", @"oskPinyinProvisioned",
                                    @"oskAutoToggle", @"oskFloatingButton", @"oskLegacyRestart"};
    for (int run = 0; run < 4; ++run) {
        const uid_t uid = run & 1 ? 501 : 0;
        const bool dwell = !(run & 2);
        fresh([NSString stringWithFormat:@"the system keyboard left on, %s, clicking by resting %s", uid ? "desktop" : "login window", dwell ? "on" : "off"]);
        for (size_t i = 0; i < sizeof(old) / sizeof(*old); ++i) prefs[[@OWN stringByAppendingString:old[i]]] = @YES;
        prefs[@UA "dwellEnabled"] = @(dwell);
        prefs[@UA "virtualKeyboardOnOff"] = @YES;
        // Refused, and then an answer that did not come from the preferences' server: no mark, and no second try before the next start.
        world.refuses = 1;
        begin(uid);
        assert(world.switchWrites == 1 && systemKeyboard() && !prefs[@MARK] && !later.count);
        world.badSyncs = 2;
        begin(uid);
        assert(world.switchWrites == 2 && !prefs[@MARK]);
        begin(uid);
        assert(!systemKeyboard() && [prefs[@MARK] boolValue] && [prefs[@UA "dwellEnabled"] boolValue] == dwell);
        for (size_t i = 0; i < sizeof(old) / sizeof(*old); ++i) assert(!prefs[[@OWN stringByAppendingString:old[i]]]);
        assert(touchMode() == (uid ? OSK_AUTO : OSK_ALWAYS));
        onlyOurs();
        // The user turns it on. Neither a start nor anything that happens looks at it again.
        prefs[@UA "virtualKeyboardOnOff"] = @YES;
        world.switchReads = world.switchWrites = 0;
        [writes removeAllObjects];
        begin(uid);
        setLocked(true), setCover(true), setCover(false), lookAgain("wake"), setLocked(false);
        setDisplayPower(false), setDisplayPower(true);
        assert(systemKeyboard() && !world.switchReads && !world.switchWrites && !writes.count);
    }

    fresh(@"an account that never had it: the mark alone");
    begin(501);
    assert(!world.switchWrites && [prefs[@MARK] boolValue]);

    fresh(@"Switch Control, whose process draws both, keeps it");
    world.switchControl = true;
    prefs[@UA "virtualKeyboardOnOff"] = @YES;
    begin(501);
    assert(systemKeyboard() && !world.switchWrites && !prefs[@MARK]);
}

static void testDarkAndGraceLock(void) {
    fresh(@"no keyboard behind a dark panel, nor in the display-dim grace period");
    begin(501);
    // The screen sleeps within the ask-for-password grace window: the keybag stays unlocked.
    world.unsealed = true;
    setDisplayPower(false);
    setLocked(true);
    assert(touchMode() == OSK_MANUAL);
    setDisplayPower(true);
    assert(touchMode() == OSK_MANUAL);
    setLocked(false);
    assert(touchKeyboard());
    // Past it the keybag locks in the dark: up when lit, and gone as soon as it unlocks.
    setDisplayPower(false);
    setLocked(true);
    world.unsealed = false;
    keybagCallback(NULL, NULL, KEYBAG_LOCK_STATUS, NULL, NULL);
    assert(touchMode() == OSK_MANUAL);
    setDisplayPower(true);
    assert(touchLockKeyboard());
    world.unsealed = true;
    keybagCallback(NULL, NULL, KEYBAG_LOCK_STATUS, NULL, NULL);
    assert(touchMode() == OSK_MANUAL);
    setLocked(false);
    assert(touchKeyboard() && !later.count);
}

int main(void) {
    @autoreleasepool {
        loadQuestions();
        assert(gSwitchControlEnabled && gDeviceLockState);
        testUnlockPage();
        testAccessories();
        testPointers();
        testDesktop();
        testByHand();
        testInputSources();
        testLoginWindow();
        testLookAgain();
        testLeftovers();
        testTouchWake();
        testInputWake();
        testDarkAndGraceLock();
        puts("osk daemon PASS");
    }
}
