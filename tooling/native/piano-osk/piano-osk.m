// SPDX-License-Identifier: BSD-2-Clause-Patent
// piano-osk decides when PianoTouchKeyboard, the on-screen keyboard, is there, by the rules of OskPolicy.h: by its icon alone beside a
// physical keyboard, else automatic on the desktop (or by its icon alone, as the user chose in Piano Monitor) and always there at the
// login window and on the lock screen, but not on the page for the PIN or the pattern. From onepluspad-2pro-macos 99d7077f and fe3b8042,
// userland/osk/erhai-osk.m (NOTICE).
//
// A task of PianoHelper in the desktop session and at the login window (docs/startup-jobs.md), beside PianoTouchKeyboard. Event driven:
//   - PianoKeyboard's "piano-keyboard-attached" property (kIOMessageServicePropertyChange)
//   - IOHIDDevice arrival/termination: external typing keyboards
//   - The first letter of an external keyboard that is a mouse or a trackpad too (W-666)
//   - On the desktop, Piano Monitor's word that the user chose between the two
//   - At the login window, piano-unlockd's word of the page for the PIN or the pattern
//   - Local user activity while dark, at the login window, or locked: native screen Tip Switches, magnetic cover /
//     external keyboard keys, touchpad / pointer motion and buttons, and (when dark) power/wake buttons and root-domain
//     user-active requests
//   - The screen locking and unlocking
//   - Waking, and the session's turn after another user's
//
// Diagnostics:
//   piano-osk --probe | --stderr
#import <AppKit/AppKit.h>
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
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "OskPolicy.h"

_Static_assert(OSK_HID_PAGE_GENERIC_DESKTOP == kHIDPage_GenericDesktop &&
                   OSK_HID_USAGE_GD_POINTER == kHIDUsage_GD_Pointer &&
                   OSK_HID_USAGE_GD_MOUSE == kHIDUsage_GD_Mouse &&
                   OSK_HID_USAGE_GD_KEYBOARD == kHIDUsage_GD_Keyboard &&
                   OSK_HID_USAGE_GD_KEYPAD == kHIDUsage_GD_Keypad &&
                   OSK_HID_USAGE_GD_X == kHIDUsage_GD_X &&
                   OSK_HID_USAGE_GD_Y == kHIDUsage_GD_Y &&
                   OSK_HID_USAGE_GD_WHEEL == kHIDUsage_GD_Wheel &&
                   OSK_HID_PAGE_KEYBOARD_OR_KEYPAD == kHIDPage_KeyboardOrKeypad &&
                   OSK_HID_USAGE_KEY_A == kHIDUsage_KeyboardA &&
                   OSK_HID_USAGE_KEY_Z == kHIDUsage_KeyboardZ &&
                   OSK_HID_USAGE_KEY_LEFT_CONTROL == kHIDUsage_KeyboardLeftControl &&
                   OSK_HID_USAGE_KEY_LEFT_SHIFT == kHIDUsage_KeyboardLeftShift &&
                   OSK_HID_USAGE_KEY_RIGHT_SHIFT == kHIDUsage_KeyboardRightShift &&
                   OSK_HID_USAGE_KEY_RIGHT_GUI == kHIDUsage_KeyboardRightGUI &&
                   OSK_HID_PAGE_BUTTON == kHIDPage_Button &&
                   OSK_HID_PAGE_CONSUMER == kHIDPage_Consumer &&
                   OSK_HID_USAGE_CSMR_CONTROL == kHIDUsage_Csmr_ConsumerControl &&
                   OSK_HID_USAGE_CSMR_POWER == kHIDUsage_Csmr_Power &&
                   OSK_HID_USAGE_CSMR_RESET == kHIDUsage_Csmr_Reset &&
                   OSK_HID_USAGE_CSMR_SLEEP == kHIDUsage_Csmr_Sleep &&
                   OSK_HID_USAGE_CSMR_MENU == kHIDUsage_Csmr_Menu &&
                   OSK_HID_USAGE_CSMR_LOCK == kHIDUsage_Csmr_ALTerminalLockOrScreensaver &&
                   OSK_HID_USAGE_CSMR_AC_PAN == kHIDUsage_Csmr_ACPan &&
                   OSK_HID_PAGE_DIGITIZER == kHIDPage_Digitizer &&
                   OSK_HID_USAGE_DIG_TOUCH_SCREEN == kHIDUsage_Dig_TouchScreen &&
                   OSK_HID_USAGE_DIG_TOUCH_PAD == kHIDUsage_Dig_TouchPad &&
                   OSK_HID_USAGE_DIG_TIP_SWITCH == kHIDUsage_Dig_TipSwitch,
               "OskPolicy.h HID usage constants must match IOHIDUsageTables.h");

#define COVER_SERVICE "PianoKeyboard"
#define COVER_ATTACH_KEY "piano-keyboard-attached"
#define DISPLAY_SERVICE "NativeGopDisplay"
#define DISPLAY_POWER_KEY "piano-display-power"
#define DISPLAY_MESSAGES_KEY "piano-display-power-messages"
#define ROOT_DOMAIN_SERVICE "IOPMrootDomain"
#define PM_REQUEST_USER_ACTIVE iokit_family_msg(sub_iokit_powermanagement, 0x460)
#define OWN_DOMAIN CFSTR("com.unixnu.piano")

typedef Boolean (*UABoolGetFn)(void);
typedef void (*UAVirtualKeyboardSetFn)(Boolean enabled, Boolean dwell, Boolean startStopAssistiveControl, Boolean startStopDwell);
typedef int (*MKBGetDeviceLockStateFn)(CFDictionaryRef options);

typedef struct {
    uint64_t regId;
    uint32_t vendorId;
    uint32_t productId;
    uint32_t primaryUsagePage;
    uint32_t primaryUsage;
    char ioClass[128];
    char transport[64];
    char product[128];
    bool letters;  // an external keyboard, by what it says of itself
    bool points;   // a mouse or a trackpad, which its keyboard may be beside or a part of
    bool typed;    // a letter came from it, now or at an earlier connection
} HidDevice;

static os_log_t gLog;
static bool gStderr = false;
static bool gRunning = false;
static UABoolGetFn gSwitchControlEnabled;
static MKBGetDeviceLockStateFn gDeviceLockState;
static bool gActive = true;        // this session has the screen; another one's keyboard is that one's business

static IONotificationPortRef gPort = NULL;
static io_iterator_t gCoverMatchIter = 0;
static io_service_t gCoverService = 0;
static io_object_t gCoverInterest = 0;
static bool gCoverAttached = false, gCoverKnown = false;

static io_iterator_t gDisplayMatchIter = 0;
static io_service_t gDisplayService = 0;
static io_object_t gDisplayInterest = 0;
static bool gDisplayOff = false, gDisplayKnown = false, gDisplayMarked = false;

static io_iterator_t gRootDomainMatchIter = 0;
static io_service_t gRootDomainService = 0;
static io_object_t gRootDomainInterest = 0;

static io_iterator_t gHidMatchIter = 0;
static io_iterator_t gHidTermIter = 0;
enum { kMaxExternals = 64, kMaxWakeDevices = 64, kWakeReportBytes = 128 };
static HidDevice gExternals[kMaxExternals];  // keyboards, mice and trackpads
static unsigned gExternalCount = 0;
static int gModeToken = NOTIFY_TOKEN_INVALID, gPageToken = NOTIFY_TOKEN_INVALID;
static int gMode = -1;  // enum OskMode, once one is set
static bool gLocked = false;
static bool gKeybagLocked = true;
static bool gByHand = false;
static IOHIDDeviceRef gScreen;
static uint64_t gScreenId;
static NSMutableIndexSet *gDownTips;
static OskWake gWake;

typedef struct {
    bool inUse;
    uint64_t regId;
    io_service_t service;
    enum OskWakeDevice kind;
    bool isCoverMt;
    bool denied;
    OskTyping typing;
    IOHIDDeviceRef hid;
    uint8_t report[kWakeReportBytes];
} WakeHidEntry;
static WakeHidEntry gWakeDevices[kMaxWakeDevices];

static void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void note(const char *fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (gLog) os_log(gLog, "%{public}s", line);
    if (gStderr) fprintf(stderr, "piano-osk: %s\n", line);
}

static void *openUniversalAccess(void) {
    return dlopen("/System/Library/PrivateFrameworks/UniversalAccess.framework/Frameworks/UniversalAccessCore.framework/UniversalAccessCore",
                  RTLD_LAZY | RTLD_LOCAL);
}

static void loadQuestions(void) {
    void *ua = openUniversalAccess();
    if (ua) gSwitchControlEnabled = (UABoolGetFn)dlsym(ua, "UASwitchControlIsEnabled");
    void *mkb = dlopen("/System/Library/PrivateFrameworks/MobileKeyBag.framework/MobileKeyBag", RTLD_LAZY | RTLD_LOCAL);
    if (mkb) gDeviceLockState = (MKBGetDeviceLockStateFn)dlsym(mkb, "MKBGetDeviceLockState");
}

// launchd runs an agent of the login window as root and one of a desktop as its user.
static bool atLoginWindow(void) { return geteuid() == 0; }

static bool readBoolProperty(io_service_t service, CFStringRef key, bool *out) {
    if (!service) return false;
    CFTypeRef v = IORegistryEntryCreateCFProperty(service, key, kCFAllocatorDefault, 0);
    bool ok = false;
    if (v) {
        if (CFGetTypeID(v) == CFBooleanGetTypeID()) {
            *out = CFBooleanGetValue((CFBooleanRef)v) != false;
            ok = true;
        } else if (CFGetTypeID(v) == CFNumberGetTypeID()) {
            long n = 0;
            if (CFNumberGetValue((CFNumberRef)v, kCFNumberLongType, &n)) {
                *out = (n != 0);
                ok = true;
            }
        }
        CFRelease(v);
    }
    return ok;
}

static bool readUint32Property(io_service_t service, CFStringRef key, uint32_t *out) {
    if (!service) return false;
    CFTypeRef v = IORegistryEntryCreateCFProperty(service, key, kCFAllocatorDefault, 0);
    bool ok = false;
    if (v) {
        if (CFGetTypeID(v) == CFNumberGetTypeID()) {
            long long n = 0;
            if (CFNumberGetValue((CFNumberRef)v, kCFNumberLongLongType, &n) && n >= 0) {
                *out = (uint32_t)n;
                ok = true;
            }
        }
        CFRelease(v);
    }
    return ok;
}

static void readStringProperty(io_service_t service, CFStringRef key, bool searchParents, char *out, size_t cap) {
    if (!cap) return;
    out[0] = '\0';
    if (!service) return;
    CFTypeRef v = searchParents
        ? IORegistryEntrySearchCFProperty(service, kIOServicePlane, key, kCFAllocatorDefault,
                                          kIORegistryIterateRecursively | kIORegistryIterateParents)
        : IORegistryEntryCreateCFProperty(service, key, kCFAllocatorDefault, 0);
    if (v) {
        if (CFGetTypeID(v) == CFStringGetTypeID()) {
            CFStringGetCString((CFStringRef)v, out, (CFIndex)cap, kCFStringEncodingUTF8);
        }
        CFRelease(v);
    }
}

static void readUsages(io_service_t service, HidDevice *info, bool *hasKeyboard) {
    readUint32Property(service, CFSTR(kIOHIDPrimaryUsagePageKey), &info->primaryUsagePage);
    readUint32Property(service, CFSTR(kIOHIDPrimaryUsageKey), &info->primaryUsage);
    info->points = osk_points(info->primaryUsagePage, info->primaryUsage);
    *hasKeyboard = info->primaryUsagePage == kHIDPage_GenericDesktop && info->primaryUsage == kHIDUsage_GD_Keyboard;
    // Each collection, those inside another too.
    NSArray *pairs = CFBridgingRelease(IORegistryEntryCreateCFProperty(service, CFSTR(kIOHIDDeviceUsagePairsKey), kCFAllocatorDefault, 0));
    if (![pairs isKindOfClass:NSArray.class]) return;
    for (NSDictionary *pair in pairs) {
        if (![pair isKindOfClass:NSDictionary.class]) continue;
        NSNumber *page = pair[@kIOHIDDeviceUsagePageKey], *usage = pair[@kIOHIDDeviceUsageKey];
        if (![page isKindOfClass:NSNumber.class] || ![usage isKindOfClass:NSNumber.class]) continue;
        info->points |= osk_points(page.unsignedIntValue, usage.unsignedIntValue);
        *hasKeyboard |= page.unsignedIntValue == kHIDPage_GenericDesktop && usage.unsignedIntValue == kHIDUsage_GD_Keyboard;
    }
}

// What is kept of a device that has typed: its maker, its model and the way it is connected, no serial number, address or name.
static NSString *typedKey(const HidDevice *info) {
    return [NSString stringWithFormat:@"oskTyped %04x:%04x %s", info->vendorId, info->productId, info->transport];
}

static void inspectHidDevice(io_service_t service, HidDevice *info, bool *hasKeyboard) {
    memset(info, 0, sizeof(*info));
    IORegistryEntryGetRegistryEntryID(service, &info->regId);
    io_name_t cls = {};
    if (IOObjectGetClass(service, cls) == KERN_SUCCESS) {
        strlcpy(info->ioClass, cls, sizeof(info->ioClass));
    }
    readUint32Property(service, CFSTR(kIOHIDVendorIDKey), &info->vendorId);
    readUint32Property(service, CFSTR(kIOHIDProductIDKey), &info->productId);
    readStringProperty(service, CFSTR(kIOHIDTransportKey), true, info->transport, sizeof(info->transport));
    readStringProperty(service, CFSTR(kIOHIDProductKey), false, info->product, sizeof(info->product));
    readUsages(service, info, hasKeyboard);
    bool builtIn = false;
    readBoolProperty(service, CFSTR(kIOHIDBuiltInKey), &builtIn);
    if (!osk_is_external_keyboard(builtIn, info->transport, info->product, info->vendorId, info->productId, info->primaryUsagePage,
                                  info->primaryUsage))
        return;
    // Origin: onepluspad-2pro-macos 5a77dded, userland/osk/erhai-osk.m (NOTICE).
    CFTypeRef descriptor = IORegistryEntryCreateCFProperty(service, CFSTR(kIOHIDReportDescriptorKey), kCFAllocatorDefault, 0);
    info->letters = descriptor && CFGetTypeID(descriptor) == CFDataGetTypeID() &&
                    osk_types_letters(CFDataGetBytePtr(descriptor), (size_t)CFDataGetLength(descriptor));
    if (descriptor) CFRelease(descriptor);
    info->typed = info->letters && CFPreferencesGetAppBooleanValue((__bridge CFStringRef)typedKey(info), OWN_DOMAIN, NULL);
}

// The interfaces of one receiver are devices of their own, with the same numbers.
static bool sameModel(const HidDevice *a, const HidDevice *b) {
    return a->vendorId == b->vendorId && a->productId == b->productId && !strcmp(a->transport, b->transport);
}

// It describes a keyboard, but it, or what it came with, points too, and no letter has come from it.
static bool isUnheard(const HidDevice *keyboard) {
    if (!keyboard->letters || keyboard->typed) return false;
    for (unsigned i = 0; i < gExternalCount; ++i)
        if (gExternals[i].points && sameModel(&gExternals[i], keyboard)) return true;
    return false;
}

static unsigned externalKeyboards(void) {
    unsigned count = 0;
    for (unsigned i = 0; i < gExternalCount; ++i) count += gExternals[i].letters && !isUnheard(&gExternals[i]);
    return count;
}

static HidDevice *findExternal(uint64_t regId) {
    for (unsigned i = 0; i < gExternalCount; ++i)
        if (gExternals[i].regId == regId) return &gExternals[i];
    return NULL;
}

static bool addExternal(const HidDevice *info) {
    if (!(info->letters || info->points) || findExternal(info->regId)) return false;
    if (gExternalCount >= kMaxExternals) {
        note("external device table full (%u), ignoring %#llx", gExternalCount, (unsigned long long)info->regId);
        return false;
    }
    gExternals[gExternalCount++] = *info;
    return true;
}

static bool removeExternal(uint64_t regId, HidDevice *removed) {
    HidDevice *const found = findExternal(regId);
    if (!found) return false;
    *removed = *found;
    *found = gExternals[--gExternalCount];
    return true;
}

static void refreshCoverAttached(void) {
    bool attached = false;
    if (gCoverService && readBoolProperty(gCoverService, CFSTR(COVER_ATTACH_KEY), &attached)) {
        gCoverAttached = attached;
        gCoverKnown = true;
    } else {
        gCoverAttached = false;
    }
}

// MobileKeyBag lock states: 0 unlocked (e.g. display-dim shield within the ask-for-password grace window,
// where loginwindow auto-unlocks on user activity without showing a password field), 1 locked, 2 locking,
// 3 disabled (no passcode). Any negative error or unavailable symbol conservatively assumes input is needed.
static void refreshKeybagLocked(void) {
    if (!gDeviceLockState) {
        gKeybagLocked = true;
        return;
    }
    const int state = gDeviceLockState(NULL);
    gKeybagLocked = (state != 0 && state != 3);
}

// At the login window alone: a user's session has no such page.
static enum OskPage unlockPage(void) {
    uint64_t page = OSK_PAGE_NONE;
    if (gPageToken != NOTIFY_TOKEN_INVALID) notify_get_state(gPageToken, &page);
    return (enum OskPage)page;
}

static void readByHand(void) {
    CFPreferencesAppSynchronize(CFSTR(OSK_BY_HAND_DOMAIN));
    gByHand = CFPreferencesGetAppBooleanValue(CFSTR(OSK_BY_HAND_KEY), CFSTR(OSK_BY_HAND_DOMAIN), NULL);
}

static OskFacts facts(void) {
    return (OskFacts){
        .switchControl = gSwitchControlEnabled && gSwitchControlEnabled(),
        .keyboard = gCoverAttached || externalKeyboards() > 0,
        .cover = gCoverAttached,
        .coverUnknown = !gCoverKnown,
        .loginOrLocked = gLocked || atLoginWindow(),
        .displayOff = gDisplayOff,
        .lockNeedsInput = atLoginWindow() || gKeybagLocked,
        .pad = unlockPage() == OSK_PAGE_PAD,
        .byHand = gByHand,
    };
}

static const char *modeName(enum OskMode mode) {
    static const char *const names[] = {"manual", "auto", "always", "manual, beside a keyboard", "at a finger, beside a keyboard"};
    return names[mode];
}

static void reconcile(const char *trigger) {
    if (!gRunning || !gActive) return;
    const OskFacts now = facts();
    const enum OskMode mode = osk_mode(now);
    if ((int)mode == gMode) return;
    gMode = (int)mode;
    char name[64];
    snprintf(name, sizeof(name), OSK_MODE_FORMAT, getuid());
    notify_set_state(gModeToken, mode);
    notify_post(name);
    note("trigger=%s keyboard=%d cover-unknown=%d login-or-locked=%d display-off=%d lock-input=%d page=%d switch-control=%d by-hand=%d -> touch keyboard %s",
         trigger, now.keyboard, now.coverUnknown, now.loginOrLocked, now.displayOff, now.lockNeedsInput, unlockPage(), now.switchControl,
         now.byHand, modeName(mode));
}

static void startPolicy(void) {
    // 5 s for PianoKeyboard to report whether the cover is there. After that it counts as away.
    if (!gCoverKnown) dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        gCoverKnown = true;
        reconcile("no word of the cover");
    });
    reconcile("startup");
}

// Until v1.3 piano-osk turned the system's Accessibility Keyboard on when PianoTouchKeyboard did not show, and could leave it on. Off
// once for each account, with a mark; from then on that switch is the user's, and nothing here reads or writes it.
#define SYSTEM_KEYBOARD_MARK CFSTR("systemKeyboardTurnedOff")
static void turnSystemKeyboardOffOnce(void) {
    if (CFPreferencesGetAppBooleanValue(SYSTEM_KEYBOARD_MARK, OWN_DOMAIN, NULL)) return;
    if (gSwitchControlEnabled && gSwitchControlEnabled()) return;  // the same process draws both
    void *ua = openUniversalAccess();
    const UABoolGetFn enabled = ua ? (UABoolGetFn)dlsym(ua, "UAVirtualKeyboardIsEnabled") : NULL;
    const UAVirtualKeyboardSetFn set = ua ? (UAVirtualKeyboardSetFn)dlsym(ua, "UAVirtualKeyboardSetEnabled") : NULL;
    if (!enabled || !set) return;
    CFStringRef const domain = CFSTR("com.apple.universalaccess");
    bool known = CFPreferencesAppSynchronize(domain);
    const bool was = enabled();
    if (was) {
        // Apple's function also takes the user's own choice of clicking by resting the pointer: it gets the value that is there. The other
        // two stop Assistive Control for the two.
        set(false, CFPreferencesGetAppBooleanValue(CFSTR("dwellEnabled"), domain, NULL), true, true);
        known = CFPreferencesAppSynchronize(domain);
    }
    const bool off = known && !enabled();
    note("the system's keyboard, once: enabled=%d, %s", was, off ? "off" : "not off, again at the next start");
    if (!off) return;
    CFPreferencesSetAppValue(SYSTEM_KEYBOARD_MARK, kCFBooleanTrue, OWN_DOMAIN);
    CFPreferencesAppSynchronize(OWN_DOMAIN);
}

// Held for good: the state of a notification is gone with its last listener.
static void openNotifications(void) {
    char name[64];
    snprintf(name, sizeof(name), OSK_MODE_FORMAT, getuid());
    notify_register_check(name, &gModeToken);
    if (!atLoginWindow()) {
        int token;
        notify_register_dispatch(OSK_BY_HAND_NAME, &token, dispatch_get_main_queue(), ^(int t) {
            (void)t;
            readByHand();
            reconcile("by-hand");
        });
        readByHand();
        return;
    }
    notify_register_dispatch(OSK_PAGE_NAME, &gPageToken, dispatch_get_main_queue(), ^(int token) {
        (void)token;
        reconcile("unlock-page");
    });
}

// The marks and settings of piano-osk-watch, the program before this one, and of its setup script: nothing reads them any more.
static void removeOldMarks(void) {
    CFStringRef const old[] = {
        CFSTR("oskSessionProvisioned"), CFSTR("oskLoginWindowProvisioned"), CFSTR("oskLoginWindowUnavailable"), CFSTR("oskPinyinProvisioned"),
        CFSTR("oskAutoToggle"), CFSTR("oskFloatingButton"), CFSTR("oskLegacyRestart"),
    };
    bool any = false;
    for (size_t i = 0; i < sizeof(old) / sizeof(*old); ++i) {
        CFPropertyListRef value = CFPreferencesCopyAppValue(old[i], OWN_DOMAIN);
        if (!value) continue;
        CFRelease(value);
        CFPreferencesSetAppValue(old[i], NULL, OWN_DOMAIN);
        any = true;
    }
    if (any) CFPreferencesAppSynchronize(OWN_DOMAIN);
}

static void coverInterestCallback(void *ctx, io_service_t service, natural_t messageType, void *argument) {
    (void)ctx;
    (void)service;
    (void)argument;
    if (messageType == kIOMessageServiceIsTerminated) {
        note("%s terminated", COVER_SERVICE);
        if (gCoverInterest) IOObjectRelease(gCoverInterest);
        if (gCoverService) IOObjectRelease(gCoverService);
        gCoverInterest = 0;
        gCoverService = 0;
        gCoverKnown = true;
        gCoverAttached = false;
        reconcile("cover-terminated");
        return;
    }
    if (messageType == kIOMessageServicePropertyChange) {
        const bool prev = gCoverAttached;
        refreshCoverAttached();
        if (prev != gCoverAttached) {
            note("%s %s=%d", COVER_SERVICE, COVER_ATTACH_KEY, gCoverAttached ? 1 : 0);
        }
        reconcile("cover-property");
    }
}

#define SCREEN_LOCKED CFSTR("com.apple.screenIsLocked")
#define SCREEN_UNLOCKED CFSTR("com.apple.screenIsUnlocked")
#define KEYBAG_LOCK_STATUS CFSTR("com.apple.mobile.keybagd.lock_status")

static void syncWakeDevices(void);

static void lockCallback(CFNotificationCenterRef center, void *observer, CFNotificationName name, const void *object,
                         CFDictionaryRef userInfo) {
    (void)center;
    (void)observer;
    (void)object;
    (void)userInfo;
    gLocked = CFEqual(name, SCREEN_LOCKED);
    refreshKeybagLocked();
    syncWakeDevices();
    reconcile(gLocked ? "locked" : "unlocked");
}

static void keybagCallback(CFNotificationCenterRef center, void *observer, CFNotificationName name, const void *object,
                           CFDictionaryRef userInfo) {
    (void)center;
    (void)observer;
    (void)name;
    (void)object;
    (void)userInfo;
    const bool prev = gKeybagLocked;
    refreshKeybagLocked();
    if (prev != gKeybagLocked) reconcile("keybag");
}

static void readLocked(void) {
    NSDictionary *session = CFBridgingRelease(CGSessionCopyCurrentDictionary());
    gLocked = [session[@"CGSSessionScreenIsLocked"] boolValue];
}

static void drainCoverIterator(io_iterator_t iterator, bool notifyReconcile) {
    bool foundNew = false;
    for (io_service_t s; (s = IOIteratorNext(iterator));) {
        if (gCoverService) {
            IOObjectRelease(s);
            continue;
        }
        gCoverService = s;
        IOServiceAddInterestNotification(gPort, s, kIOGeneralInterest, coverInterestCallback, NULL, &gCoverInterest);
        refreshCoverAttached();
        note("watching %s (%s=%d)", COVER_SERVICE, COVER_ATTACH_KEY, gCoverAttached ? 1 : 0);
        foundNew = true;
    }
    if (foundNew && notifyReconcile) reconcile("cover-matched");
}

static void coverMatchedCallback(void *ctx, io_iterator_t iterator) {
    (void)ctx;
    drainCoverIterator(iterator, true);
}

static void declareUserActivity(void) {
    // A single activity event. End it here so no assertion outlives the callback.
    IOPMAssertionID assertion = kIOPMNullAssertionID;
    if (IOPMAssertionDeclareUserActivity(CFSTR("PianoTouch"), kIOPMUserActiveLocal, &assertion) == kIOReturnSuccess)
        IOPMAssertionRelease(assertion);
}

static void setDisplayOff(bool off) {
    if (gDisplayOff == off) return;
    gDisplayOff = off;
    refreshKeybagLocked();
    syncWakeDevices();
    reconcile(off ? "display-off" : "display-on");
}

static void refreshDisplayOff(void) {
    bool powerOn = true;
    if (gDisplayService && readBoolProperty(gDisplayService, CFSTR(DISPLAY_POWER_KEY), &powerOn)) {
        gDisplayKnown = true;
        setDisplayOff(!powerOn);
    } else if (!gDisplayKnown) {
        setDisplayOff(CGDisplayIsAsleep(CGMainDisplayID()) != 0);
    }
}

static void displayInterestCallback(void *ctx, io_service_t service, natural_t messageType, void *argument) {
    (void)ctx;
    (void)service;
    (void)argument;
    if (messageType == kIOMessageServiceIsTerminated) {
        if (gDisplayInterest) IOObjectRelease(gDisplayInterest);
        if (gDisplayService) IOObjectRelease(gDisplayService);
        gDisplayInterest = 0;
        gDisplayService = 0;
        gDisplayKnown = gDisplayMarked = false;
        refreshDisplayOff();
        return;
    }
    if (messageType == kIOMessageServicePropertyChange) refreshDisplayOff();
}

static void drainDisplayIterator(io_iterator_t iterator) {
    for (io_service_t s; (s = IOIteratorNext(iterator));) {
        bool marked = false, powerOn = true;
        readBoolProperty(s, CFSTR(DISPLAY_MESSAGES_KEY), &marked);
        if (!marked && !readBoolProperty(s, CFSTR(DISPLAY_POWER_KEY), &powerOn)) {
            IOObjectRelease(s);
            continue;
        }
        if (gDisplayService && (gDisplayMarked || !marked)) {
            IOObjectRelease(s);
            continue;
        }
        if (gDisplayInterest) IOObjectRelease(gDisplayInterest);
        if (gDisplayService) IOObjectRelease(gDisplayService);
        gDisplayInterest = 0;
        gDisplayService = s;
        gDisplayMarked = marked;
        IOServiceAddInterestNotification(gPort, s, kIOGeneralInterest, displayInterestCallback, NULL, &gDisplayInterest);
        refreshDisplayOff();
    }
}

static void displayMatchedCallback(void *ctx, io_iterator_t iterator) {
    (void)ctx;
    drainDisplayIterator(iterator);
}

// Kernel drivers without a display wrangler (PianoPolicy short power-key wake, cover open, wake-on-plug, PianoKeyboard)
// ask IOPMrootDomain for user activity via kIOPMMessageRequestUserActive. On macOS 27.3.1 IOMobileFramebuffer stays dark
// until a local user-activity assertion is declared in user space.
static void rootDomainCallback(void *ctx, io_service_t service, natural_t messageType, void *argument) {
    (void)ctx;
    (void)service;
    (void)argument;
    if (messageType == kIOMessageServiceIsTerminated) {
        if (gRootDomainInterest) IOObjectRelease(gRootDomainInterest);
        if (gRootDomainService) IOObjectRelease(gRootDomainService);
        gRootDomainInterest = 0;
        gRootDomainService = 0;
        return;
    }
    if (messageType == PM_REQUEST_USER_ACTIVE && gActive &&
        osk_wake_try(&gWake, gDisplayOff, clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW))) {
        declareUserActivity();
    }
}

static void drainRootDomainIterator(io_iterator_t iterator) {
    for (io_service_t s; (s = IOIteratorNext(iterator));) {
        if (gRootDomainService) {
            IOObjectRelease(s);
            continue;
        }
        gRootDomainService = s;
        IOServiceAddInterestNotification(gPort, s, kIOGeneralInterest, rootDomainCallback, NULL, &gRootDomainInterest);
    }
}

static void rootDomainMatchedCallback(void *ctx, io_iterator_t iterator) {
    (void)ctx;
    drainRootDomainIterator(iterator);
}

// loginwindow's idle screen overlooks direct touch, and macOS 27.3.1 display-off overlooks keyboard, touchpad and power-key
// wake until IOPMAssertionDeclareUserActivity is called. Each Finger collection has its own Tip Switch; track even a
// suppressed down until that same finger lifts.
static void screenTip(void *ctx, IOReturn result, void *sender, IOHIDValueRef value) {
    (void)ctx;
    (void)sender;
    if (result != kIOReturnSuccess || !gActive) return;
    const NSUInteger tip = IOHIDElementGetCookie(IOHIDValueGetElement(value));
    const bool wasDown = [gDownTips containsIndex:tip];
    const bool down = IOHIDValueGetIntegerValue(value) != 0;
    if (down) [gDownTips addIndex:tip];
    else [gDownTips removeIndex:tip];
    if (!osk_wake_on_tip(&gWake, gDisplayOff || gLocked || atLoginWindow(), wasDown, down,
                         clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW)))
        return;
    declareUserActivity();
}

// The first letter of a device that points too: it is a keyboard from now on, here and at each later connection.
static void firstLetter(uint64_t regId) {
    HidDevice *const from = findExternal(regId);
    if (!from || !isUnheard(from)) return;
    for (unsigned i = 0; i < gExternalCount; ++i)
        if (gExternals[i].letters && sameModel(&gExternals[i], from)) gExternals[i].typed = true;
    if (from->vendorId) {  // without one another maker's mouse would be taken for it
        CFPreferencesSetAppValue((__bridge CFStringRef)typedKey(from), kCFBooleanTrue, OWN_DOMAIN);
        CFPreferencesAppSynchronize(OWN_DOMAIN);
    }
    note("external keyboard: reg=%#llx has typed", (unsigned long long)regId);
    reconcile("first-letter");
    // Later: this is the callback of the device that it closes.
    dispatch_async(dispatch_get_main_queue(), ^{ syncWakeDevices(); });
}

static void wakeHidValue(void *ctx, IOReturn result, void *sender, IOHIDValueRef value) {
    (void)sender;
    if (result != kIOReturnSuccess || !gActive) return;
    WakeHidEntry *const entry = ctx;
    IOHIDElementRef element = IOHIDValueGetElement(value);
    if (osk_typed(&entry->typing, IOHIDElementGetUsagePage(element), IOHIDElementGetUsage(element), IOHIDValueGetIntegerValue(value)))
        firstLetter(entry->regId);
    if (!osk_wake_on_hid_value(&gWake, gDisplayOff, gLocked || atLoginWindow(),
                               IOHIDElementGetUsagePage(element), IOHIDElementGetUsage(element),
                               IOHIDValueGetIntegerValue(value), clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW)))
        return;
    declareUserActivity();
}

static void wakeMtReport(void *ctx, IOReturn result, void *sender, IOHIDReportType type,
                         uint32_t reportId, uint8_t *report, CFIndex reportLength) {
    (void)ctx;
    (void)sender;
    (void)reportId;
    if (result != kIOReturnSuccess || type != kIOHIDReportTypeInput || !gActive || reportLength <= 0) return;
    if (!osk_wake_on_mt_report(&gWake, gDisplayOff, gLocked || atLoginWindow(),
                               report, (size_t)reportLength, clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW)))
        return;
    declareUserActivity();
}

static NSArray<NSDictionary *> *wakeMatchingFor(enum OskWakeDevice kind) {
    switch (kind) {
        case OSK_WAKE_KEYBOARD:
            return @[
                @{@kIOHIDElementUsagePageKey: @(kHIDPage_KeyboardOrKeypad)},
                @{@kIOHIDElementUsagePageKey: @(kHIDPage_Consumer)},
                @{@kIOHIDElementUsagePageKey: @(OSK_HID_PAGE_APPLE_VENDOR_TOP_CASE),
                  @kIOHIDElementUsageKey: @(OSK_HID_USAGE_AV_TOP_CASE_KEYBOARD_FN)},
            ];
        case OSK_WAKE_POINTER:
            return @[
                @{@kIOHIDElementUsagePageKey: @(kHIDPage_GenericDesktop), @kIOHIDElementUsageKey: @(kHIDUsage_GD_X)},
                @{@kIOHIDElementUsagePageKey: @(kHIDPage_GenericDesktop), @kIOHIDElementUsageKey: @(kHIDUsage_GD_Y)},
                @{@kIOHIDElementUsagePageKey: @(kHIDPage_GenericDesktop), @kIOHIDElementUsageKey: @(kHIDUsage_GD_Wheel)},
                @{@kIOHIDElementUsagePageKey: @(kHIDPage_Button)},
                @{@kIOHIDElementUsagePageKey: @(kHIDPage_Consumer), @kIOHIDElementUsageKey: @(kHIDUsage_Csmr_ACPan)},
                @{@kIOHIDElementUsagePageKey: @(kHIDPage_Digitizer), @kIOHIDElementUsageKey: @(kHIDUsage_Dig_TipSwitch)},
            ];
        case OSK_WAKE_CONSUMER:
            return @[
                @{@kIOHIDElementUsagePageKey: @(kHIDPage_Consumer), @kIOHIDElementUsageKey: @(kHIDUsage_Csmr_Power)},
                @{@kIOHIDElementUsagePageKey: @(kHIDPage_Consumer), @kIOHIDElementUsageKey: @(kHIDUsage_Csmr_Reset)},
                @{@kIOHIDElementUsagePageKey: @(kHIDPage_Consumer), @kIOHIDElementUsageKey: @(kHIDUsage_Csmr_Sleep)},
                @{@kIOHIDElementUsagePageKey: @(kHIDPage_Consumer), @kIOHIDElementUsageKey: @(kHIDUsage_Csmr_Menu)},
            ];
        default:
            return @[];
    }
}

static bool wakeArmed(void) {
    return gRunning && gActive && (gDisplayOff || gLocked || atLoginWindow());
}

static void closeWakeEntry(WakeHidEntry *entry) {
    if (!entry->hid) return;
    IOHIDDeviceRegisterInputValueCallback(entry->hid, NULL, NULL);
    if (entry->isCoverMt)
        IOHIDDeviceRegisterInputReportCallback(entry->hid, entry->report, sizeof(entry->report), NULL, NULL);
    IOHIDDeviceUnscheduleFromRunLoop(entry->hid, CFRunLoopGetMain(), kCFRunLoopDefaultMode);
    IOHIDDeviceClose(entry->hid, kIOHIDOptionsTypeNone);
    CFRelease(entry->hid);
    entry->hid = NULL;
    entry->typing = (OskTyping){0};
}

// Keep keyboard, pointer and button HID devices closed during unlocked lit desktop use so normal typing and cursor
// movement incur zero callbacks. Open them only while dark, locked, or at the login window; and, until its first letter, a keyboard that
// is a mouse or a trackpad too. Only its keys are heard then, not its movements.
static void syncWakeDevices(void) {
    const bool armed = wakeArmed();
    int listenAccess = -1;
    for (unsigned i = 0; i < kMaxWakeDevices; ++i) {
        WakeHidEntry *entry = &gWakeDevices[i];
        if (!entry->inUse) continue;
        const HidDevice *const external = findExternal(entry->regId);
        if (!armed && !(gRunning && gActive && external && isUnheard(external))) {
            closeWakeEntry(entry);
            entry->denied = false;
            continue;
        }
        if (entry->hid || entry->denied) continue;
        if (entry->kind == OSK_WAKE_KEYBOARD) {
            if (listenAccess < 0)
                listenAccess = IOHIDCheckAccess(kIOHIDRequestTypeListenEvent) == kIOHIDAccessTypeGranted ? 1 : 0;
            if (!listenAccess) {
                entry->denied = true;
                continue;
            }
        }
        IOHIDDeviceRef hid = IOHIDDeviceCreate(kCFAllocatorDefault, entry->service);
        if (!hid) {
            entry->denied = true;
            continue;
        }
        IOReturn result = IOHIDDeviceOpen(hid, kIOHIDOptionsTypeNone);
        if (result != kIOReturnSuccess) {
            note("wake hid: open %#llx failed (%#x)", (unsigned long long)entry->regId, result);
            CFRelease(hid);
            entry->denied = true;
            continue;
        }
        entry->hid = hid;
        IOHIDDeviceSetInputValueMatchingMultiple(hid, (__bridge CFArrayRef)wakeMatchingFor(entry->kind));
        IOHIDDeviceRegisterInputValueCallback(hid, wakeHidValue, entry);
        if (entry->isCoverMt)
            IOHIDDeviceRegisterInputReportCallback(hid, entry->report, sizeof(entry->report), wakeMtReport, NULL);
        IOHIDDeviceScheduleWithRunLoop(hid, CFRunLoopGetMain(), kCFRunLoopDefaultMode);
    }
}

static void addWakeDevice(io_service_t service, const HidDevice *info, enum OskWakeDevice kind) {
    int freeSlot = -1;
    for (unsigned i = 0; i < kMaxWakeDevices; ++i) {
        if (gWakeDevices[i].inUse && gWakeDevices[i].regId == info->regId) return;
        if (!gWakeDevices[i].inUse && freeSlot < 0) freeSlot = (int)i;
    }
    if (freeSlot < 0) return;
    IOObjectRetain(service);
    WakeHidEntry *entry = &gWakeDevices[freeSlot];
    memset(entry, 0, sizeof(*entry));
    entry->inUse = true;
    entry->regId = info->regId;
    entry->service = service;
    entry->kind = kind;
    entry->isCoverMt = strcmp(info->product, "Piano Keyboard Cover Multitouch") == 0;
}

static void removeWakeDevice(uint64_t regId) {
    for (unsigned i = 0; i < kMaxWakeDevices; ++i) {
        WakeHidEntry *entry = &gWakeDevices[i];
        if (!entry->inUse || entry->regId != regId) continue;
        closeWakeEntry(entry);
        IOObjectRelease(entry->service);
        memset(entry, 0, sizeof(*entry));
        return;
    }
}

static void stopWatchingScreen(void) {
    if (!gScreen) return;
    IOHIDDeviceRegisterInputValueCallback(gScreen, NULL, NULL);
    IOHIDDeviceUnscheduleFromRunLoop(gScreen, CFRunLoopGetMain(), kCFRunLoopDefaultMode);
    IOHIDDeviceClose(gScreen, kIOHIDOptionsTypeNone);
    CFRelease(gScreen);
    gScreen = NULL;
    gDownTips = nil;
}

static void watchScreen(io_service_t service, uint64_t regId) {
    IOHIDDeviceRef screen = IOHIDDeviceCreate(kCFAllocatorDefault, service);
    if (!screen) return;
    IOReturn result = IOHIDDeviceOpen(screen, kIOHIDOptionsTypeNone);
    if (result != kIOReturnSuccess) {
        note("touch wake: screen open failed (%#x)", result);
        CFRelease(screen);
        return;
    }
    stopWatchingScreen();  // the new service can arrive before the old one's termination
    gScreen = screen;
    gScreenId = regId;
    gDownTips = [NSMutableIndexSet indexSet];
    NSDictionary *tips = @{@kIOHIDElementUsagePageKey: @(kHIDPage_Digitizer), @kIOHIDElementUsageKey: @(kHIDUsage_Dig_TipSwitch)};
    IOHIDDeviceSetInputValueMatching(screen, (__bridge CFDictionaryRef)tips);
    IOHIDDeviceRegisterInputValueCallback(screen, screenTip, NULL);
    IOHIDDeviceScheduleWithRunLoop(screen, CFRunLoopGetMain(), kCFRunLoopDefaultMode);
}

static void drainHidMatched(io_iterator_t iterator, bool notifyReconcile) {
    bool changed = false, wakeAdded = false;
    for (io_service_t s; (s = IOIteratorNext(iterator));) {
        HidDevice info;
        bool hasKeyboard = false;
        inspectHidDevice(s, &info, &hasKeyboard);
        const enum OskWakeDevice wakeKind =
            osk_wake_device(info.transport, info.product, TOUCH_KEYBOARD_PRODUCT, info.primaryUsagePage, info.primaryUsage);
        if (wakeKind == OSK_WAKE_SCREEN) {
            watchScreen(s, info.regId);
        } else if (wakeKind != OSK_WAKE_NONE) {
            addWakeDevice(s, &info, wakeKind);
            wakeAdded = true;
        }
        IOObjectRelease(s);
        if (addExternal(&info)) {
            if (info.letters)
                note("external keyboard added: reg=%#llx class=%s vid=%#06x pid=%#06x primary=%u/%u transport=%s product=%s points=%d typed=%d",
                     (unsigned long long)info.regId, info.ioClass, info.vendorId, info.productId, info.primaryUsagePage, info.primaryUsage,
                     info.transport[0] ? info.transport : "-", info.product[0] ? info.product : "-", info.points, info.typed);
            changed = true;
        }
    }
    if ((wakeAdded || changed) && gRunning) syncWakeDevices();
    if (changed && notifyReconcile) reconcile("hid-added");
}

static void drainHidTerminated(io_iterator_t iterator, bool notifyReconcile) {
    bool changed = false;
    for (io_service_t s; (s = IOIteratorNext(iterator));) {
        uint64_t regId = 0;
        IORegistryEntryGetRegistryEntryID(s, &regId);
        IOObjectRelease(s);
        if (regId == gScreenId) stopWatchingScreen();
        removeWakeDevice(regId);
        HidDevice removed;
        if (removeExternal(regId, &removed)) {
            if (removed.letters)
                note("external keyboard removed: reg=%#llx class=%s vid=%#06x pid=%#06x", (unsigned long long)removed.regId, removed.ioClass,
                     removed.vendorId, removed.productId);
            changed = true;
        }
    }
    if (changed && gRunning) syncWakeDevices();
    if (changed && notifyReconcile) reconcile("hid-removed");
}

static void hidMatchedCallback(void *ctx, io_iterator_t iterator) {
    (void)ctx;
    drainHidMatched(iterator, true);
}

static void hidTerminatedCallback(void *ctx, io_iterator_t iterator) {
    (void)ctx;
    drainHidTerminated(iterator, true);
}

// Awake, or this session's turn again: what was told meanwhile may still be on its way, or was told to nobody. A lock is taken from
// here, its end only from its own notice: the screen may be about to lock.
static void lookAgain(const char *trigger) {
    const bool locked = gLocked;
    readLocked();
    gLocked |= locked;
    refreshKeybagLocked();
    refreshDisplayOff();
    refreshCoverAttached();
    drainHidTerminated(gHidTermIter, false);
    drainHidMatched(gHidMatchIter, false);
    syncWakeDevices();
    note("%s: locked=%d display-off=%d cover=%d ext=%u", trigger, gLocked, gDisplayOff, gCoverAttached, externalKeyboards());
    reconcile(trigger);
}

static void sessionActive(bool active) {
    gActive = active;
    if (!active) {
        [gDownTips removeAllIndexes];  // lifts may go to another session
        syncWakeDevices();
    }
    if (active) lookAgain("session-active");
}

static void probe(void) {
    gCoverKnown = true;  // one-shot snapshot
    readLocked();
    refreshKeybagLocked();
    refreshDisplayOff();
    io_service_t cover = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(COVER_SERVICE));
    if (cover) readBoolProperty(cover, CFSTR(COVER_ATTACH_KEY), &gCoverAttached);

    printf("piano-osk --probe\n");
    printf("  session: %s\n", atLoginWindow() ? "loginwindow" : "aqua");
    printf("  cover: %s %s=%d\n", cover ? "found" : "absent", COVER_ATTACH_KEY, gCoverAttached);
    if (cover) IOObjectRelease(cover);

    printf("  keyboard HID devices:\n");
    io_iterator_t it = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOHIDDevice"), &it) == KERN_SUCCESS) {
        for (io_service_t s; (s = IOIteratorNext(it));) {
            HidDevice info;
            bool hasKeyboard = false;
            inspectHidDevice(s, &info, &hasKeyboard);
            IOObjectRelease(s);
            addExternal(&info);
            if (!hasKeyboard) continue;
            printf("    reg=%#llx class=%s vid=%#06x pid=%#06x primary=%u/%u transport=%s product=\"%s\" external=%s points=%d typed=%d\n",
                   (unsigned long long)info.regId, info.ioClass, info.vendorId, info.productId, info.primaryUsagePage, info.primaryUsage,
                   info.transport[0] ? info.transport : "-", info.product[0] ? info.product : "-", info.letters ? "yes" : "no",
                   info.points, info.typed);
        }
        IOObjectRelease(it);
    }
    const OskFacts now = facts();
    uint64_t mode = 0;
    notify_get_state(gModeToken, &mode);
    unsigned unheard = 0;
    for (unsigned i = 0; i < gExternalCount; ++i) unheard += isUnheard(&gExternals[i]);
    printf("  external-keyboards: %u, and %u that point too and have not typed\n", externalKeyboards(), unheard);
    printf("  login-or-locked=%d display-off=%d lock-needs-input=%d switch-control=%d unlock-page=%d by-hand=%d\n",
           now.loginOrLocked, now.displayOff, now.lockNeedsInput, now.switchControl, unlockPage(), now.byHand);
    printf("  touch keyboard: %s, by the rules %s\n", modeName((enum OskMode)(mode & OSK_MODE_BITS)), modeName(osk_mode(now)));
}

int main(int argc, char **argv) {
    @autoreleasepool {
        bool doProbe = false;
        for (int i = 1; i < argc; ++i) {
            if (strcmp(argv[i], "--probe") == 0) doProbe = true;
            else if (strcmp(argv[i], "--stderr") == 0) gStderr = true;
            else {
                fprintf(stderr, "usage: piano-osk [--probe] [--stderr]\n");
                return 2;
            }
        }

        gLog = os_log_create("com.unixnu.piano", "osk");
        loadQuestions();
        openNotifications();

        if (doProbe) {
            probe();
            return 0;
        }

        gPort = IONotificationPortCreate(kIOMainPortDefault);
        if (!gPort) {
            note("IONotificationPortCreate failed");
            return 1;
        }
        IONotificationPortSetDispatchQueue(gPort, dispatch_get_main_queue());

        // Arm IOKit matching/termination watchers and drain initial iterators before reconciling.
        // Arm termination before first-match so a device removed during startup cannot be missed.
        if (IOServiceAddMatchingNotification(gPort, kIOTerminatedNotification,
                                             IOServiceMatching("IOHIDDevice"),
                                             hidTerminatedCallback, NULL, &gHidTermIter) == KERN_SUCCESS) {
            for (io_service_t s; (s = IOIteratorNext(gHidTermIter));) IOObjectRelease(s);
        }
        if (IOServiceAddMatchingNotification(gPort, kIOFirstMatchNotification,
                                             IOServiceMatching(COVER_SERVICE),
                                             coverMatchedCallback, NULL, &gCoverMatchIter) == KERN_SUCCESS) {
            drainCoverIterator(gCoverMatchIter, false);
        }
        if (IOServiceAddMatchingNotification(gPort, kIOFirstMatchNotification,
                                             IOServiceMatching(DISPLAY_SERVICE),
                                             displayMatchedCallback, NULL, &gDisplayMatchIter) == KERN_SUCCESS) {
            drainDisplayIterator(gDisplayMatchIter);
        }
        if (IOServiceAddMatchingNotification(gPort, kIOFirstMatchNotification,
                                             IOServiceMatching(ROOT_DOMAIN_SERVICE),
                                             rootDomainMatchedCallback, NULL, &gRootDomainMatchIter) == KERN_SUCCESS) {
            drainRootDomainIterator(gRootDomainMatchIter);
        }
        if (IOServiceAddMatchingNotification(gPort, kIOFirstMatchNotification,
                                             IOServiceMatching("IOHIDDevice"),
                                             hidMatchedCallback, NULL, &gHidMatchIter) == KERN_SUCCESS) {
            drainHidMatched(gHidMatchIter, false);
        }

        // The state after the observers, so that no change falls between the two.
        CFNotificationCenterAddObserver(CFNotificationCenterGetDistributedCenter(), NULL, lockCallback, SCREEN_LOCKED,
                                        NULL, CFNotificationSuspensionBehaviorDeliverImmediately);
        CFNotificationCenterAddObserver(CFNotificationCenterGetDistributedCenter(), NULL, lockCallback, SCREEN_UNLOCKED,
                                        NULL, CFNotificationSuspensionBehaviorDeliverImmediately);
        CFNotificationCenterAddObserver(CFNotificationCenterGetDarwinNotifyCenter(), NULL, keybagCallback, KEYBAG_LOCK_STATUS,
                                        NULL, CFNotificationSuspensionBehaviorDeliverImmediately);
        NSNotificationCenter *workspace = NSWorkspace.sharedWorkspace.notificationCenter;
        [workspace addObserverForName:NSWorkspaceDidWakeNotification object:nil queue:nil
                           usingBlock:^(NSNotification *n) { (void)n; lookAgain("wake"); }];
        [workspace addObserverForName:NSWorkspaceScreensDidSleepNotification object:nil queue:nil
                           usingBlock:^(NSNotification *n) { (void)n; setDisplayOff(true); }];
        [workspace addObserverForName:NSWorkspaceScreensDidWakeNotification object:nil queue:nil
                           usingBlock:^(NSNotification *n) { (void)n; setDisplayOff(false); }];
        if (!atLoginWindow()) {
            [workspace addObserverForName:NSWorkspaceSessionDidResignActiveNotification object:nil queue:nil
                               usingBlock:^(NSNotification *n) { (void)n; sessionActive(false); }];
            [workspace addObserverForName:NSWorkspaceSessionDidBecomeActiveNotification object:nil queue:nil
                               usingBlock:^(NSNotification *n) { (void)n; sessionActive(true); }];
        }
        readLocked();
        refreshKeybagLocked();
        refreshDisplayOff();

        removeOldMarks();
        gRunning = true;
        syncWakeDevices();
        note("started (session=%s cover=%s ext=%u locked=%d)", atLoginWindow() ? "loginwindow" : "aqua",
             !gCoverKnown ? "unknown" : gCoverAttached ? "attached" : "away", externalKeyboards(), gLocked);
        startPolicy();
        turnSystemKeyboardOffOnce();
        // The distributed center delivers on the main run loop, which also drains the main queue.
        CFRunLoopRun();
    }
    return 0;
}
