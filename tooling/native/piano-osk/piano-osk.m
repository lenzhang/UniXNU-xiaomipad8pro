// SPDX-License-Identifier: BSD-2-Clause-Patent
// piano-osk decides which on-screen keyboard there is, by the rules of OskPolicy.h: manual opening beside a physical keyboard,
// else PianoTouchKeyboard (automatic on the desktop, always at the top of the screen at the login window and on the lock screen),
// and the system's Accessibility Keyboard when PianoTouchKeyboard is not there or does not show within 5 s.
// From onepluspad-2pro-macos 99d7077f, fe3b8042 and 99d2b9a1, userland/osk/erhai-osk.m (NOTICE).
//
// A task of PianoHelper in the desktop session and at the login window (docs/startup-jobs.md), beside PianoTouchKeyboard. Event driven:
//   - PianoKeyboard's "piano-keyboard-attached" property (kIOMessageServicePropertyChange)
//   - IOHIDDevice arrival/termination: external typing keyboards and PianoTouchKeyboard's
//   - PianoTouchKeyboard's word that its window shows above the login window or lock screen
//   - Local user activity while dark, at the login window, or locked: native screen Tip Switches, magnetic cover /
//     external keyboard keys, touchpad / pointer motion and buttons, and (when dark) power/wake buttons and root-domain
//     user-active requests
//   - Power and the volume key beside it: at the login window and on the lock screen they ask for the system's keyboard,
//     and once more for PianoTouchKeyboard
//   - Universal Access's Assistive Control settings change, also posted when the user closes the keyboard
//   - The screen locking and unlocking
//   - At the login window alone, for its first 30 s, a look every 2 s (settle)
//   - Waking, and the session's turn after another user's
//   - While the system keyboard's switch is not as it should be, tries 2 s apart, later 5 s (tryAgain); none once it is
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
#import "ScreenshotKeys.h"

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
#define ASSISTIVE_DOMAIN CFSTR("com.apple.AssistiveControl")
#define LOGINWINDOW_DOMAIN CFSTR("com.apple.loginwindow")
// Posted to the distributed center by UAVirtualKeyboardSetEnabled (UniversalAccessCore) after it writes the setting,
// with the poster's pid in userInfo (libUAPreferences UAPreferencesSendNotification).
#define UA_DOMAIN CFSTR("com.apple.universalaccess")
#define UA_CHANGED CFSTR("UniversalAccessDomainAssistiveControlSettingsDidChangeNotification")

typedef Boolean (*UABoolGetFn)(void);
typedef void (*UAVirtualKeyboardSetFn)(Boolean enabled,
                                       Boolean dwell,
                                       Boolean startStopAssistiveControl,
                                       Boolean startStopDwell);
typedef int (*MKBGetDeviceLockStateFn)(CFDictionaryRef options);

typedef struct {
    bool ready;
    const char *library;
    UABoolGetFn isEnabled;
    UABoolGetFn isRunning;
    UAVirtualKeyboardSetFn setEnabled;
    UABoolGetFn switchControlEnabled;
    MKBGetDeviceLockStateFn deviceLockState;
    char error[160];
} UaBackend;

typedef struct {
    uint64_t regId;
    uint32_t vendorId;
    uint32_t productId;
    uint32_t primaryUsagePage;
    uint32_t primaryUsage;
    char ioClass[128];
    char transport[64];
    char product[128];
    char serial[16];
} ExternalKeyboard;

static os_log_t gLog;
static bool gStderr = false;
static bool gRunning = false;
static UaBackend gUa;
static OskSystem gSystem = {OSK_LEAVE, true};
// A switch that is not as it should be: tried again so many times, so far apart. After that a keyboard too many waits for the next
// event; the only way to type is tried on, less often, until it is there.
enum { kTries = 4, kTryAfter = 2, kLaterTryAfter = 5 };
static int gTries = 0;             // of the first ones, left
static bool gUnconfirmed = false;  // it is not, or nobody knows
static bool gTryDue = false;       // a try is on its way, never two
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
enum { kMaxExternalKeyboards = 32, kMaxWakeDevices = 64, kWakeReportBytes = 128 };
static ExternalKeyboard gExternals[kMaxExternalKeyboards];
static unsigned gExternalCount = 0;
static uint64_t gTouchDevice = 0;  // registry ID of PianoTouchKeyboard's HID device
static int gModeToken = NOTIFY_TOKEN_INVALID, gSeenToken = NOTIFY_TOKEN_INVALID;
static uint64_t gMode = 0, gSeen = 0;
static bool gWaiting = false, gSystemAsked = false;
static unsigned gWaitTurn = 0;
static bool gLocked = false;
static bool gKeybagLocked = true;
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

static bool loadUaBackend(void) {
    static const char *const kLibs[] = {
        "/System/Library/PrivateFrameworks/UniversalAccess.framework/Frameworks/UniversalAccessCore.framework/UniversalAccessCore",
        "/System/Library/PrivateFrameworks/UniversalAccess.framework/UniversalAccess",
        "/usr/lib/libUniversalAccess.dylib",
    };
    memset(&gUa, 0, sizeof(gUa));
    for (size_t i = 0; i < sizeof(kLibs) / sizeof(kLibs[0]); ++i) {
        void *handle = dlopen(kLibs[i], RTLD_LAZY | RTLD_LOCAL);
        if (!handle) continue;
        UABoolGetFn isEn = (UABoolGetFn)dlsym(handle, "UAVirtualKeyboardIsEnabled");
        UAVirtualKeyboardSetFn setEn = (UAVirtualKeyboardSetFn)dlsym(handle, "UAVirtualKeyboardSetEnabled");
        UABoolGetFn isRun = (UABoolGetFn)dlsym(handle, "_UniversalAccessAssistiveControlIsRunning");
        if (!isEn || !setEn) continue;
        gUa.ready = true;
        gUa.library = kLibs[i];
        gUa.isEnabled = isEn;
        gUa.isRunning = isRun ? isRun : isEn;
        gUa.setEnabled = setEn;
        gUa.switchControlEnabled = (UABoolGetFn)dlsym(handle, "UASwitchControlIsEnabled");
        void *mkb = dlopen("/System/Library/PrivateFrameworks/MobileKeyBag.framework/MobileKeyBag", RTLD_LAZY | RTLD_LOCAL);
        if (mkb) gUa.deviceLockState = (MKBGetDeviceLockStateFn)dlsym(mkb, "MKBGetDeviceLockState");
        return true;
    }
    snprintf(gUa.error, sizeof(gUa.error),
             "UniversalAccessCore symbols UAVirtualKeyboardIsEnabled/SetEnabled unavailable");
    return false;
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

static void hidInspectUsages(io_service_t service,
                             uint32_t *primaryPage,
                             uint32_t *primaryUsage,
                             bool *hasKeyboard) {
    *primaryPage = 0;
    *primaryUsage = 0;
    readUint32Property(service, CFSTR(kIOHIDPrimaryUsagePageKey), primaryPage);
    readUint32Property(service, CFSTR(kIOHIDPrimaryUsageKey), primaryUsage);
    if (!hasKeyboard) return;
    *hasKeyboard = (*primaryPage == kHIDPage_GenericDesktop && *primaryUsage == kHIDUsage_GD_Keyboard);
    if (*hasKeyboard) return;

    CFTypeRef pairs = IORegistryEntryCreateCFProperty(service, CFSTR(kIOHIDDeviceUsagePairsKey), kCFAllocatorDefault, 0);
    if (!pairs) return;
    if (CFGetTypeID(pairs) == CFArrayGetTypeID()) {
        CFArrayRef arr = (CFArrayRef)pairs;
        CFIndex count = CFArrayGetCount(arr);
        for (CFIndex i = 0; i < count; ++i) {
            CFTypeRef item = CFArrayGetValueAtIndex(arr, i);
            if (!item || CFGetTypeID(item) != CFDictionaryGetTypeID()) continue;
            CFDictionaryRef dict = (CFDictionaryRef)item;
            CFTypeRef p = CFDictionaryGetValue(dict, CFSTR(kIOHIDDeviceUsagePageKey));
            CFTypeRef u = CFDictionaryGetValue(dict, CFSTR(kIOHIDDeviceUsageKey));
            long pv = -1, uv = -1;
            if (p && u &&
                CFGetTypeID(p) == CFNumberGetTypeID() &&
                CFGetTypeID(u) == CFNumberGetTypeID() &&
                CFNumberGetValue((CFNumberRef)p, kCFNumberLongType, &pv) &&
                CFNumberGetValue((CFNumberRef)u, kCFNumberLongType, &uv) &&
                pv == kHIDPage_GenericDesktop && uv == kHIDUsage_GD_Keyboard) {
                *hasKeyboard = true;
                break;
            }
        }
    }
    CFRelease(pairs);
}

static void inspectHidDevice(io_service_t service, ExternalKeyboard *info, bool *hasUsage, bool *isExternal) {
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
    readStringProperty(service, CFSTR(kIOHIDSerialNumberKey), false, info->serial, sizeof(info->serial));
    hidInspectUsages(service, &info->primaryUsagePage, &info->primaryUsage, hasUsage);
    bool builtIn = false;
    readBoolProperty(service, CFSTR(kIOHIDBuiltInKey), &builtIn);
    *isExternal = osk_is_external_keyboard(builtIn, info->transport, info->product, info->vendorId, info->productId,
                                           info->primaryUsagePage, info->primaryUsage);
    if (!*isExternal) return;
    // Origin: onepluspad-2pro-macos 5a77dded, userland/osk/erhai-osk.m (NOTICE).
    CFTypeRef descriptor = IORegistryEntryCreateCFProperty(service, CFSTR(kIOHIDReportDescriptorKey), kCFAllocatorDefault, 0);
    *isExternal = descriptor && CFGetTypeID(descriptor) == CFDataGetTypeID() &&
                  osk_types_letters(CFDataGetBytePtr(descriptor), (size_t)CFDataGetLength(descriptor));
    if (descriptor) CFRelease(descriptor);
}

// The one of this login session.
static bool isTouchKeyboard(const ExternalKeyboard *info) {
    char user[16];
    snprintf(user, sizeof(user), "%u", getuid());
    return strcmp(info->product, TOUCH_KEYBOARD_PRODUCT) == 0 && strcmp(info->serial, user) == 0;
}

static bool addExternalKeyboard(const ExternalKeyboard *info) {
    for (unsigned i = 0; i < gExternalCount; ++i) {
        if (gExternals[i].regId == info->regId) return false;
    }
    if (gExternalCount >= kMaxExternalKeyboards) {
        note("external keyboard table full (%u), ignoring %#llx", gExternalCount, (unsigned long long)info->regId);
        return false;
    }
    gExternals[gExternalCount++] = *info;
    return true;
}

static bool removeExternalKeyboard(uint64_t regId, ExternalKeyboard *removed) {
    for (unsigned i = 0; i < gExternalCount; ++i) {
        if (gExternals[i].regId == regId) {
            if (removed) *removed = gExternals[i];
            gExternals[i] = gExternals[--gExternalCount];
            return true;
        }
    }
    return false;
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
    if (!gUa.deviceLockState) {
        gKeybagLocked = true;
        return;
    }
    const int state = gUa.deviceLockState(NULL);
    gKeybagLocked = (state != 0 && state != 3);
}

static OskFacts facts(void) {
    return (OskFacts){
        .switchControl = gUa.switchControlEnabled && gUa.switchControlEnabled(),
        .keyboard = gCoverAttached || gExternalCount > 0,
        .coverUnknown = !gCoverKnown,
        .loginOrLocked = gLocked || atLoginWindow(),
        .displayOff = gDisplayOff,
        .lockNeedsInput = atLoginWindow() || gKeybagLocked,
        .touchDevice = gTouchDevice != 0,
        .touchSeen = gMode != 0 && gSeen == gMode,
        .waiting = gWaiting,
        .systemAsked = gSystemAsked,
    };
}

static const char *stateName(enum OskState state) {
    return state == OSK_ON ? "on" : state == OSK_OFF ? "off" : "leave";
}

static const char *modeName(enum OskMode mode) {
    return mode == OSK_ALWAYS ? "always" : mode == OSK_AUTO ? "auto" : "manual";
}

static void reconcile(const char *trigger);

// 5 s, for PianoTouchKeyboard to start or to show, and for PianoKeyboard to report whether the cover is there.
// While dark, wait until display-on so the window is not timed behind a dark panel.
static void waitForAnswers(void) {
    const unsigned mine = ++gWaitTurn;
    if (gDisplayOff) {
        gWaiting = false;
        return;
    }
    gWaiting = true;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        if (mine != gWaitTurn) return;
        gWaiting = false;
        if (!gCoverKnown) {
            refreshCoverAttached();
            gCoverKnown = true;
        }
        if (gRunning) reconcile("waited");
    });
}

static void clearWaitIfAnswered(enum OskMode mode) {
    if (!gWaiting) return;
    const OskFacts now = facts();
    if (!now.coverUnknown &&
        (now.keyboard || (now.touchDevice && (mode != OSK_ALWAYS || now.touchSeen)))) {
        gWaiting = false;
        ++gWaitTurn;
    }
}

static void setMode(enum OskMode mode) {
    if (gMode && (gMode & OSK_MODE_BITS) == mode) {
        clearWaitIfAnswered(mode);
        return;
    }
    uint64_t stamp = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) & ~(uint64_t)OSK_MODE_BITS;
    if (!stamp || stamp <= (gMode & ~(uint64_t)OSK_MODE_BITS)) stamp = (gMode & ~(uint64_t)OSK_MODE_BITS) + 4;
    gMode = stamp | mode;
    char name[64];
    snprintf(name, sizeof(name), OSK_MODE_FORMAT, getuid());
    notify_set_state(gModeToken, gMode);
    notify_post(name);
    note("touch keyboard %s", modeName(mode));
    if (mode == OSK_ALWAYS && gTouchDevice) waitForAnswers();
    else clearWaitIfAnswered(mode);
}

// The user's own choice of clicking by resting the pointer.
static bool dwellEnabled(void) {
    return CFPreferencesGetAppBooleanValue(CFSTR("dwellEnabled"), UA_DOMAIN, NULL);
}

// Universal Access writes the keyboard's switch and, from the second argument, the user's setting for clicking by resting the
// pointer: it gets the value that is there. The other two start or stop Assistive Control for the two. It returns nothing: the
// switch is read afterwards.
static void setSystemKeyboard(bool on) { gUa.setEnabled(on, dwellEnabled(), true, true); }

// The switch and Assistive Control's process as they are, not as this process remembers them. False: the preferences' server did not answer.
static bool readSystemKeyboard(bool *on, bool *running) {
    const bool known = CFPreferencesAppSynchronize(UA_DOMAIN);
    *on = gUa.isEnabled();
    *running = gUa.isRunning ? gUa.isRunning() : *on;
    return known;
}

// True: the system's keyboard is as the rules want it.
static bool fitSystemKeyboard(const char *trigger) {
    const OskFacts now = facts();
    const enum OskState wanted = osk_target(now).system;
    bool before, beforeRunning, after, afterRunning;
    bool known = readSystemKeyboard(&before, &beforeRunning);
    if (osk_applied(&gSystem, wanted, known, before, beforeRunning)) return true;
    after = before;
    afterRunning = beforeRunning;
    const bool needWrite = (wanted == OSK_ON) ? !(before && beforeRunning) : (before || beforeRunning);
    if (needWrite) {
        setSystemKeyboard(wanted == OSK_ON);
        known = readSystemKeyboard(&after, &afterRunning);
    }
    const bool applied = osk_applied(&gSystem, wanted, known, after, afterRunning);
    note("trigger=%s keyboard=%d login-or-locked=%d display-off=%d lock-input=%d touch-keyboard=%d seen=%d waiting=%d asked=%d -> system keyboard %s, enabled=%d->%d running=%d->%d%s",
         trigger, now.keyboard, now.loginOrLocked, now.displayOff, now.lockNeedsInput, now.touchDevice, now.touchSeen, now.waiting, now.systemAsked,
         stateName(wanted), before, after, beforeRunning, afterRunning, applied ? "" : known ? ", not applied" : ", not known");
    return applied;
}

static void tryAgain(void) {
    if (gTryDue || !gUnconfirmed || (!gTries && gSystem.wanted != OSK_ON)) return;
    gTryDue = true;
    const int seconds = gTries ? kTryAfter : kLaterTryAfter;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, seconds * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        gTryDue = false;
        if (!gUnconfirmed) return;
        if (gTries) --gTries;
        gUnconfirmed = !fitSystemKeyboard("again");
        tryAgain();
    });
}

static void reconcile(const char *trigger) {
    if (gActive) setMode(osk_target(facts()).touch);
    if (!gUa.ready || !gActive) return;
    gTries = kTries;
    gUnconfirmed = !fitSystemKeyboard(trigger);
    tryAgain();
}

static void startPolicy(void) {
    const OskFacts initial = facts();
    if (!initial.displayOff && !initial.switchControl && !initial.keyboard &&
        (initial.coverUnknown || !initial.touchDevice)) {
        waitForAnswers();
    }
    reconcile("startup");
}

// universalaccessd clears the keyboard's switch about 8 s after the login window starts, or WindowServer does again, and does not
// always tell.
static void settle(int left) {
    if (!left) return;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        reconcile("settle");
        settle(left - 1);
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
    if (atLoginWindow()) {
        CFPropertyListRef enabled = CFPreferencesCopyAppValue(CFSTR("AccessibilityEnabled"), ASSISTIVE_DOMAIN);
        if (enabled) {
            CFRelease(enabled);
            CFPreferencesSetAppValue(CFSTR("AccessibilityEnabled"), NULL, ASSISTIVE_DOMAIN);
            CFPreferencesAppSynchronize(ASSISTIVE_DOMAIN);
        }
        CFPropertyListRef login = CFPreferencesCopyAppValue(CFSTR("accessibilitySettings"), LOGINWINDOW_DOMAIN);
        if (login) {
            CFRelease(login);
            CFPreferencesSetAppValue(CFSTR("accessibilitySettings"), NULL, LOGINWINDOW_DOMAIN);
            CFPreferencesAppSynchronize(LOGINWINDOW_DOMAIN);
        }
    }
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
        if (gRunning) reconcile("cover-terminated");
        return;
    }
    if (messageType == kIOMessageServicePropertyChange) {
        const bool prev = gCoverAttached;
        refreshCoverAttached();
        if (prev != gCoverAttached) {
            note("%s %s=%d", COVER_SERVICE, COVER_ATTACH_KEY, gCoverAttached ? 1 : 0);
        }
        if (gRunning) reconcile("cover-property");
    }
}

static void uaChangedCallback(CFNotificationCenterRef center, void *observer, CFNotificationName name,
                              const void *object, CFDictionaryRef userInfo) {
    (void)center;
    (void)observer;
    (void)name;
    (void)object;
    // Our own SHOW or HIDE is not a change by the user.
    CFNumberRef pid = userInfo ? CFDictionaryGetValue(userInfo, CFSTR("pid")) : NULL;
    int poster = 0;
    if (pid && CFGetTypeID(pid) == CFNumberGetTypeID() && CFNumberGetValue(pid, kCFNumberIntType, &poster) &&
        poster == getpid()) {
        return;
    }
    if (gRunning) reconcile("ua-changed");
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
    gSystemAsked = false;
    refreshKeybagLocked();
    syncWakeDevices();
    reconcile(gLocked ? "locked" : "unlocked");
}

static void screenshotKeysPressed(void) {
    if (!gRunning || !gActive || gDisplayOff) return;
    const OskFacts now = facts();
    if (!now.loginOrLocked || !now.lockNeedsInput) return;
    gSystemAsked = !gSystemAsked;
    reconcile("screenshot-keys");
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
    if (gRunning && prev != gKeybagLocked) reconcile("keybag");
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
    if (foundNew && notifyReconcile && gRunning) reconcile("cover-matched");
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
    if (off) {
        gSystemAsked = false;
        if (gWaiting) {
            gWaiting = false;
            ++gWaitTurn;
        }
    }
    refreshKeybagLocked();
    syncWakeDevices();
    if (gRunning) {
        if (!off) {
            const OskFacts now = facts();
            if (!now.switchControl && !now.keyboard && (now.coverUnknown || !now.touchDevice)) {
                waitForAnswers();
            }
        }
        reconcile(off ? "display-off" : "display-on");
    }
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

static void wakeHidValue(void *ctx, IOReturn result, void *sender, IOHIDValueRef value) {
    (void)ctx;
    (void)sender;
    if (result != kIOReturnSuccess || !gActive) return;
    IOHIDElementRef element = IOHIDValueGetElement(value);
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
}

// Keep keyboard, pointer and button HID devices closed during unlocked lit desktop use so normal typing and cursor
// movement incur zero callbacks. Open them only while dark, locked, or at the login window.
static void syncWakeDevices(void) {
    if (!wakeArmed()) {
        for (unsigned i = 0; i < kMaxWakeDevices; ++i) {
            if (!gWakeDevices[i].inUse) continue;
            closeWakeEntry(&gWakeDevices[i]);
            gWakeDevices[i].denied = false;
        }
        return;
    }
    int listenAccess = -1;
    for (unsigned i = 0; i < kMaxWakeDevices; ++i) {
        WakeHidEntry *entry = &gWakeDevices[i];
        if (!entry->inUse || entry->hid || entry->denied) continue;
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
        IOHIDDeviceRegisterInputValueCallback(hid, wakeHidValue, NULL);
        if (entry->isCoverMt)
            IOHIDDeviceRegisterInputReportCallback(hid, entry->report, sizeof(entry->report), wakeMtReport, NULL);
        IOHIDDeviceScheduleWithRunLoop(hid, CFRunLoopGetMain(), kCFRunLoopDefaultMode);
    }
}

static void addWakeDevice(io_service_t service, const ExternalKeyboard *info, enum OskWakeDevice kind) {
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
        ExternalKeyboard info;
        bool isExternal = false;
        inspectHidDevice(s, &info, NULL, &isExternal);
        const enum OskWakeDevice wakeKind =
            osk_wake_device(info.transport, info.product, TOUCH_KEYBOARD_PRODUCT, info.primaryUsagePage, info.primaryUsage);
        if (wakeKind == OSK_WAKE_SCREEN) {
            watchScreen(s, info.regId);
        } else if (wakeKind != OSK_WAKE_NONE && !isTouchKeyboard(&info)) {
            addWakeDevice(s, &info, wakeKind);
            wakeAdded = true;
        }
        IOObjectRelease(s);
        if (isTouchKeyboard(&info)) {
            gTouchDevice = info.regId;
            if (gWaiting && (gLocked || atLoginWindow())) waitForAnswers();
            changed = true;
        }
        if (isExternal && addExternalKeyboard(&info)) {
            note("external keyboard added: reg=%#llx class=%s vid=%#06x pid=%#06x primary=%u/%u transport=%s product=%s (total=%u)",
                 (unsigned long long)info.regId, info.ioClass, info.vendorId, info.productId,
                 info.primaryUsagePage, info.primaryUsage,
                 info.transport[0] ? info.transport : "-", info.product[0] ? info.product : "-", gExternalCount);
            changed = true;
        }
    }
    if (wakeAdded && gRunning) syncWakeDevices();
    if (changed && notifyReconcile && gRunning) reconcile("hid-added");
}

static void drainHidTerminated(io_iterator_t iterator, bool notifyReconcile) {
    bool changed = false;
    for (io_service_t s; (s = IOIteratorNext(iterator));) {
        uint64_t regId = 0;
        IORegistryEntryGetRegistryEntryID(s, &regId);
        IOObjectRelease(s);
        if (regId == gScreenId) stopWatchingScreen();
        removeWakeDevice(regId);
        if (regId == gTouchDevice) {
            gTouchDevice = 0;
            gWaiting = false;
            ++gWaitTurn;
            gMode = 0;  // the next one is asked anew
            changed = true;
        }
        ExternalKeyboard removed;
        if (removeExternalKeyboard(regId, &removed)) {
            note("external keyboard removed: reg=%#llx class=%s vid=%#06x pid=%#06x (total=%u)",
                 (unsigned long long)removed.regId, removed.ioClass, removed.vendorId, removed.productId, gExternalCount);
            changed = true;
        }
    }
    if (changed && notifyReconcile && gRunning) reconcile("hid-removed");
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
    note("%s: locked=%d display-off=%d cover=%d ext=%u", trigger, gLocked, gDisplayOff, gCoverAttached, gExternalCount);
    reconcile(trigger);
}

static void sessionActive(bool active) {
    gActive = active;
    if (!active) {
        [gDownTips removeAllIndexes];  // lifts may go to another session
        syncWakeDevices();
    }
    if (active) lookAgain("session-active");
    else gUnconfirmed = false;
}

static void probe(void) {
    gCoverKnown = true;  // one-shot snapshot
    notify_get_state(gModeToken, &gMode);
    notify_get_state(gSeenToken, &gSeen);
    readLocked();
    refreshKeybagLocked();
    refreshDisplayOff();
    io_service_t cover = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(COVER_SERVICE));
    if (cover) readBoolProperty(cover, CFSTR(COVER_ATTACH_KEY), &gCoverAttached);

    printf("piano-osk --probe\n");
    printf("  session: %s\n", atLoginWindow() ? "loginwindow" : "aqua");
    printf("  backend: %s\n", gUa.ready ? gUa.library : gUa.error);
    if (gUa.ready)
        printf("  system keyboard: enabled=%d running=%d switch-control=%d dwell=%d\n", gUa.isEnabled(),
               gUa.isRunning ? gUa.isRunning() : gUa.isEnabled(),
               gUa.switchControlEnabled && gUa.switchControlEnabled(), dwellEnabled());
    printf("  cover: %s %s=%d\n", cover ? "found" : "absent", COVER_ATTACH_KEY, gCoverAttached);
    if (cover) IOObjectRelease(cover);

    printf("  keyboard HID devices:\n");
    io_iterator_t it = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOHIDDevice"), &it) == KERN_SUCCESS) {
        for (io_service_t s; (s = IOIteratorNext(it));) {
            ExternalKeyboard info;
            bool hasUsage = false, isExternal = false;
            inspectHidDevice(s, &info, &hasUsage, &isExternal);
            IOObjectRelease(s);
            if (isExternal) addExternalKeyboard(&info);
            if (isTouchKeyboard(&info)) gTouchDevice = info.regId;
            if (!hasUsage) continue;
            printf("    reg=%#llx class=%s vid=%#06x pid=%#06x primary=%u/%u transport=%s product=\"%s\" external=%s\n",
                   (unsigned long long)info.regId, info.ioClass, info.vendorId, info.productId, info.primaryUsagePage, info.primaryUsage,
                   info.transport[0] ? info.transport : "-", info.product[0] ? info.product : "-", isExternal ? "yes" : "no");
        }
        IOObjectRelease(it);
    }
    const OskFacts now = facts();
    const OskTarget target = osk_target(now);
    printf("  external-keyboards: %u\n", gExternalCount);
    printf("  login-or-locked=%d display-off=%d lock-needs-input=%d touch-keyboard=%d seen=%d\n",
           now.loginOrLocked, now.displayOff, now.lockNeedsInput, now.touchDevice, now.touchSeen);
    printf("  target: touch=%s system=%s\n", modeName(target.touch), stateName(target.system));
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
        loadUaBackend();
        // Held for good: the state of a notification is gone with its last listener.
        char name[64];
        snprintf(name, sizeof(name), OSK_MODE_FORMAT, getuid());
        notify_register_check(name, &gModeToken);
        snprintf(name, sizeof(name), OSK_SEEN_FORMAT, getuid());
        notify_register_dispatch(name, &gSeenToken, dispatch_get_main_queue(), ^(int token) {
            notify_get_state(token, &gSeen);
            if (gRunning) reconcile("touch-keyboard-seen");
        });

        if (doProbe) {
            probe();
            return gUa.ready ? 0 : 1;
        }

        if (!gUa.ready) note("%s: PianoTouchKeyboard has no substitute", gUa.error);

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

        CFNotificationCenterAddObserver(CFNotificationCenterGetDistributedCenter(), NULL, uaChangedCallback, UA_CHANGED,
                                        NULL, CFNotificationSuspensionBehaviorDeliverImmediately);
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

        watchScreenshotKeys(^{ screenshotKeysPressed(); });

        removeOldMarks();
        gRunning = true;
        syncWakeDevices();
        note("started (session=%s cover=%s ext=%u touch-keyboard=%d locked=%d system-keyboard=%d)",
             atLoginWindow() ? "loginwindow" : "aqua", !gCoverKnown ? "unknown" : gCoverAttached ? "attached" : "away", gExternalCount, gTouchDevice != 0, gLocked, gUa.ready && gUa.isEnabled());
        startPolicy();
        if (atLoginWindow()) settle(15);
        // The distributed center delivers on the main run loop, which also drains the main queue.
        CFRunLoopRun();
    }
    return 0;
}
