// SPDX-License-Identifier: BSD-2-Clause-Patent
// piano-osk.m against stand-ins for everything it can change or ask: the preferences, Universal Access, the input sources, the
// applications, the I/O Registry, the login session. The names are replaced before the program is compiled, so nothing here can
// reach this Mac's own. Only the stand-in application's process is real (/bin/sleep): its exit is what the program waits for.
#import <AppKit/AppKit.h>
#import <Carbon/Carbon.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/hid/IOHIDKeys.h>
#include <IOKit/hid/IOHIDLib.h>
#include <IOKit/hid/IOHIDUsageTables.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <os/log.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>

#define TOUCH_KEYBOARD_ID "com.unixnu.inputmethod.touchkeyboard"
#define TOUCH_KEYBOARD_PRODUCT "PianoTouchKeyboard"
#define TOUCH_KEYBOARD_APP "/Library/Input Methods/PianoTouchKeyboard.app"
#define UA "com.apple.universalaccess|"
#define OWN "com.unixnu.piano|"
#define PINYIN "com.apple.inputmethod.SCIM"
#undef assert
#define assert(e) ((e) ? (void)0 : (fprintf(stderr, "osk_daemon_host.m:%d: %s\n", __LINE__, #e), exit(1)))

static struct {
    __unsafe_unretained NSString *name;
    uid_t uid;
    bool locked, switchControl, cover, probing, launches, dies;
    int opened, ending, panelCalls, refuses, badSyncs;  // so many writes of the switch do nothing, so many synchronizations fail
    bool lost, slow;  // a write the server never got; the last timer is one of the later ones
    bool denyScreen, denyActivity;
    int screenOpens, screenCloses, declarations, releases;
    uint64_t nowNs;
    IOHIDValueCallback tip;
} world;
static NSMutableDictionary<NSString *, id> *prefs;
static NSMutableArray<NSString *> *writes;
static NSMutableDictionary<NSNumber *, NSDictionary *> *devices;  // the HID devices in the registry
static NSMutableDictionary<NSString *, NSMutableDictionary *> *sources;
static NSMutableArray<dispatch_block_t> *later;
static NSMutableArray<NSNumber *> *iterator;
static const io_service_t kCover = 1;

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
    if (world.lost) prefs[@UA "virtualKeyboardOnOff"] = @NO;
    world.lost = false;
    return true;
}

static Boolean uaIsEnabled(void) { return [prefs[@UA "virtualKeyboardOnOff"] boolValue]; }
static Boolean uaSwitchControl(void) { return world.switchControl; }
// What Apple's function does with its arguments (W-243; the sister port's 486cc9b0).
static void uaSetEnabled(Boolean enabled, Boolean dwell, Boolean assistiveControl, Boolean dwellToo) {
    assert(assistiveControl && dwellToo);
    ++world.panelCalls;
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
    assert(!strcmp(name, "UASwitchControlIsEnabled"));
    return (void *)uaSwitchControl;
}

#pragma mark Input sources

static CFArrayRef sourceList(CFDictionaryRef filter, Boolean all) {
    assert(all);
    NSDictionary *want = (__bridge NSDictionary *)filter;
    NSString *identifier = want[(__bridge id)kTISPropertyBundleID] ?: want[(__bridge id)kTISPropertyInputSourceID];
    return CFBridgingRetain(sources[identifier] ? @[sources[identifier]] : @[]);
}
static void *sourceProperty(TISInputSourceRef source, CFStringRef key) {
    NSDictionary *s = (__bridge NSDictionary *)(void *)source;
    return (void *)([s[(__bridge id)key] boolValue] ? kCFBooleanTrue : kCFBooleanFalse);
}
static OSStatus setSource(TISInputSourceRef source, CFStringRef key, bool on) {
    NSMutableDictionary *s = (__bridge NSMutableDictionary *)(void *)source;
    s[(__bridge id)key] = @(on);
    [writes addObject:[NSString stringWithFormat:@"input source %@", s[@"id"]]];
    return noErr;
}
static OSStatus enableSourceOnly(TISInputSourceRef s) { return setSource(s, kTISPropertyInputSourceIsEnabled, true); }
OSStatus enableSourceWithOptions(TISInputSourceRef s, uint32_t options);
OSStatus enableSourceWithOptions(TISInputSourceRef s, uint32_t options) {
    assert(options == 2);
    return enableSourceOnly(s);
}
static OSStatus selectSource(TISInputSourceRef s) {
    assert(sourceProperty(s, kTISPropertyInputSourceIsEnabled) == kCFBooleanTrue);
    return setSource(s, kTISPropertyInputSourceIsSelected, true);
}
__unused static OSStatus disableSource(TISInputSourceRef s) { return setSource(s, kTISPropertyInputSourceIsEnabled, false); }
static OSStatus deselectSource(TISInputSourceRef s) { return setSource(s, kTISPropertyInputSourceIsSelected, false); }
static void addSource(NSString *identifier) { sources[identifier] = [@{@"id": identifier} mutableCopy]; }
static OSStatus registerSource(CFURLRef url) {
    assert([((__bridge NSURL *)url).path isEqual:@TOUCH_KEYBOARD_APP]);
    addSource(@TOUCH_KEYBOARD_ID);
    return noErr;
}
static bool selected(void) { return [sources[@TOUCH_KEYBOARD_ID][(__bridge id)kTISPropertyInputSourceIsSelected] boolValue]; }

#pragma mark The registry

static id property(io_registry_entry_t entry, CFStringRef key) {
    if (entry != kCover) return devices[@(entry)][(__bridge id)key];
    return !world.probing && [(__bridge NSString *)key isEqual:@"piano-keyboard-attached"] ? @(world.cover) : nil;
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
    assert(service == kCover);
    *notification = 2;
    return KERN_SUCCESS;
}

#pragma mark Only the native screen's Tip Switches and one-shot user activity

static IOHIDDeviceRef createScreen(CFAllocatorRef allocator, io_service_t service) {
    (void)allocator;
    return (IOHIDDeviceRef)CFBridgingRetain(devices[@(service)]);
}
static IOReturn openScreen(IOHIDDeviceRef screen, IOOptionBits options) {
    assert(screen && !options);
    ++world.screenOpens;
    return world.denyScreen ? kIOReturnNotPermitted : kIOReturnSuccess;
}
static void matchTips(IOHIDDeviceRef screen, CFDictionaryRef matching) {
    NSDictionary *match = (__bridge NSDictionary *)matching;
    assert(screen && [match[@kIOHIDElementUsagePageKey] isEqual:@13] && [match[@kIOHIDElementUsageKey] isEqual:@0x42]);
}
static void registerTip(IOHIDDeviceRef screen, IOHIDValueCallback callback, void *context) {
    assert(screen && !context);
    world.tip = callback;
}
static void checkLoop(IOHIDDeviceRef screen, CFRunLoopRef loop, CFStringRef mode) {
    assert(screen && loop == CFRunLoopGetMain() && CFEqual(mode, kCFRunLoopDefaultMode));
}
static IOReturn closeScreen(IOHIDDeviceRef screen, IOOptionBits options) {
    assert(screen && !options && !world.tip);
    ++world.screenCloses;
    return kIOReturnSuccess;
}
typedef struct { IOHIDElementCookie cookie; bool down; } HostTip;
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

#pragma mark Applications and the session

static void deviceComes(io_service_t entry, NSDictionary *what);
static void deviceGoes(io_service_t entry);

@interface HostApplication : NSObject
@property pid_t processIdentifier;
@property io_service_t device;
@property uid_t user;
@end
static NSMutableArray<HostApplication *> *running;
@implementation HostApplication
+ (NSArray<HostApplication *> *)runningApplicationsWithBundleIdentifier:(NSString *)identifier {
    assert([identifier isEqual:@TOUCH_KEYBOARD_ID]);
    return [running filteredArrayUsingPredicate:[NSPredicate predicateWithFormat:@"user == %u", world.uid]];
}
- (BOOL)terminate {
    if (![running containsObject:self]) return NO;
    [running removeObject:self];
    ++world.ending;
    // The device goes first, the process after it.
    dispatch_async(dispatch_get_main_queue(), ^{
        deviceGoes(self.device);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_MSEC * 30), dispatch_get_main_queue(), ^{
            --world.ending;
            kill(self.processIdentifier, SIGKILL);
        });
    });
    return YES;
}
@end

static pid_t children[64];
static unsigned childCount;
static void endChildren(void) {
    // Not reaped before this: none of these numbers can be another process's.
    for (unsigned i = 0; i < childCount; ++i) kill(children[i], SIGKILL);
    for (unsigned i = 0; i < childCount; ++i) waitpid(children[i], NULL, 0);
}

static HostApplication *launchApplication(uid_t user) {
    static io_service_t next = 1000;
    HostApplication *app = [HostApplication new];
    pid_t pid;
    char *arguments[] = {"sleep", world.dies ? "0" : "60", NULL}, *nothing[] = {NULL};
    // Without our files, so that nobody waits for its end of a pipe.
    posix_spawnattr_t alone;
    assert(posix_spawnattr_init(&alone) == 0 && posix_spawnattr_setflags(&alone, POSIX_SPAWN_CLOEXEC_DEFAULT) == 0);
    assert(posix_spawn(&pid, "/bin/sleep", NULL, &alone, arguments, nothing) == 0);
    posix_spawnattr_destroy(&alone);
    assert(childCount < sizeof(children) / sizeof(*children));
    children[childCount++] = pid;
    app.processIdentifier = pid;
    app.user = user;
    app.device = ++next;
    [running addObject:app];
    if (!world.dies)
        dispatch_async(dispatch_get_main_queue(), ^{
            deviceComes(app.device, @{@kIOHIDProductKey: @TOUCH_KEYBOARD_PRODUCT, @kIOHIDSerialNumberKey: @(user).stringValue, @kIOHIDBuiltInKey: @YES,
                                      @kIOHIDPrimaryUsagePageKey: @1, @kIOHIDPrimaryUsageKey: @6});
        });
    return app;
}

@interface HostWorkspace : NSObject
+ (instancetype)sharedWorkspace;
- (NSNotificationCenter *)notificationCenter;
- (void)openApplicationAtURL:(NSURL *)url configuration:(NSWorkspaceOpenConfiguration *)how
           completionHandler:(void (^)(HostApplication *app, NSError *error))handler;
@end
@implementation HostWorkspace
+ (instancetype)sharedWorkspace { return [self new]; }
- (NSNotificationCenter *)notificationCenter { return [NSNotificationCenter new]; }
- (void)openApplicationAtURL:(NSURL *)url configuration:(NSWorkspaceOpenConfiguration *)how
           completionHandler:(void (^)(HostApplication *app, NSError *error))handler {
    assert([url.path isEqual:@TOUCH_KEYBOARD_APP] && !how.activates);
    assert(!world.ending);  // the system would hand out the one that ends
    ++world.opened;
    if (world.launches) handler(launchApplication(world.uid), nil);
    else handler(nil, [NSError errorWithDomain:NSCocoaErrorDomain code:4 userInfo:nil]);
}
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
#define TISGetInputSourceProperty sourceProperty
#define TISEnableInputSource enableSourceOnly
#define TISEnableInputSourceWithOptions enableSourceWithOptions
#define TISDisableInputSource disableSource
#define TISSelectInputSource selectSource
#define TISDeselectInputSource deselectSource
#define TISRegisterInputSource registerSource
#define IORegistryEntryCreateCFProperty createProperty
#define IORegistryEntrySearchCFProperty searchProperty
#define IORegistryEntryGetRegistryEntryID entryID
#define IOObjectGetClass className
#define IOObjectRelease releaseObject
#define IOIteratorNext nextObject
#define IOServiceAddInterestNotification addInterest
#define IOHIDDeviceCreate createScreen
#define IOHIDDeviceOpen openScreen
#define IOHIDDeviceSetInputValueMatching matchTips
#define IOHIDDeviceRegisterInputValueCallback registerTip
#define IOHIDDeviceScheduleWithRunLoop checkLoop
#define IOHIDDeviceUnscheduleFromRunLoop checkLoop
#define IOHIDDeviceClose closeScreen
#define IOHIDValueGetElement(value) ((const HostTip *)(value))
#define IOHIDElementGetCookie(element) ((element)->cookie)
#define IOHIDValueGetIntegerValue(value) (((const HostTip *)(value))->down)
#define clock_gettime_nsec_np touchClock
#define IOPMAssertionDeclareUserActivity declareActivity
#define IOPMAssertionRelease releaseActivity
#define NSRunningApplication HostApplication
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

#pragma mark What happens

static void deviceComes(io_service_t entry, NSDictionary *what) {
    devices[@(entry)] = what;
    [iterator addObject:@(entry)];
    hidMatchedCallback(NULL, 0);
}
static void deviceGoes(io_service_t entry) {
    [devices removeObjectForKey:@(entry)];
    [iterator addObject:@(entry)];
    hidTerminatedCallback(NULL, 0);
    if (world.ending) assert(gTouchKeyboard == OSK_TOUCH_STOPPING);  // HID removal precedes process exit
}
static void setCover(bool on) {
    world.probing = false;
    world.cover = on;
    coverInterestCallback(NULL, kCover, kIOMessageServicePropertyChange, NULL);
}
static void setLocked(bool on) {
    world.locked = on;
    lockCallback(NULL, NULL, on ? SCREEN_LOCKED : SCREEN_UNLOCKED, NULL, NULL);
}
static void pump(double seconds) {
    const CFAbsoluteTime end = CFAbsoluteTimeGetCurrent() + seconds;
    while (CFAbsoluteTimeGetCurrent() < end) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
}
static bool systemKeyboard(void) { return uaIsEnabled(); }
// The user closes the system's keyboard, or universalaccessd clears its switch and tells nobody.
static void closeSystemKeyboard(bool tells) {
    prefs[@UA "virtualKeyboardOnOff"] = @NO;
    if (!tells) return;
    uaChangedCallback(NULL, NULL, NULL, NULL, (__bridge CFDictionaryRef)@{@"pid": @1});
}
static bool touchKeyboard(void) { return selected() && gTouchKeyboard == OSK_TOUCH_THERE; }

static void endSession(void) {
    for (HostApplication *app in running.copy)
        if (app.user == world.uid) {
            [devices removeObjectForKey:@(app.device)];
            kill(app.processIdentifier, SIGKILL);
            [running removeObject:app];
        }
    [later removeAllObjects];
    pump(0.05);
}

// The program starts in a session of this user, as its main does after it has set up its notifications.
static void begin(uid_t uid) {
    world.uid = uid;
    gRunning = gLocked = gCoverAttached = gCoverKnown = false;
    gCoverService = 0;
    gExternalCount = 0;
    gTouchKeyboard = OSK_TOUCH_ABSENT;
    gTouchDevice = 0;
    gWake = (OskWake){0};
    if (gExit) dispatch_source_cancel(gExit);
    gExit = nil;
    gSystem = (OskSystem){OSK_LEAVE, true};
    gTries = 0, gUnconfirmed = gTryDue = false, gActive = true;
    [iterator addObject:@(kCover)];
    drainCoverIterator(0, false);
    [iterator addObjectsFromArray:devices.allKeys];
    drainHidMatched(0, false);
    readLocked();
    removeOldMarks();
    gRunning = true;
    startPolicy();
    if (atLoginWindow()) settle(15);
    pump(0.1);
}

// The switch of the system's keyboard, our own marks and our own input source: whatever else is written is somebody else's.
static void onlyOurs(void) {
    for (NSString *write in writes)
        if (![write isEqual:@UA "virtualKeyboardOnOff"] && ![write hasPrefix:@OWN "osk"] &&
            ![write isEqual:@"input source " TOUCH_KEYBOARD_ID]) {
            fprintf(stderr, "%s: an unrelated setting was written: %s\n", world.name.UTF8String, write.UTF8String);
            exit(1);
        }
}

static void fresh(NSString *name) {
    if (running) endSession();
    world = (typeof(world)){.name = name, .launches = true};
    prefs = [NSMutableDictionary new], writes = [NSMutableArray new], devices = [NSMutableDictionary new], sources = [NSMutableDictionary new];
    later = [NSMutableArray new], iterator = [NSMutableArray new], running = [NSMutableArray new];
    addSource(@PINYIN), addSource(@PINYIN ".ITABC");
    printf("  %s\n", name.UTF8String);
}

#pragma mark The tests

static void tip(unsigned cookie, bool down, unsigned ms) {
    HostTip value = {cookie, down};
    world.nowNs = ms * NSEC_PER_MSEC;
    assert(world.tip);
    world.tip(NULL, kIOReturnSuccess, gScreen, (IOHIDValueRef)&value);
}

static void testTouchWake(void) {
    NSDictionary *screen = @{@kIOHIDProductKey: @"Piano Touch Screen (native)", @kIOHIDPrimaryUsagePageKey: @13,
                             @kIOHIDPrimaryUsageKey: @4};
    fresh(@"touch wake at login, including a screen republished during a hold");
    devices[@20] = screen;
    begin(0);
    assert(world.screenOpens == 1 && !world.declarations);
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
    tip(15, true, 1000);
    tip(15, false, 1001);
    sessionActive(false);
    tip(15, true, 1002);
    assert(!world.declarations);
    sessionActive(true);
    world.denyActivity = true;
    tip(15, true, 1003);
    tip(15, false, 1004);
    tip(15, true, 2002);
    assert(world.declarations == 1 && !world.releases && !later.count);
    world.denyActivity = false;
    tip(15, false, 2003);
    tip(15, true, 2003);
    assert(world.declarations == 2 && world.releases == 1 && systemKeyboard());
    setLocked(false);
    tip(15, false, 3003);
    tip(15, true, 3003);
    assert(world.declarations == 2 && !later.count);
    deviceGoes(25);
    assert(world.screenCloses == 1 && !world.tip);
}

static NSDictionary *bluetoothKeyboard(void) {
    const uint8_t keys[] = {0x05, 7, 0x19, 0, 0x29, 0x65, 0x81, 0};
    return @{@kIOHIDProductKey: @"Keyboard", @kIOHIDTransportKey: @"Bluetooth Low Energy", @kIOHIDPrimaryUsagePageKey: @1, @kIOHIDPrimaryUsageKey: @6,
             @kIOHIDReportDescriptorKey: [NSData dataWithBytes:keys length:sizeof(keys)]};
}

static void testAccessories(void) {
    fresh(@"pen and virtual keyboard, cover and external keyboard");
    // Same primary usage and transport as a keyboard, but only an F21 button.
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
    setCover(false);  // service present, cover detached
    assert(!gExternalCount && touchKeyboard() && !later.count);
    setCover(true), pump(0.15);
    deviceComes(202, bluetoothKeyboard());
    setCover(false), pump(0.1);
    assert(gExternalCount == 1 && !selected() && running.count == 1 && !systemKeyboard());
    deviceGoes(202), pump(0.1);
    assert(!gExternalCount && touchKeyboard() && world.opened == 1 && !later.count);
    setLocked(true);
    assert(systemKeyboard() && !later.count);
    onlyOurs();
}

static void testDesktop(bool dwell) {
    fresh(dwell ? @"desktop, the user clicks by resting the pointer" : @"desktop");
    if (dwell) prefs[@UA "dwellEnabled"] = @YES;
    begin(501);
    assert(touchKeyboard() && !systemKeyboard() && world.opened == 1);

    setCover(true), pump(0.15);
    assert(!selected() && running.count == 1 && gTouchKeyboard == OSK_TOUCH_THERE && !systemKeyboard());
    setCover(false), pump(0.1);
    assert(touchKeyboard() && !systemKeyboard() && world.opened == 1);

    // Rapid changes leave the menu app running.
    setCover(true), pump(0.01), setCover(false), pump(0.2);
    assert(touchKeyboard() && !systemKeyboard() && world.opened == 1);

    // An external keyboard; a stylus is none, the other keyboards of this tablet neither.
    deviceComes(200, bluetoothKeyboard()), pump(0.15);
    assert(!selected() && running.count == 1);
    deviceGoes(200), pump(0.1);
    assert(touchKeyboard());
    deviceComes(201, @{@kIOHIDReportDescriptorKey: bluetoothKeyboard()[@kIOHIDReportDescriptorKey],
                       @kIOHIDTransportKey: @"Bluetooth Low Energy", @kIOHIDPrimaryUsagePageKey: @13, @kIOHIDPrimaryUsageKey: @2,
                       @kIOHIDDeviceUsagePairsKey: @[@{@kIOHIDDeviceUsagePageKey: @1, @kIOHIDDeviceUsageKey: @6}]});
    deviceComes(202, @{@kIOHIDReportDescriptorKey: bluetoothKeyboard()[@kIOHIDReportDescriptorKey],
                       @kIOHIDTransportKey: @"USB", @kIOHIDBuiltInKey: @YES, @kIOHIDPrimaryUsagePageKey: @1, @kIOHIDPrimaryUsageKey: @6});
    assert(touchKeyboard() && gExternalCount == 0);
    // On the desktop nothing of this has touched Universal Access.
    assert(world.panelCalls == 0);

    // The lock screen, and a cover that comes and goes there, as it can while the tablet sleeps.
    setLocked(true);
    assert(systemKeyboard());
    closeSystemKeyboard(true);
    assert(systemKeyboard());
    setCover(true), pump(0.15);
    assert(!systemKeyboard() && !running.count);
    setCover(false);
    assert(systemKeyboard() && world.opened == 1);
    setLocked(false), pump(0.1);
    assert(!systemKeyboard() && touchKeyboard() && world.opened == 2);

    // The user opens the system's keyboard beside ours: theirs to close.
    prefs[@UA "virtualKeyboardOnOff"] = @YES;
    uaChangedCallback(NULL, NULL, NULL, NULL, NULL);
    assert(systemKeyboard());

    // The next login: one application, no switch.
    endSession();
    prefs[@UA "virtualKeyboardOnOff"] = @NO;
    const int calls = world.panelCalls;
    begin(501);
    assert(touchKeyboard() && world.panelCalls == calls);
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
        setCover(true), pump(0.15), setCover(false), pump(0.1);
        assert(touchKeyboard());
        for (int i = 0; i < 2; ++i) assert([sources[pinyin[i]][(__bridge id)kTISPropertyInputSourceIsEnabled] boolValue] == has);
        assert(!prefs[@OWN "oskPinyinProvisioned"]);
        onlyOurs();
    }
}

static void testLoginWindow(bool cover) {
    fresh(cover ? @"login window, cover on" : @"login window");
    world.cover = cover;
    prefs[@UA "dwellEnabled"] = @YES;
    begin(0);
    assert(systemKeyboard() == !cover && !world.opened && !sources[@TOUCH_KEYBOARD_ID]);
    closeSystemKeyboard(true);
    assert(systemKeyboard() == !cover);
    // Cleared without a word: back with the next look, for 30 s, and then the looks end.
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
    assert(!selected() && running.count == 1 && world.opened == 1 && !systemKeyboard());
    setCover(false);
    assert(touchKeyboard() && world.opened == 1);
    setLocked(true);
    setCover(true), pump(0.01), setLocked(false), pump(0.2);
    assert(!selected() && running.count == 1 && world.opened == 2);

    for (int answer = 0; answer < 3; ++answer) {
        fresh(@"waiting for first cover report");
        world.probing = true;
        begin(0);
        assert(!gCoverKnown && !world.panelCalls && later.count == 2);
        dispatch_block_t timeout = later.firstObject;
        [later removeObjectAtIndex:0];
        if (answer < 2) {
            setCover(answer);
            assert(gCoverKnown && systemKeyboard() == !answer);
        }
        timeout();
        assert(gCoverKnown && systemKeyboard() == (answer != 1) && !world.opened);
        if (answer == 1) assert(!world.panelCalls);
        setCover(true);
        assert(!systemKeyboard());
    }
}

static void testFailures(void) {
    fresh(@"the touch keyboard is not there");
    world.launches = false;
    begin(501);
    assert(systemKeyboard() && gTouchKeyboard == OSK_TOUCH_FAILED);
    world.launches = true;
    setCover(true);
    assert(!systemKeyboard());
    setCover(false), pump(0.1);
    assert(!systemKeyboard() && touchKeyboard());
    onlyOurs();

    fresh(@"the touch keyboard ends before its device");
    world.dies = true;
    begin(501), pump(0.3);
    assert(systemKeyboard());
    onlyOurs();

    fresh(@"the touch keyboard dies, and the system starts it again");
    begin(501);
    deviceGoes(running.firstObject.device);
    kill(running.firstObject.processIdentifier, SIGKILL);
    [running removeAllObjects];
    pump(0.05);
    assert(systemKeyboard() && world.opened == 1);
    launchApplication(501), pump(0.05);
    assert(!systemKeyboard() && touchKeyboard());
    onlyOurs();

    fresh(@"Switch Control");
    world.switchControl = true;
    prefs[@UA "virtualKeyboardOnOff"] = @YES;
    begin(501);
    setCover(true), setCover(false);
    assert(systemKeyboard() && !world.opened);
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

// Universal Access does not take the first writes: the keyboard is there, or gone, with one of the next, and then no timer runs.
static void testRefused(void) {
    fresh(@"lock screen, the switch refused");
    begin(501);
    assert(touchKeyboard() && !later.count);
    world.refuses = 1;
    setLocked(true);
    assert(!systemKeyboard() && later.count == 1);
    assert(runLater(1) == 1 && systemKeyboard());
    // The same on the way off.
    world.refuses = 2;
    setLocked(false), pump(0.1);
    assert(systemKeyboard() && touchKeyboard());
    assert(runLater(2) == 2 && !systemKeyboard());
    // Then the user's to open.
    prefs[@UA "virtualKeyboardOnOff"] = @YES;
    uaChangedCallback(NULL, NULL, NULL, NULL, NULL);
    assert(systemKeyboard() && !later.count);
    prefs[@UA "virtualKeyboardOnOff"] = @NO;

    // Refused five times and then taken without a word: nobody tells, and it is there all the same.
    world.refuses = 5;
    setLocked(true);
    runTries(4, QUICK);
    assert(!world.refuses && !systemKeyboard() && later.count == 1);
    assert(runLater(1) == 1 && systemKeyboard());
    // Off is tried four times and then waits for the next event.
    world.refuses = 1000;
    setLocked(false), pump(0.1);
    assert(runLater(4) == 4 && systemKeyboard());
    world.refuses = 0;
    uaChangedCallback(NULL, NULL, NULL, NULL, NULL);
    assert(!systemKeyboard() && !later.count);
    // Refused for long: tried on, less often, one at a time.
    world.refuses = 1000;
    setLocked(true);
    runTries(4, QUICK), runTries(30, SLOW);
    // An event brings the quick ones back. A keyboard that is attached meanwhile, or the unlock, ends them: nothing turns it on.
    uaChangedCallback(NULL, NULL, NULL, NULL, NULL);
    runTries(1, SLOW), runTries(3, QUICK), runTries(1, SLOW);
    world.refuses = 0;
    setCover(true), pump(0.15);
    assert(runLater(1) == 1 && !systemKeyboard());
    world.refuses = 1000;
    setCover(false);
    runTries(6, EITHER);
    world.refuses = 0;
    setLocked(false), pump(0.1);
    assert(runLater(1) == 1 && !systemKeyboard() && touchKeyboard());
    world.refuses = 1;
    setLocked(true);
    assert(runLater(1) == 1 && systemKeyboard());
    // Unlocked before the next try: the keyboard is not wanted any more, and the try writes nothing.
    world.refuses = 1;
    closeSystemKeyboard(true);
    assert(!systemKeyboard() && later.count == 1);
    setLocked(false);
    const int before = world.panelCalls;
    assert(runLater(1) == 1 && world.panelCalls == before && !systemKeyboard());
    onlyOurs();

    fresh(@"login window, the switch refused");
    world.refuses = 1;
    begin(0);
    assert(!systemKeyboard() && later.count == 2);  // the look every 2 s, and the next try
    dispatch_block_t again = later.firstObject;
    [later removeObjectAtIndex:0];
    again();
    assert(systemKeyboard() && later.count == 1);
    // After the looks have ended.
    assert(runLater(15) == 15);
    world.refuses = 1;
    setCover(true);
    assert(systemKeyboard() && runLater(1) == 1 && !systemKeyboard());
    world.refuses = 1;
    setCover(false);
    assert(!systemKeyboard() && runLater(1) == 1 && systemKeyboard());
    // The last keyboard goes long after the looks have ended, and nobody tells when the switch works again.
    setCover(true);
    world.refuses = 5;
    setCover(false);
    runTries(4, QUICK);
    assert(!systemKeyboard() && runLater(1) == 1 && systemKeyboard());
    onlyOurs();

    fresh(@"lock screen, the preferences' server does not answer");
    begin(501);
    world.badSyncs = 2;
    setLocked(true);
    assert(!world.badSyncs && later.count == 1);  // it reads as on, and is not
    assert(runLater(1) == 1 && systemKeyboard() && !world.lost);
    onlyOurs();
}

// Waking and the session's turn look at everything again; a session behind another one's does nothing.
static void testLookAgain(void) {
    fresh(@"awake, before the word of the lock");
    begin(501);
    world.locked = true;
    lookAgain("wake");
    assert(systemKeyboard() && !later.count);
    // Refused while asleep; nobody tells of the cover either.
    prefs[@UA "virtualKeyboardOnOff"] = @NO;
    world.refuses = 1;
    lookAgain("wake");
    assert(!systemKeyboard() && later.count == 1);
    world.cover = true;
    lookAgain("wake"), pump(0.15);
    assert(runLater(1) == 1 && !systemKeyboard());
    world.cover = false;
    // The lock's end is its own notice's.
    world.locked = false;
    lookAgain("wake");
    assert(systemKeyboard());
    setLocked(false), pump(0.1);
    assert(!systemKeyboard() && touchKeyboard() && !later.count);
    onlyOurs();

    fresh(@"another user's turn while the switch is refused");
    begin(501);
    world.refuses = 1000;
    setLocked(true);
    runTries(5, EITHER);
    sessionActive(false);
    const int calls = world.panelCalls, opened = world.opened;
    world.refuses = 0;
    assert(runLater(1) == 1);
    setCover(true), setCover(false), setLocked(true), uaChangedCallback(NULL, NULL, NULL, NULL, NULL), pump(0.1);
    assert(world.panelCalls == calls && world.opened == opened && !systemKeyboard() && !later.count);
    sessionActive(true);
    assert(systemKeyboard() && !later.count);
    setLocked(false), pump(0.1);
    // What the user opened stays open over another's turn.
    prefs[@UA "virtualKeyboardOnOff"] = @YES;
    sessionActive(false), sessionActive(true);
    assert(systemKeyboard() && touchKeyboard());
    onlyOurs();
}

static void testTwoUsers(void) {
    fresh(@"two users");
    // The other user's session, with its own keyboard, stays while this one logs in.
    HostApplication *other;
    begin(501);
    other = running.firstObject;
    world.uid = 502;
    begin(502);
    assert(running.count == 2 && gExternalCount == 0 && touchKeyboard() && gTouchDevice != other.device);
    // Both menu apps survive attachment. Loss of the other session's device is irrelevant.
    setCover(true), pump(0.15);
    assert(running.count == 2 && running.firstObject == other && !selected());
    setCover(false), pump(0.1);
    deviceGoes(other.device);
    assert(touchKeyboard() && !systemKeyboard());
    onlyOurs();
}

// The earlier watcher's marks go. They do not tell who turned on clicking by resting the pointer: that stays as it is.
static void testOldMarks(void) {
    static NSString *const old[] = {@"oskSessionProvisioned", @"oskLoginWindowProvisioned", @"oskLoginWindowUnavailable", @"oskPinyinProvisioned",
                                    @"oskAutoToggle", @"oskFloatingButton", @"oskLegacyRestart"};
    for (int run = 0; run < 4; ++run) {
        const uid_t uid = run & 1 ? 501 : 0;
        const bool dwell = !(run & 2);
        fresh([NSString stringWithFormat:@"after the earlier watcher, %s, clicking by resting %s", uid ? "desktop" : "login window", dwell ? "on" : "off"]);
        for (size_t i = 0; i < sizeof(old) / sizeof(*old); ++i) prefs[[@OWN stringByAppendingString:old[i]]] = @YES;
        prefs[@UA "dwellEnabled"] = @(dwell);
        begin(uid);
        assert([prefs[@UA "dwellEnabled"] boolValue] == dwell && systemKeyboard() == !uid);
        for (size_t i = 0; i < sizeof(old) / sizeof(*old); ++i) assert(!prefs[[@OWN stringByAppendingString:old[i]]]);
        setCover(true), setCover(false), pump(0.1);
        assert([prefs[@UA "dwellEnabled"] boolValue] == dwell);
        onlyOurs();
        // The next start finds nothing to write.
        endSession();
        [writes removeAllObjects];
        begin(uid);
        for (NSString *write in writes) assert(![write hasPrefix:@OWN]);
    }
}

int main(void) {
    @autoreleasepool {
        atexit(endChildren);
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
        puts("osk daemon PASS");
    }
}
