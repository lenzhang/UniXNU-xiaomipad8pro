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
#define AC "com.apple.AssistiveControl|"
#define LW "com.apple.loginwindow|"
#define PINYIN "com.apple.inputmethod.SCIM"
#undef assert
#define assert(e) ((e) ? (void)0 : (fprintf(stderr, "osk_daemon_host.m:%d: %s\n", __LINE__, #e), exit(1)))

static struct {
    __unsafe_unretained NSString *name;
    uid_t uid;
    bool locked, switchControl, cover, probing, touchThere, touchShows, running;
    int panelCalls, refuses, badSyncs;  // so many writes of the switch do nothing, so many synchronizations fail
    bool lost, slow;  // a write the server never got; the last timer is one of the later ones
    bool denyScreen, denyActivity, denyWakeHid, denyListenAccess;
    bool displayOff, noDisplayService, cgDisplayAsleep, unsealed;
    int screenOpens, screenCloses, wakeOpens, wakeCloses, openWakeDevices, declarations, releases;
    uint64_t nowNs;
    IOHIDValueCallback tip;
    uint64_t modeState, seenState;
} world;
static NSMutableDictionary<NSString *, id> *prefs;
static NSMutableArray<NSString *> *writes;
static NSMutableDictionary<NSNumber *, NSDictionary *> *devices;  // the HID devices in the registry
static NSMutableDictionary<NSString *, NSMutableDictionary *> *sources;
static NSMutableArray<dispatch_block_t> *later;
static NSMutableArray<NSNumber *> *iterator;
static notify_handler_t hostSeenHandler;
static void (^hostScreenshotHandler)(void);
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
// While it fails the process reads what it wrote itself; the server never got that.
static Boolean synchronize(CFStringRef domain) {
    if (![(__bridge NSString *)domain isEqual:@"com.apple.universalaccess"]) return true;
    if (world.badSyncs) {
        --world.badSyncs;
        world.lost = true;
        return false;
    }
    if (world.lost) {
        prefs[@UA "virtualKeyboardOnOff"] = @NO;
        world.running = false;
    }
    world.lost = false;
    return true;
}

static Boolean uaIsEnabled(void) { return [prefs[@UA "virtualKeyboardOnOff"] boolValue]; }
static Boolean uaIsRunning(void) { return world.running; }
static Boolean uaSwitchControl(void) { return world.switchControl; }
static int mkbDeviceLockState(CFDictionaryRef options) {
    (void)options;
    return world.unsealed ? 0 : 1;
}
// What Apple's function does with its arguments (W-243; the sister port's 486cc9b0).
static void uaSetEnabled(Boolean enabled, Boolean dwell, Boolean assistiveControl, Boolean dwellToo) {
    assert(assistiveControl && dwellToo);
    ++world.panelCalls;
    if (world.refuses) {
        --world.refuses;
        return;
    }
    setValue(CFSTR("virtualKeyboardOnOff"), enabled ? kCFBooleanTrue : kCFBooleanFalse, CFSTR("com.apple.universalaccess"));
    world.running = enabled != false;
    const bool change = [prefs[@UA "dwellEnabled"] boolValue] != dwell;
    if (change) setValue(CFSTR("dwellEnabled"), dwell ? kCFBooleanTrue : kCFBooleanFalse, CFSTR("com.apple.universalaccess"));
}
static void *openLibrary(const char *path, int mode) { (void)path, (void)mode; return &world; }
static void *symbol(void *library, const char *name) {
    assert(library == &world);
    if (!strcmp(name, "UAVirtualKeyboardIsEnabled")) return (void *)uaIsEnabled;
    if (!strcmp(name, "_UniversalAccessAssistiveControlIsRunning")) return (void *)uaIsRunning;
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

#pragma mark Darwin notifications and ScreenshotKeys

static void touchKeyboardSeen(void);

static uint32_t hostNotifyCheck(const char *name, int *token) { (void)name; *token = 11; return 0; }
static uint32_t hostNotifyDispatch(const char *name, int *token, dispatch_queue_t queue, notify_handler_t handler) {
    (void)name, (void)queue;
    *token = 12;
    hostSeenHandler = [handler copy];
    return 0;
}
static uint32_t hostNotifyGetState(int token, uint64_t *state) {
    *state = (token == 11) ? world.modeState : world.seenState;
    return 0;
}
static uint32_t hostNotifySetState(int token, uint64_t state) {
    assert(token == 11);
    world.modeState = state;
    return 0;
}
static uint32_t hostNotifyPost(const char *name) {
    (void)name;
    // When PianoTouchKeyboard is present and shows its window above loginwindow, it answers OSK_ALWAYS with OSK_SEEN_FORMAT.
    if (world.touchShows && devices[@(1000 + world.uid)] && (world.modeState & OSK_MODE_BITS) == OSK_ALWAYS) {
        world.seenState = world.modeState;
        if (hostSeenHandler) dispatch_async(dispatch_get_main_queue(), ^{ hostSeenHandler(12); });
    }
    return 0;
}
static void hostWatchScreenshotKeys(void (^block)(void)) { hostScreenshotHandler = [block copy]; }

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
    assert(dev && !context);
    if (dev.isScreen) world.tip = callback;
    else dev.valueCallback = callback;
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
    world.slow = when > dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC);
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
#define watchScreenshotKeys hostWatchScreenshotKeys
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
static void touchKeyboardSeen(void) {
    world.seenState = world.modeState;
    if (hostSeenHandler) hostSeenHandler(12);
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
static bool systemKeyboard(void) { return uaIsEnabled() && world.running; }
static enum OskMode touchMode(void) { return (enum OskMode)(world.modeState & OSK_MODE_BITS); }
static bool touchKeyboard(void) { return gTouchDevice != 0 && touchMode() == OSK_AUTO; }
static bool touchLockKeyboard(void) { return gTouchDevice != 0 && touchMode() == OSK_ALWAYS && world.seenState == world.modeState; }

// The user closes the system's keyboard, or universalaccessd clears its switch and tells nobody.
static void closeSystemKeyboard(bool tells) {
    prefs[@UA "virtualKeyboardOnOff"] = @NO;
    world.running = false;
    if (!tells) return;
    uaChangedCallback(NULL, NULL, NULL, NULL, (__bridge CFDictionaryRef)@{@"pid": @1});
}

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
    world.running = [prefs[@UA "virtualKeyboardOnOff"] boolValue];
    world.modeState = world.seenState = 0;
    gRunning = gLocked = gCoverAttached = gCoverKnown = false;
    gKeybagLocked = true;
    gDisplayOff = gDisplayKnown = gDisplayMarked = false;
    gCoverService = gCoverInterest = 0;
    gDisplayService = gDisplayInterest = 0;
    gRootDomainService = gRootDomainInterest = 0;
    gExternalCount = 0;
    gTouchDevice = 0;
    gMode = gSeen = 0;
    gWaiting = gSystemAsked = false;
    ++gWaitTurn;
    gWake = (OskWake){0};
    gSystem = (OskSystem){OSK_LEAVE, true};
    gTries = 0, gUnconfirmed = gTryDue = false, gActive = true;
    if (world.touchThere) devices[@(1000 + uid)] = touchKeyboardDict(uid);
    hostNotifyCheck("", &gModeToken);
    hostNotifyDispatch("", &gSeenToken, dispatch_get_main_queue(), ^(int token) {
        hostNotifyGetState(token, &gSeen);
        if (gRunning) reconcile("touch-keyboard-seen");
    });
    hostWatchScreenshotKeys(^{ screenshotKeysPressed(); });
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
    if (atLoginWindow()) settle(15);
    pump(0.02);
}

// The switch of the system's keyboard, our own marks and v1.0.0 loginwindow legacy keys: whatever else is written is somebody else's.
static void onlyOurs(void) {
    for (NSString *write in writes)
        if (![write isEqual:@UA "virtualKeyboardOnOff"] && ![write hasPrefix:@OWN "osk"] &&
            ![write isEqual:@AC "AccessibilityEnabled"] && ![write isEqual:@LW "accessibilitySettings"]) {
            fprintf(stderr, "%s: an unrelated setting was written: %s\n", world.name.UTF8String, write.UTF8String);
            exit(1);
        }
}

static void fresh(NSString *name) {
    endSession();
    world = (typeof(world)){.name = name, .touchThere = true, .touchShows = true};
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
    dev.valueCallback(NULL, kIOReturnSuccess, (__bridge void *)dev, (IOHIDValueRef)&value);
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

// The timers that run: each once, and what they start after that. How many there were; more than LIMIT is a fault.
static int runLater(int limit) {
    int count = 0;
    for (; later.count; ++count) {
        assert(count < limit && later.count == 1);  // never two at a time
        dispatch_block_t next = later.firstObject;
        [later removeAllObjects];
        next();
    }
    return count;
}

static void testTouchWake(void) {
    NSDictionary *screen = @{@kIOHIDProductKey: @"Piano Touch Screen (native)", @kIOHIDPrimaryUsagePageKey: @13,
                             @kIOHIDPrimaryUsageKey: @4};
    fresh(@"touch wake at login, including a screen republished during a hold");
    devices[@20] = screen;
    begin(0);
    assert(world.screenOpens == 1 && !world.declarations && touchLockKeyboard() && !systemKeyboard());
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
    assert(touchLockKeyboard() && !systemKeyboard());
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
    assert(world.declarations == 2 && world.releases == 1 && touchLockKeyboard() && !systemKeyboard());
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
    setCover(false);  // service present, cover detached
    assert(!gExternalCount && touchKeyboard() && !later.count);
    setCover(true);
    assert(touchMode() == OSK_MANUAL && !systemKeyboard());
    deviceComes(202, bluetoothKeyboard());
    setCover(false);
    assert(gExternalCount == 1 && touchMode() == OSK_MANUAL && !systemKeyboard());
    deviceGoes(202);
    assert(!gExternalCount && touchKeyboard() && !later.count);
    setLocked(true);
    assert(touchLockKeyboard() && !systemKeyboard());
    onlyOurs();
}

static void testDesktop(bool dwell) {
    fresh(dwell ? @"desktop, the user clicks by resting the pointer" : @"desktop");
    if (dwell) prefs[@UA "dwellEnabled"] = @YES;
    begin(501);
    assert(touchKeyboard() && !systemKeyboard());

    setCover(true);
    assert(touchMode() == OSK_MANUAL && !systemKeyboard());
    setCover(false);
    assert(touchKeyboard() && !systemKeyboard());

    deviceComes(200, bluetoothKeyboard());
    assert(touchMode() == OSK_MANUAL);
    deviceGoes(200);
    assert(touchKeyboard());
    deviceComes(201, @{@kIOHIDReportDescriptorKey: bluetoothKeyboard()[@kIOHIDReportDescriptorKey],
                       @kIOHIDTransportKey: @"Bluetooth Low Energy", @kIOHIDPrimaryUsagePageKey: @13, @kIOHIDPrimaryUsageKey: @2,
                       @kIOHIDDeviceUsagePairsKey: @[@{@kIOHIDDeviceUsagePageKey: @1, @kIOHIDDeviceUsageKey: @6}]});
    deviceComes(202, @{@kIOHIDReportDescriptorKey: bluetoothKeyboard()[@kIOHIDReportDescriptorKey],
                       @kIOHIDTransportKey: @"USB", @kIOHIDBuiltInKey: @YES, @kIOHIDPrimaryUsagePageKey: @1, @kIOHIDPrimaryUsageKey: @6});
    assert(touchKeyboard() && gExternalCount == 0);
    assert(world.panelCalls == 0);

    // Lock screen: PianoTouchKeyboard shows at top (OSK_ALWAYS), never touching Universal Access!
    setLocked(true);
    assert(touchLockKeyboard() && !systemKeyboard() && world.panelCalls == 0);
    [later removeAllObjects];
    setCover(true);
    assert(touchMode() == OSK_MANUAL && !systemKeyboard());
    setCover(false);
    assert(touchLockKeyboard() && !systemKeyboard() && world.panelCalls == 0);
    [later removeAllObjects];

    // If PianoTouchKeyboard fails to show on the lock screen (5 s timeout), Accessibility Keyboard takes over and preserves dwellEnabled.
    world.touchShows = false;
    setCover(true), setCover(false);
    assert(!systemKeyboard() && later.count == 1);  // waiting 5 s before opening black keyboard
    assert(runLater(1) == 1 && systemKeyboard());
    closeSystemKeyboard(true);
    assert(systemKeyboard());
    // And Power + Volume-Down toggles even when PianoTouchKeyboard is working.
    world.touchShows = true;
    touchKeyboardSeen();
    assert(!systemKeyboard() && touchLockKeyboard());
    hostScreenshotHandler();
    assert(systemKeyboard() && touchMode() == OSK_MANUAL);
    hostScreenshotHandler();
    assert(!systemKeyboard() && touchLockKeyboard());
    [later removeAllObjects];

    setLocked(false);
    assert(!systemKeyboard() && touchKeyboard());
    // Screenshot keys on unlocked desktop do NOT toggle Accessibility Keyboard.
    hostScreenshotHandler();
    assert(!systemKeyboard() && touchKeyboard());

    // The user opens the system's keyboard beside ours: theirs to close.
    prefs[@UA "virtualKeyboardOnOff"] = @YES;
    world.running = true;
    uaChangedCallback(NULL, NULL, NULL, NULL, NULL);
    assert(systemKeyboard());

    // Next login with lingering v1.0.0 virtualKeyboardOnOff=YES: cleaned up immediately at startup!
    endSession();
    prefs[@UA "virtualKeyboardOnOff"] = @YES;
    begin(501);
    assert(touchKeyboard() && !systemKeyboard());
    assert([prefs[@UA "dwellEnabled"] boolValue] == dwell);
    onlyOurs();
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
        assert(!prefs[@OWN "oskPinyinProvisioned"]);
        onlyOurs();
    }
}

static void testLoginWindow(bool cover) {
    fresh(cover ? @"login window, cover on" : @"login window, PianoTouchKeyboard above loginwindow");
    world.cover = cover;
    prefs[@UA "dwellEnabled"] = @YES;
    begin(0);
    assert(!systemKeyboard() && world.panelCalls == 0);
    assert(cover ? touchMode() == OSK_MANUAL : touchLockKeyboard());
    onlyOurs();

    // Fallback when PianoTouchKeyboard is absent at loginwindow: after 5 s wait, system keyboard turns on and settle(15) guards it.
    fresh(cover ? @"login window fallback, cover on" : @"login window fallback without PianoTouchKeyboard");
    world.cover = cover;
    world.touchThere = false;
    prefs[@UA "dwellEnabled"] = @YES;
    begin(0);
    assert(!systemKeyboard());
    if (!cover) {
        // later[0] is the 5 s waitForAnswers timer; later[1] is settle(15).
        assert(later.count == 2);
        dispatch_block_t wait5s = later.firstObject;
        [later removeObjectAtIndex:0];
        wait5s();
    }
    assert(systemKeyboard() == !cover);
    closeSystemKeyboard(true);
    assert(systemKeyboard() == !cover);
    int looks = 0;
    for (; later.count; ++looks) {
        assert(looks < 15 && later.count == 1);
        dispatch_block_t look = later.firstObject;
        [later removeAllObjects];
        closeSystemKeyboard(false);
        look();
        assert(systemKeyboard() == !cover);
    }
    assert(looks == 15);
    setCover(!cover);
    assert(systemKeyboard() == cover);
    assert([prefs[@UA "dwellEnabled"] boolValue]);
    onlyOurs();
}

static void testCoverProbe(void) {
    fresh(@"attached before desktop startup");
    world.cover = true;
    begin(501);
    assert(touchMode() == OSK_MANUAL && !systemKeyboard());
    setCover(false);
    assert(touchKeyboard());

    for (int answer = 0; answer < 3; ++answer) {
        fresh(@"waiting for first cover report");
        world.probing = true;
        begin(0);
        // While probing cover, touch keyboard stays in OSK_MANUAL and zero UA writes occur when already off.
        assert(!gCoverKnown && touchMode() == OSK_MANUAL && !world.panelCalls && later.count == 2);
        dispatch_block_t timeout = later.firstObject;
        [later removeObjectAtIndex:0];
        if (answer < 2) {
            setCover(answer);
            assert(gCoverKnown && !systemKeyboard());
            assert(answer ? touchMode() == OSK_MANUAL : touchLockKeyboard());
        }
        timeout();
        assert(gCoverKnown && !systemKeyboard());
        assert(answer == 1 ? touchMode() == OSK_MANUAL : touchLockKeyboard());
        if (answer == 1) assert(!world.panelCalls);
        setCover(true);
        assert(touchMode() == OSK_MANUAL && !systemKeyboard());
    }
}

static void testFailures(void) {
    fresh(@"the touch keyboard is not there after 5 s");
    world.touchThere = false;
    begin(501);
    assert(!systemKeyboard() && later.count == 1);  // waits 5 s first
    assert(runLater(1) == 1 && systemKeyboard());
    touchDeviceComes(501);
    assert(!systemKeyboard() && touchKeyboard() && !later.count);
    onlyOurs();

    fresh(@"the touch keyboard dies, and PianoHelper starts it again");
    begin(501);
    touchDeviceGoes(501);
    assert(systemKeyboard());
    touchDeviceComes(501);
    assert(!systemKeyboard() && touchKeyboard());
    onlyOurs();

    fresh(@"AssistiveControl setting on without its process, or lingering process without setting");
    world.touchThere = false;
    prefs[@UA "virtualKeyboardOnOff"] = @YES;
    begin(501);
    world.running = false;  // setting is YES, process died
    assert(runLater(1) == 1 && systemKeyboard() && world.running);
    // Now touch keyboard arrives while process lingers with setting NO: stopped cleanly.
    prefs[@UA "virtualKeyboardOnOff"] = @NO;
    world.running = true;
    touchDeviceComes(501);
    assert(!systemKeyboard() && !world.running && touchKeyboard());
    onlyOurs();

    fresh(@"Switch Control");
    world.switchControl = true;
    prefs[@UA "virtualKeyboardOnOff"] = @YES;
    begin(501);
    setCover(true), setCover(false);
    assert(systemKeyboard() && touchMode() == OSK_MANUAL);
}

// COUNT tries one after the other that all fail. EITHER: the timer may be from before the last event.
enum Pace { EITHER, QUICK, SLOW };
static void runTries(int count, enum Pace pace) {
    for (int i = 0; i < count; ++i) {
        assert(later.count == 1 && !systemKeyboard());
        assert(pace == EITHER || world.slow == (pace == SLOW));
        dispatch_block_t next = later.firstObject;
        [later removeAllObjects];
        next();
    }
}

static void expireWait(void) {
    assert(later.count >= 1);
    dispatch_block_t wait5s = later.firstObject;
    [later removeObjectAtIndex:0];
    wait5s();
}

// Universal Access does not take the first writes: the fallback keyboard is there, or gone, with one of the next, and then no timer runs.
static void testRefused(void) {
    fresh(@"lock screen fallback, the switch refused");
    world.touchShows = false;
    begin(501);
    assert(touchKeyboard() && !later.count);
    setLocked(true);
    world.refuses = 1;
    assert(later.count == 1);  // 5 s wait for touch keyboard to show
    expireWait();
    assert(!systemKeyboard() && later.count == 1);  // refused: retry scheduled
    assert(runLater(1) == 1 && systemKeyboard());
    // The same on the way off.
    world.refuses = 2;
    setLocked(false);
    assert(systemKeyboard() && touchKeyboard());
    assert(runLater(2) == 2 && !systemKeyboard());
    // Then the user's to open.
    prefs[@UA "virtualKeyboardOnOff"] = @YES;
    world.running = true;
    uaChangedCallback(NULL, NULL, NULL, NULL, NULL);
    assert(systemKeyboard() && !later.count);
    prefs[@UA "virtualKeyboardOnOff"] = @NO;
    world.running = false;

    // Refused five times and then taken without a word.
    setLocked(true);
    world.refuses = 5;
    expireWait();
    runTries(4, QUICK);
    assert(!world.refuses && !systemKeyboard() && later.count == 1);
    assert(runLater(1) == 1 && systemKeyboard());
    // Off is tried four times and then waits for the next event.
    world.refuses = 1000;
    setLocked(false);
    assert(runLater(4) == 4 && systemKeyboard());
    world.refuses = 0;
    uaChangedCallback(NULL, NULL, NULL, NULL, NULL);
    assert(!systemKeyboard() && !later.count);
    // Refused for long: tried on, less often, one at a time.
    setLocked(true);
    world.refuses = 1000;
    expireWait();
    runTries(4, QUICK), runTries(30, SLOW);
    uaChangedCallback(NULL, NULL, NULL, NULL, NULL);
    runTries(1, SLOW), runTries(3, QUICK), runTries(1, SLOW);
    world.refuses = 0;
    setCover(true);
    assert(runLater(1) == 1 && !systemKeyboard());
    world.refuses = 1000;
    setCover(false);
    expireWait();
    runTries(6, EITHER);
    world.refuses = 0;
    setLocked(false);
    assert(runLater(1) == 1 && !systemKeyboard() && touchKeyboard());
    setLocked(true);
    world.refuses = 1;
    expireWait();
    assert(runLater(1) == 1 && systemKeyboard());
    // Unlocked before the next try: the keyboard is not wanted any more, and the try writes nothing.
    world.refuses = 1;
    closeSystemKeyboard(true);
    assert(!systemKeyboard() && later.count == 1);
    setLocked(false);
    const int before = world.panelCalls;
    assert(runLater(1) == 1 && world.panelCalls == before && !systemKeyboard());
    onlyOurs();

    fresh(@"login window fallback, the switch refused");
    world.touchThere = false;
    begin(0);
    assert(!systemKeyboard() && later.count == 2);  // 5 s wait + settle
    world.refuses = 1;
    dispatch_block_t waitLogin = later.firstObject;
    [later removeObjectAtIndex:0];
    waitLogin();
    assert(!systemKeyboard() && later.count == 2);  // settle + retry
    dispatch_block_t again = later.lastObject;
    [later removeLastObject];
    again();
    assert(systemKeyboard() && later.count == 1);
    assert(runLater(15) == 15);
    world.refuses = 1;
    setCover(true);
    assert(systemKeyboard() && runLater(1) == 1 && !systemKeyboard());
    world.refuses = 1;
    setCover(false);
    assert(!systemKeyboard() && runLater(1) == 1 && systemKeyboard());
    setCover(true);
    world.refuses = 5;
    setCover(false);
    runTries(4, QUICK);
    assert(!systemKeyboard() && runLater(1) == 1 && systemKeyboard());
    onlyOurs();

    fresh(@"lock screen fallback, the preferences' server does not answer");
    begin(501);
    setLocked(true);
    [later removeAllObjects];
    world.badSyncs = 2;
    hostScreenshotHandler();
    assert(!world.badSyncs && later.count == 1);
    assert(runLater(1) == 1 && systemKeyboard() && !world.lost);
    onlyOurs();
}

// Waking and the session's turn look at everything again; a session behind another one's does nothing.
static void testLookAgain(void) {
    fresh(@"awake, before the word of the lock");
    world.touchThere = false;
    begin(501);
    assert(runLater(1) == 1 && systemKeyboard());  // fallback active without touchDevice
    setCover(true);
    assert(!systemKeyboard());
    world.cover = false;
    world.locked = true;
    lookAgain("wake");
    assert(touchMode() == OSK_ALWAYS && systemKeyboard() && !later.count);
    prefs[@UA "virtualKeyboardOnOff"] = @NO;
    world.running = false;
    world.refuses = 1;
    lookAgain("wake");
    assert(!systemKeyboard() && later.count == 1);
    world.cover = true;
    lookAgain("wake");
    assert(runLater(1) == 1 && !systemKeyboard());
    world.cover = false;
    // The lock's end is its own notice's.
    world.locked = false;
    touchDeviceComes(501);
    world.touchShows = false;
    lookAgain("wake");
    assert(touchMode() == OSK_ALWAYS);
    [later removeAllObjects];
    setLocked(false);
    assert(!systemKeyboard() && touchKeyboard() && !later.count);
    onlyOurs();

    fresh(@"another user's turn while the switch is refused");
    begin(501);
    world.refuses = 1000;
    setLocked(true);
    [later removeAllObjects];
    hostScreenshotHandler();
    runTries(5, EITHER);
    sessionActive(false);
    const int calls = world.panelCalls;
    const uint64_t modeBefore = world.modeState;
    world.refuses = 0;
    assert(runLater(1) == 1);
    setCover(true), setCover(false), setLocked(true), uaChangedCallback(NULL, NULL, NULL, NULL, NULL);
    assert(world.panelCalls == calls && world.modeState == modeBefore && !systemKeyboard() && !later.count);
    sessionActive(true);
    assert(touchLockKeyboard() && !systemKeyboard());
    [later removeAllObjects];
    setLocked(false);
    prefs[@UA "virtualKeyboardOnOff"] = @YES;
    world.running = true;
    sessionActive(false), sessionActive(true);
    assert(systemKeyboard() && touchKeyboard());
    onlyOurs();
}

static void testTwoUsers(void) {
    fresh(@"two users");
    world.touchThere = false;
    devices[@1501] = touchKeyboardDict(501);  // another user's PianoTouchKeyboard is in IORegistry, not ours
    begin(502);
    assert(gExternalCount == 0 && gTouchDevice == 0 && !systemKeyboard());
    assert(runLater(1) == 1 && systemKeyboard());  // 502 gets fallback until 502's own touch keyboard starts
    touchDeviceComes(502);
    assert(gTouchDevice == 1502 && touchKeyboard() && !systemKeyboard());
    setCover(true);
    assert(touchMode() == OSK_MANUAL);
    setCover(false);
    deviceGoes(1501);  // loss of the other session's device is irrelevant
    assert(touchKeyboard() && !systemKeyboard());
    onlyOurs();
}

// The earlier watcher's marks and lingering v1.0.0 Accessibility Keyboard flags go; dwellEnabled stays as it is.
static void testOldMarks(void) {
    static NSString *const old[] = {@"oskSessionProvisioned", @"oskLoginWindowProvisioned", @"oskLoginWindowUnavailable", @"oskPinyinProvisioned",
                                    @"oskAutoToggle", @"oskFloatingButton", @"oskLegacyRestart"};
    for (int run = 0; run < 4; ++run) {
        const uid_t uid = run & 1 ? 501 : 0;
        const bool dwell = !(run & 2);
        fresh([NSString stringWithFormat:@"after v1.0.0 and earlier watcher, %s, clicking by resting %s", uid ? "desktop" : "login window", dwell ? "on" : "off"]);
        for (size_t i = 0; i < sizeof(old) / sizeof(*old); ++i) prefs[[@OWN stringByAppendingString:old[i]]] = @YES;
        prefs[@UA "dwellEnabled"] = @(dwell);
        // Simulate lingering v1.0.0 Accessibility Keyboard settings at upgrade!
        prefs[@UA "virtualKeyboardOnOff"] = @YES;
        if (!uid) {
            prefs[@AC "AccessibilityEnabled"] = @YES;
            prefs[@LW "accessibilitySettings"] = @{@"virtualKeyboardOnOff": @YES};
        }
        begin(uid);
        assert([prefs[@UA "dwellEnabled"] boolValue] == dwell && !systemKeyboard());
        if (!uid) {
            assert(!prefs[@AC "AccessibilityEnabled"] && !prefs[@LW "accessibilitySettings"]);
            assert(touchLockKeyboard());
        } else {
            assert(touchKeyboard());
        }
        for (size_t i = 0; i < sizeof(old) / sizeof(*old); ++i) assert(!prefs[[@OWN stringByAppendingString:old[i]]]);
        setCover(true), setCover(false);
        assert([prefs[@UA "dwellEnabled"] boolValue] == dwell);
        onlyOurs();
        // The next start finds nothing to write.
        endSession();
        [writes removeAllObjects];
        begin(uid);
        assert(writes.count == 0);
    }
}

static void testDarkAndGraceLock(void) {
    fresh(@"display-dim grace lock never raises any keyboard, and dark lock never pre-spawns behind a dark panel");
    world.touchThere = false;  // even without PianoTouchKeyboard, fallback AssistiveControl must NOT pre-spawn while dark or in grace dim
    begin(501);
    assert(runLater(1) == 1 && systemKeyboard());  // desktop fallback on
    touchDeviceComes(501);
    assert(touchKeyboard() && !systemKeyboard());
    const int baseCalls = world.panelCalls;

    // 1. Screen dims/sleeps within the 5-minute ask-for-password grace window (keybag stays unlocked).
    world.unsealed = true;
    setDisplayPower(false);
    setLocked(true);
    assert(touchMode() == OSK_MANUAL && !systemKeyboard() && world.panelCalls == baseCalls);
    setDisplayPower(true);
    assert(touchMode() == OSK_MANUAL && !systemKeyboard() && world.panelCalls == baseCalls);
    setLocked(false);
    assert(touchKeyboard() && !systemKeyboard() && world.panelCalls == baseCalls);

    // 2. Sleeping past the grace window locks the keybag in the dark: neither keyboard opens while dark;
    // when lit, PianoTouchKeyboard opens at top (OSK_ALWAYS), and without it AssistiveControl opens only once lit
    // and closes as soon as the keybag unlocks.
    touchDeviceGoes(501);
    assert(systemKeyboard());
    const int beforeDark = world.panelCalls;
    world.unsealed = true;
    setDisplayPower(false);  // turns off fallback behind dark panel!
    assert(!systemKeyboard() && world.panelCalls == beforeDark + 1);
    setLocked(true);
    world.unsealed = false;
    keybagCallback(NULL, NULL, KEYBAG_LOCK_STATUS, NULL, NULL);
    assert(!systemKeyboard() && world.panelCalls == beforeDark + 1);
    setDisplayPower(true);
    assert(!systemKeyboard() && later.count == 1);  // 5 s wait on display-on
    assert(runLater(1) == 1 && systemKeyboard());
    world.unsealed = true;
    keybagCallback(NULL, NULL, KEYBAG_LOCK_STATUS, NULL, NULL);
    assert(!systemKeyboard());
    setLocked(false);
    touchDeviceComes(501);
    assert(touchKeyboard() && !systemKeyboard() && !later.count);
    onlyOurs();
}

int main(void) {
    @autoreleasepool {
        assert(loadUaBackend());
        testAccessories();
        testDesktop(false);
        testDesktop(true);
        testInputSources();
        testLoginWindow(false);
        testLoginWindow(true);
        testCoverProbe();
        testFailures();
        testRefused();
        testLookAgain();
        testTwoUsers();
        testOldMarks();
        testTouchWake();
        testInputWake();
        testDarkAndGraceLock();
        puts("osk daemon PASS");
    }
}
