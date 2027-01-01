// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
//
// piano-unlock-ctl — Command-line management tool & event-driven Aqua Lock Screen
// grace-period session watcher for Xiaomi Pad 8 Pro (piano) PIN & Pattern Unlock.
//
// Commands:
//   piano-unlock-ctl status
//   piano-unlock-ctl setup-pin <user> <pin> [--password-stdin] [--no-enable]
//   piano-unlock-ctl setup-pattern <user> <pattern> [--password-stdin] [--no-enable]
//   piano-unlock-ctl verify-pin <pin>
//   piano-unlock-ctl verify-pattern <pattern>
//   piano-unlock-ctl set-prefs [--default-mode pin|pattern] [--handedness left|center|right]
//                              [--hide-pattern 0|1] [--prefer-native-lock 0|1]
//   piano-unlock-ctl reset-lockout
//   piano-unlock-ctl enable-authdb [--keep-autologin]
//   piano-unlock-ctl disable-authdb [--enable-autologin [user]]
//   piano-unlock-ctl autologin <on|off> [user]
//   piano-unlock-ctl switch | lock
//   piano-unlock-ctl probe-plugin          (does PianoUnlock.bundle load on this kernel?)
//   piano-unlock-ctl watch-session
//
// Adapted from GuangYiDing/OPPO-Pad-Mini-macOS-Release opd-unlock-ctl.mm (see NOTICE).

#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOMessage.h>
#import <IOKit/pwr_mgt/IOPMLib.h>
#import <os/log.h>

#include <atomic>
#include <dlfcn.h>
#include <notify.h>
#include <pthread.h>
#include <readpassphrase.h>
#include <signal.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <iostream>
#include <string>
#include <vector>

#include "LockCover.h"
#include "PianoUnlockCore.h"
#include "PianoUnlockSystem.h"
#include "../piano-sleepd/SleepPolicy.h"

using namespace piano_unlock;
using namespace piano_unlock_sys;

// A notification that AppKit must not hold back (AquaLockGraceWatcher::listen).
@interface PianoNotificationTarget : NSObject
@property(copy) void (^what)(void);
- (void)tell:(NSNotification *)notification;
@end
@implementation PianoNotificationTarget
- (void)tell:(NSNotification *)notification {
    (void)notification;
    self.what();
}
@end

namespace {

void usage() {
    fprintf(stderr,
        "piano-unlock-ctl — Xiaomi Pad 8 Pro (piano) Liquid Glass PIN & Pattern Unlock CLI\n"
        "Usage:\n"
        "  piano-unlock-ctl status\n"
        "  piano-unlock-ctl setup-pin <user> <pin> [--password-stdin] [--no-enable]\n"
        "  piano-unlock-ctl setup-pattern <user> <pattern> [--password-stdin] [--no-enable]\n"
        "  piano-unlock-ctl verify-pin <pin>\n"
        "  piano-unlock-ctl verify-pattern <pattern>\n"
        "  piano-unlock-ctl set-prefs [--default-mode pin|pattern] [--handedness center|left|right]\n"
        "                             [--hide-pattern 0|1] [--prefer-native-lock 0|1]\n"
        "  piano-unlock-ctl reset-lockout\n"
        "  piano-unlock-ctl enable-authdb [--keep-autologin]\n"
        "  piano-unlock-ctl disable-authdb [--enable-autologin [user]]\n"
        "  piano-unlock-ctl autologin <on|off> [user]\n"
        "  piano-unlock-ctl switch | lock\n"
        "  piano-unlock-ctl watch-session\n"
        "  piano-unlock-ctl probe-plugin\n"
        "A PIN or pattern of - is read from the terminal, or from stdin after the password's line.\n");
}

// The PIN or pattern from the command line, or from the terminal or the next line of stdin for "-". What was on the command
// line is wiped at once: ps shows arguments to everyone.
std::string takeSecretArg(char *arg) {
    std::string secret = arg;
    secureZero(arg, secret.size());
    if (secret != "-") return secret;
    secret.clear();
    if (isatty(STDIN_FILENO)) {
        char buf[64] = {};
        if (readpassphrase("Enter PIN or pattern: ", buf, sizeof(buf), RPP_ECHO_OFF)) secret = buf;
        secureZero(buf, sizeof(buf));
    } else {
        (void)std::getline(std::cin, secret);
        while (!secret.empty() && secret.back() == '\r') secret.pop_back();
    }
    return secret;
}

bool readPasswordArg(int argc, char **argv, int startIdx, std::string &outPass) {
    for (int i = startIdx; i < argc; ++i) {
        if (std::strcmp(argv[i], "--password-stdin") == 0) {
            if (std::getline(std::cin, outPass)) {
                while (!outPass.empty() && (outPass.back() == '\r' || outPass.back() == '\n')) {
                    outPass.pop_back();
                }
                return !outPass.empty();
            }
            return false;
        }
    }
    if (isatty(STDIN_FILENO)) {
        fprintf(stderr, "Enter macOS login password: ");
        fflush(stderr);
        struct termios oldt = {}, newt = {};
        tcgetattr(STDIN_FILENO, &oldt);
        newt = oldt;
        newt.c_lflag &= ~static_cast<tcflag_t>(ECHO);
        tcsetattr(STDIN_FILENO, TCSANOW, &newt);
        bool ok = static_cast<bool>(std::getline(std::cin, outPass));
        tcsetattr(STDIN_FILENO, TCSANOW, &oldt);
        fprintf(stderr, "\n");
        return ok && !outPass.empty();
    }
    return false;
}

bool requireRoot(const char *cmd) {
    if (getuid() != 0) {
        fprintf(stderr, "FAIL: '%s' requires root (run with sudo)\n", cmd);
        return false;
    }
    return true;
}

#ifndef PIANO_WATCH_HOST_TEST   // tests/watch_session_host_test.mm plays these
bool readCurrentSessionState(bool &outOnConsole, bool &outScreenLocked) {
    outOnConsole = false;
    outScreenLocked = false;
    @autoreleasepool {
        NSDictionary *sess = CFBridgingRelease(CGSessionCopyCurrentDictionary());
        if (!sess) return false;
        id rawOn = sess[(__bridge NSString *)kCGSessionOnConsoleKey] ?: sess[@"kCGSSessionOnConsoleKey"];
        if (![rawOn isKindOfClass:[NSNumber class]]) return false;
        outOnConsole = [(NSNumber *)rawOn boolValue];
        id rawLocked = sess[@"CGSSessionScreenIsLocked"];
        if ([rawLocked isKindOfClass:[NSNumber class]]) {
            outScreenLocked = [(NSNumber *)rawLocked boolValue];
        } else {
            outScreenLocked = false;
        }
        return true;
    }
}

typedef void (*SACVoidFn)(void);

SACVoidFn resolveSacSymbol(const char *name) {
    static void *h = []() -> void * {
        void *p = dlopen("/System/Library/PrivateFrameworks/login.framework/Versions/A/login", RTLD_LAZY);
        if (!p) p = dlopen("/System/Library/PrivateFrameworks/login.framework/login", RTLD_LAZY);
        return p;
    }();
    return h ? reinterpret_cast<SACVoidFn>(dlsym(h, name)) : nullptr;
}

int invokeSwitchToLoginWindow() {
    bool onConsole = true;
    bool locked = false;
    if (readCurrentSessionState(onConsole, locked) && !onConsole) {
        printf("SKIP: already off-console (lock/login screen active)\n");
        return 0;
    }
    SACVoidFn fn = resolveSacSymbol("SACSwitchToLoginWindow");
    if (!fn) {
        fprintf(stderr, "FAIL: SACSwitchToLoginWindow unavailable\n");
        return 1;
    }
    fn();
    printf("OK: SACSwitchToLoginWindow invoked\n");
    return 0;
}

bool readPreferNativeLockPref() {
    @autoreleasepool {
        CFPreferencesAppSynchronize(CFSTR("com.unixnu.piano"));
        Boolean exists = false;
        Boolean val = CFPreferencesGetAppBooleanValue(CFSTR("preferNativeAquaLockScreen"),
                                                      CFSTR("com.unixnu.piano"),
                                                      &exists);
        return exists && (val != false);
    }
}
#endif

void writePreferNativeLockPref(bool preferNative) {
    @autoreleasepool {
        CFPreferencesSetAppValue(CFSTR("preferNativeAquaLockScreen"),
                                 preferNative ? kCFBooleanTrue : kCFBooleanFalse,
                                 CFSTR("com.unixnu.piano"));
        CFPreferencesAppSynchronize(CFSTR("com.unixnu.piano"));
    }
}

// -----------------------------------------------------------------------------
// Event-Driven Aqua Lock Screen Grace-Period Session Watcher (zero polling!)
//
// At a wake (W-553) AppKit told this process 1.5 s after the window server that the display is lit, and the switch takes 1.6 s more: for
// that long Apple's lock screen was the picture. So the display driver's own message starts the switch, and a cover, up since the display
// was dark, is the picture until our page is there (lockCover() in PianoUnlockCore.h).
// -----------------------------------------------------------------------------
class AquaLockGraceWatcher {
public:
    int run() {
        @autoreleasepool {
            [NSApplication sharedApplication];
            [NSApp setActivationPolicy:NSApplicationActivationPolicyProhibited];
            (void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);

            // 1. Watch Darwin notify state published by piano-unlockd (0 cost when unconfigured)
            (void)notify_register_dispatch(kNotifyStateName, &stateNotifyToken_, dispatch_get_main_queue(), ^(int tok) {
                uint64_t st = 0ULL;
                if (notify_get_state(tok, &st) == NOTIFY_STATUS_OK) {
                    this->authdbEnabled_ = (st != 0ULL);
                    this->hasKnownState_ = true;
                }
                if (!this->authdbEnabled_) {
                    this->cancelGraceTimer();
                    this->deferredUntilWake_ = false;
                    this->updateCover();
                }
            });
            refreshInitialAuthDbState();

            // 2. Watch MobileKeyBag lock_status transitions (fires when grace period expires)
            (void)notify_register_dispatch("com.apple.mobile.keybagd.lock_status",
                                           &keybagNotifyToken_,
                                           dispatch_get_main_queue(),
                                           ^(int) {
                if (!this->authdbEnabled_ || !this->sessionLocked_) return;
                this->evaluateLockedSession("keybag_lock_status");
            });

            // 3. Distributed screen lock / unlock notifications. AppKit holds these back from an application that is not active, and
            //    this one never is, unless they ask to be delivered at once.
            listen(@"com.apple.screenIsLocked", ^{ this->onScreenLocked(); });
            listen(@"com.apple.screenIsUnlocked", ^{ this->onScreenUnlocked(); });

            // 4. The display driver's power messages and the system's sleep, straight from the kernel
            watchPower();

            // 5. Workspace sleep / display wake / session notifications: late after a wake, and the only ones without the driver's
            NSNotificationCenter *wnc = [[NSWorkspace sharedWorkspace] notificationCenter];
            [wnc addObserverForName:NSWorkspaceWillSleepNotification
                             object:nil
                              queue:[NSOperationQueue mainQueue]
                         usingBlock:^(NSNotification * _Nonnull) {
                this->holdForSleep();
            }];
            [wnc addObserverForName:NSWorkspaceScreensDidSleepNotification
                             object:nil
                              queue:[NSOperationQueue mainQueue]
                         usingBlock:^(NSNotification * _Nonnull) {
                this->displaySleeping_ = true;
            }];
            [wnc addObserverForName:NSWorkspaceScreensDidWakeNotification
                             object:nil
                              queue:[NSOperationQueue mainQueue]
                         usingBlock:^(NSNotification * _Nonnull) {
                this->displaySleeping_ = false;
                this->sleepHoldArmed_ = false;
                if (this->deferredUntilWake_ || this->sessionLocked_) {
                    this->evaluateLockedSession("screens_did_wake");
                }
            }];
            [wnc addObserverForName:NSWorkspaceDidWakeNotification
                             object:nil
                              queue:[NSOperationQueue mainQueue]
                         usingBlock:^(NSNotification * _Nonnull) {
                this->sleepHoldArmed_ = false;
                this->displaySleeping_ = CGDisplayIsAsleep(CGMainDisplayID()) ? true : false;
                if (!this->displaySleeping_ && (this->deferredUntilWake_ || this->sessionLocked_)) {
                    this->evaluateLockedSession("system_did_wake");
                }
            }];
            [wnc addObserverForName:NSWorkspaceSessionDidResignActiveNotification
                             object:nil
                              queue:[NSOperationQueue mainQueue]
                         usingBlock:^(NSNotification * _Nonnull) {
                this->onSessionAway();
            }];
            [wnc addObserverForName:NSWorkspaceSessionDidBecomeActiveNotification
                             object:nil
                              queue:[NSOperationQueue mainQueue]
                         usingBlock:^(NSNotification * _Nonnull) {
                this->onSessionBack();
            }];

            [NSApp run];
        }
        return 0;
    }

    // ---- What happens. All of it on the main thread; the host test calls these. ----

    void onScreenLocked() {
        if (!hasKnownState_) refreshInitialAuthDbState();
        sessionLocked_ = true;
        switchedThisCycle_ = false;
        lockedSinceSec_ = continuousSec();
        if (!authdbEnabled_) return;
        evaluateLockedSession("screen_is_locked");
        updateCover();
        letSleep(false);
    }

    void onScreenUnlocked() {
        sessionLocked_ = false;
        switchedThisCycle_ = false;
        deferredUntilWake_ = false;
        sleepHoldArmed_ = false;
        coverGaveUp_ = false;
        cancelGraceTimer();
        updateCover();
    }

    // The built-in display's power, from its driver: off before the panel goes dark, on as the backlight is let on.
    void onDisplay(bool lit) {
        if (displayKnown_ && lit == displayLit_) return;
        displayKnown_ = true;
        displayLit_ = lit;
        ++displayChanges_;
        if (!lit) {
            if (sessionLocked_) evaluateLockedSession("display_dark");
            updateCover();
            letSleep(false);
            return;
        }
        const uint64_t start = uptimeNs();
        sleepAnnounced_ = false;
        sleepHoldArmed_ = false;
        displaySleeping_ = false;
        updateCover();   // the desktop or our page, before any question that another process answers
        if (!sessionLocked_) return;
        os_log(OS_LOG_DEFAULT, "[piano-unlock-session] display lit: cover=%{public}s %llu s after the lock", coverName(),
               (unsigned long long)lockedElapsedSec());
        if (cover_ != LockCover::None) limitCover();
        evaluateLockedSession("display_lit", true);
        os_log(OS_LOG_DEFAULT, "[piano-unlock-session] display lit: decided in %llu ms", (unsigned long long)((uptimeNs() - start) / 1000000ULL));
    }

    // The system goes to sleep: true when it may at once. Else letSleep() says so later.
    bool onWillSleep() {
        holdForSleep();
        sleepAnnounced_ = true;
        if (sessionLocked_) evaluateLockedSession("will_sleep");
        updateCover();
        return !displayKnown_ || !authdbEnabled_ || readPreferNativeLockPref() || (sessionLocked_ && !displayLit_);
    }

    void onSleepCalledOff() {
        sleepAnnounced_ = false;
        sleepHoldArmed_ = false;
        updateCover();
    }

    // The system is awake again, the display not yet lit: our page on the cover in time, when the grace period ended in the sleep.
    void onPoweredOn() { updateCover(); }

    void onSessionAway() {
        // Already switched off-console to loginwindow
        cancelGraceTimer();
        deferredUntilWake_ = false;
        offConsole_ = true;
        updateCover();
    }

    void onSessionBack() {
        switchedThisCycle_ = false;
        deferredUntilWake_ = false;
        offConsole_ = false;
        bool onCon = true, locked = false;
        if (readCurrentSessionState(onCon, locked) && onCon && !locked) {
            sessionLocked_ = false;
            coverGaveUp_ = false;
            cancelGraceTimer();
        }
        updateCover();
    }

private:
    static uint64_t uptimeNs() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
    static uint64_t monotonicSec() { return uptimeNs() / 1000000000ULL; }
    // Goes on in the sleep, as the grace period does.
    static uint64_t continuousSec() { return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 1000000000ULL; }

    uint64_t lockedElapsedSec() const {
        const uint64_t now = continuousSec();
        return now >= lockedSinceSec_ ? now - lockedSinceSec_ : 0ULL;
    }

    const char *coverName() const {
        return cover_ == LockCover::Page ? "page" : cover_ == LockCover::Black ? "black" : "none";
    }

    static void listen(NSString *name, void (^what)(void)) {
        static NSMutableArray *kept = [NSMutableArray new];
        PianoNotificationTarget *target = [PianoNotificationTarget new];
        target.what = what;
        [kept addObject:target];
        [NSDistributedNotificationCenter.defaultCenter addObserver:target
                                                          selector:@selector(tell:)
                                                              name:name
                                                            object:nil
                                                suspensionBehavior:NSNotificationSuspensionBehaviorDeliverImmediately];
    }

    void refreshInitialAuthDbState() {
        if (stateNotifyToken_ != NOTIFY_TOKEN_INVALID) {
            uint64_t st = 0ULL;
            if (notify_get_state(stateNotifyToken_, &st) == NOTIFY_STATUS_OK && st != 0ULL) {
                authdbEnabled_ = true;
                hasKnownState_ = true;
                return;
            }
        }
        std::string resp;
        if (piano_unlock_client::rpc("{\"cmd\":\"status\"}", resp, 2)) {
            bool en = false;
            if (json_detail::findJsonBool(resp, "authdbEnabled", en)) {
                authdbEnabled_ = en;
                hasKnownState_ = true;
            }
        }
    }

    // ---- The kernel's messages, on a queue of their own: the guard below has to work when the main thread does not ----

    static bool isLit(io_service_t service) {
        CFTypeRef value = IORegistryEntryCreateCFProperty(service, CFSTR("piano-display-power"), kCFAllocatorDefault, 0);
        const bool lit = !value || !CFEqual(value, kCFBooleanFalse);
        if (value) CFRelease(value);
        return lit;
    }

    // As piano-sleepd finds it: not an external display's, and one that sends the messages.
    static io_service_t builtinDisplay() {
        io_iterator_t all = IO_OBJECT_NULL;
        if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("NativeGopDisplay"), &all) != kIOReturnSuccess)
            return IO_OBJECT_NULL;
        io_service_t found = IO_OBJECT_NULL, service;
        while ((service = IOIteratorNext(all)) != IO_OBJECT_NULL) {
            NSString *role = CFBridgingRelease(IORegistryEntryCreateCFProperty(service, CFSTR("NativeGopDisplayRole"), kCFAllocatorDefault, 0));
            NSNumber *tells = CFBridgingRelease(
                IORegistryEntryCreateCFProperty(service, CFSTR("piano-display-power-messages"), kCFAllocatorDefault, 0));
            const bool external = [role isKindOfClass:[NSString class]] && piano_sleep_is_external_gop_role(role.UTF8String);
            if (!found && !external && [tells isKindOfClass:[NSNumber class]] && tells.boolValue) found = service;
            else IOObjectRelease(service);
        }
        IOObjectRelease(all);
        return found;
    }

    void watchPower() {
        powerQueue_ = dispatch_queue_create("com.unixnu.piano.unlock.power",
                                            dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
        IONotificationPortRef port = IONotificationPortCreate(kIOMainPortDefault);
        IONotificationPortSetDispatchQueue(port, powerQueue_);
        display_ = builtinDisplay();
        io_object_t interest = IO_OBJECT_NULL;
        const bool lit = display_ && isLit(display_);
        litOnPowerQueue_ = lit;
        if (!display_ || IOServiceAddInterestNotification(port, display_, kIOGeneralInterest, displayMessage, this, &interest) != kIOReturnSuccess) {
            os_log_error(OS_LOG_DEFAULT, "[piano-unlock-session] no power messages from the display: no cover at a wake");
            return;
        }
        onDisplay(lit);
        dispatch_async(powerQueue_, ^{ displayMessage(this, this->display_, kIOMessageServicePropertyChange, nullptr); });   // a change since
        IONotificationPortRef rootPort = nullptr;
        io_object_t root = IO_OBJECT_NULL;
        powerConnect_ = IORegisterForSystemPower(this, &rootPort, sleepMessage, &root);
        if (powerConnect_) IONotificationPortSetDispatchQueue(rootPort, powerQueue_);
    }

    static void displayMessage(void *self, io_service_t service, natural_t type, void *) {
        if (type != kIOMessageServicePropertyChange) return;
        auto *watcher = static_cast<AquaLockGraceWatcher *>(self);
        const bool lit = isLit(service);
        if (lit == watcher->litOnPowerQueue_) return;
        watcher->litOnPowerQueue_ = lit;
        const unsigned change = ++watcher->changesOnPowerQueue_;
        dispatch_async(dispatch_get_main_queue(), ^{ watcher->onDisplay(lit); });
        if (!lit) return;
        // The main thread takes the cover away. When it hangs, the cover goes with the process, and PianoHelper starts that again.
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, static_cast<int64_t>(kLockCoverGuardMs * NSEC_PER_MSEC)), watcher->powerQueue_, ^{
            if (change != watcher->changesOnPowerQueue_ || !watcher->coverUp_.load()) return;
            os_log_fault(OS_LOG_DEFAULT, "[piano-unlock-session] the cover is still there %llu ms after the display was lit: ending",
                         (unsigned long long)kLockCoverGuardMs);
            _exit(1);
        });
    }

    static void sleepMessage(void *self, io_service_t, natural_t type, void *argument) {
        auto *watcher = static_cast<AquaLockGraceWatcher *>(self);
        const long answer = reinterpret_cast<long>(argument);
        switch (type) {
            case kIOMessageCanSystemSleep:
                IOAllowPowerChange(watcher->powerConnect_, answer);
                break;
            case kIOMessageSystemWillSleep: {
                dispatch_async(dispatch_get_main_queue(), ^{
                    watcher->sleepAnswer_ = answer;
                    watcher->sleepWaits_ = true;
                    watcher->letSleep(watcher->onWillSleep());
                    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, static_cast<int64_t>(kLockCoverSleepWaitMs * NSEC_PER_MSEC)),
                                   dispatch_get_main_queue(), ^{
                        if (watcher->sleepAnswer_ == answer) watcher->letSleep(true);
                    });
                });
                break;
            }
            case kIOMessageSystemWillNotSleep:
                dispatch_async(dispatch_get_main_queue(), ^{ watcher->onSleepCalledOff(); });
                break;
            case kIOMessageSystemWillPowerOn:
            case kIOMessageSystemHasPoweredOn:
                dispatch_async(dispatch_get_main_queue(), ^{ watcher->onPoweredOn(); });
                break;
            default:
                break;
        }
    }

    // A system sleep that waits for the cover goes on once the session is locked and the display dark, or NOW.
    void letSleep(bool now) {
        if (!sleepWaits_ || (!now && (!sessionLocked_ || displayLit_))) return;
        sleepWaits_ = false;
        IOAllowPowerChange(powerConnect_, sleepAnswer_);
    }

    void holdForSleep() {
        sleepAnnouncedUptimeSec_ = monotonicSec();
        sleepHoldArmed_ = true;
    }

    // ---- The cover ----

    void updateCover() {
        LockGraceInput in = lastRead_;
        in.authdbEnabled       = authdbEnabled_;
        in.sessionScreenLocked = sessionLocked_;
        in.onConsole           = !offConsole_ || switching_;   // it stands until the login window is there
        in.displayAsleep       = !displayLit_;
        in.lockedElapsedSec    = lockedElapsedSec();
        const LockCover want = displayKnown_ && !coverGaveUp_ ? lockCover(in, sleepAnnounced_, cover_) : LockCover::None;
        if (want == cover_) return;
        const LockCover before = cover_;
        // Without App Nap from here on: it has to hear of the wake at once
        if (want != LockCover::None && !activity_)
            activity_ = [NSProcessInfo.processInfo beginActivityWithOptions:NSActivityUserInitiatedAllowingIdleSystemSleep
                                                                     reason:@"the lock screen's cover"];
        cover_ = coverWindow_.show(want) ? want : LockCover::None;
        if (cover_ != want) coverGaveUp_ = true;
        coverUp_.store(cover_ != LockCover::None);
        if (cover_ == LockCover::None && activity_) {
            [NSProcessInfo.processInfo endActivity:activity_];
            activity_ = nil;
        }
        if (cover_ != before) os_log(OS_LOG_DEFAULT, "[piano-unlock-session] cover=%{public}s", coverName());
    }

    void limitCover() {
        const unsigned change = displayChanges_;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, static_cast<int64_t>(kLockCoverLimitMs * NSEC_PER_MSEC)), dispatch_get_main_queue(), ^{
            if (change != this->displayChanges_ || this->cover_ == LockCover::None) return;
            os_log_error(OS_LOG_DEFAULT, "[piano-unlock-session] our page did not come in %llu ms: Apple's lock screen",
                         (unsigned long long)kLockCoverLimitMs);
            this->coverGaveUp_ = true;
            this->updateCover();
        });
    }

    // ---- The grace period and the switch ----

    void cancelGraceTimer() {
        if (graceTimer_) {
            dispatch_source_cancel(graceTimer_);
            graceTimer_ = nullptr;
        }
    }

    void armGraceTimer(uint64_t waitSec) {
        cancelGraceTimer();
        if (waitSec == 0ULL) waitSec = 1ULL;
        dispatch_source_t t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
        if (!t) return;
        dispatch_source_set_timer(t,
                                  dispatch_walltime(nullptr, static_cast<int64_t>(waitSec) * static_cast<int64_t>(NSEC_PER_SEC)),
                                  DISPATCH_TIME_FOREVER,
                                  100ULL * NSEC_PER_MSEC);
        dispatch_source_set_event_handler(t, ^{
            this->cancelGraceTimer();
            if (this->sessionLocked_) {
                this->evaluateLockedSession("grace_timer_expired");
            }
        });
        graceTimer_ = t;
        dispatch_resume(t);
    }

    // LIT: the display's driver has just said so, and the window server may not know it yet.
    void evaluateLockedSession(const char *reason, bool lit = false) {
        if (!authdbEnabled_ || !sessionLocked_ || switchedThisCycle_) return;

        bool onConsole = true;
        bool screenLocked = true;
        if (readCurrentSessionState(onConsole, screenLocked)) {
            if (!onConsole) {
                cancelGraceTimer();
                deferredUntilWake_ = false;
                return;
            }
            if (!screenLocked) {
                onScreenUnlocked();
                return;
            }
        }

        const uint64_t nowSec = monotonicSec();
        const bool sleepHoldNow = sleepHoldArmed_ && (nowSec >= sleepAnnouncedUptimeSec_) &&
                                  ((nowSec - sleepAnnouncedUptimeSec_) < 60ULL);
        const bool panelDark = !lit && ((displayKnown_ && !displayLit_) || displaySleeping_ || sleepHoldNow ||
                                        (CGDisplayIsAsleep(CGMainDisplayID()) != 0));

        bool askForPass = true;
        uint64_t graceSec = 0ULL;
        readScreensaverPasswordPolicy(askForPass, graceSec);

        LockGraceInput in;
        in.authdbEnabled             = authdbEnabled_;
        in.preferNativeAqua          = readPreferNativeLockPref();
        in.onConsole                 = onConsole;
        in.sessionScreenLocked       = screenLocked;
        in.displayAsleep             = panelDark;
        in.keybagState               = readKeybagLockState();
        in.screensaverAskForPassword = askForPass;
        in.gracePeriodSec            = graceSec;
        in.lockedElapsedSec          = lockedElapsedSec();
        lastRead_ = in;

        const LockGraceDecision dec = evaluateLockGrace(in);
        switch (dec.action) {
            case LockGraceAction::Noop:
                cancelGraceTimer();
                deferredUntilWake_ = false;
                break;
            case LockGraceAction::WaitGraceTimer:
                deferredUntilWake_ = false;
                armGraceTimer(dec.remainingSec);
                break;
            case LockGraceAction::DeferUntilDisplayWake:
                cancelGraceTimer();
                deferredUntilWake_ = true;
                break;
            case LockGraceAction::SwitchToLoginWindow:
                cancelGraceTimer();
                deferredUntilWake_ = false;
                switchedThisCycle_ = true;
                os_log(OS_LOG_DEFAULT, "[piano-unlock-session] Switching to PianoUnlock loginwindow (reason=%{public}s)", reason);
                switchToLoginWindow();
                break;
        }
        updateCover();
    }

    // Beside the main thread, which has the cover's limit to keep: the call returns when the login window is there.
    void switchToLoginWindow() {
        switching_ = true;
        const uint64_t start = uptimeNs();
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
            (void)invokeSwitchToLoginWindow();
            const uint64_t ms = (uptimeNs() - start) / 1000000ULL;
            dispatch_async(dispatch_get_main_queue(), ^{
                os_log(OS_LOG_DEFAULT, "[piano-unlock-session] the switch took %llu ms", (unsigned long long)ms);
                this->switching_ = false;
                bool onConsole = true, locked = true;
                if (readCurrentSessionState(onConsole, locked) && !onConsole) this->offConsole_ = true;
                this->updateCover();
            });
        });
    }

    int               stateNotifyToken_        = NOTIFY_TOKEN_INVALID;
    int               keybagNotifyToken_       = NOTIFY_TOKEN_INVALID;
    dispatch_source_t graceTimer_              = nullptr;
    bool              hasKnownState_           = false;
    bool              authdbEnabled_           = false;
    bool              sessionLocked_           = false;
    bool              switchedThisCycle_       = false;
    bool              deferredUntilWake_       = false;
    bool              displaySleeping_         = false;
    bool              sleepHoldArmed_          = false;
    uint64_t          lockedSinceSec_          = 0ULL;
    uint64_t          sleepAnnouncedUptimeSec_ = 0ULL;

    LockGraceInput    lastRead_;                       // what evaluateLockedSession() last learned from other processes
    LockCoverWindow   coverWindow_;
    LockCover         cover_                   = LockCover::None;
    bool              coverGaveUp_             = false;   // not again before the next unlock
    bool              displayKnown_            = false;
    bool              displayLit_              = true;
    unsigned          displayChanges_          = 0;
    bool              sleepAnnounced_          = false;   // until the display is lit again, through every wake that leaves it dark
    bool              offConsole_              = false;
    bool              switching_               = false;
    bool              sleepWaits_              = false;
    long              sleepAnswer_             = 0;
    id __strong       activity_                = nil;
    io_connect_t      powerConnect_            = IO_OBJECT_NULL;
    io_service_t      display_                 = IO_OBJECT_NULL;

    dispatch_queue_t  powerQueue_              = nullptr;
    bool              litOnPowerQueue_         = true;    // these two belong to that queue
    unsigned          changesOnPowerQueue_     = 0;
    std::atomic<bool> coverUp_{false};
};

} // namespace

int main(int argc, char **argv) {
    if (argc < 2) {
        usage();
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    std::string cmd = argv[1];

    if (cmd == "probe-plugin") {
        // Never returns to a loaded SwiftUI: the answer is the exit status.
        void *h = dlopen(argc > 2 ? argv[2] : kPluginProgram, RTLD_NOW | RTLD_LOCAL);
        const bool ok = h && dlsym(h, "AuthorizationPluginCreate");
        if (!ok) fprintf(stderr, "FAIL: %s\n", dlerror() ?: "no AuthorizationPluginCreate");
        fflush(stderr);
        _exit(ok ? 0 : 1);
    }

    if (cmd == "watch-session") {
        if (getuid() == 0) return 0; // Only runs in user Aqua sessions
        AquaLockGraceWatcher watcher;
        return watcher.run();
    }

    if (cmd == "switch" || cmd == "lock") {
        return invokeSwitchToLoginWindow();
    }

    if (cmd == "status") {
        if (getuid() != 0) {
            std::string resp;
            if (piano_unlock_client::rpc("{\"cmd\":\"status\"}", resp, 4)) {
                printf("%s", resp.c_str());
                if (resp.empty() || resp.back() != '\n') printf("\n");
                return 0;
            }
            if (!requireRoot("status (daemon offline)")) return 1;
        }
        VaultEnvelope env;
        const bool vaultExists = (access(kVaultPath, F_OK) == 0);
        const bool vaultOk = vaultExists && loadVault(env);
        const LockoutState lst = loadLockout();
        const LockoutDecision dec = evaluateLockout(lst, static_cast<int64_t>(std::time(nullptr)));
        DisplayAlignState dst;
        const bool dstPresent = loadDisplayState(dst);
        const std::string user = (vaultOk && !env.username.empty()) ? env.username : defaultConsoleUsername();
        printf("{\n"
               "  \"authdbEnabled\": %s,\n"
               "  \"autoLoginEnabled\": %s,\n"
               "  \"devAutoLoginBootArg\": %s,\n"
               "  \"bootAutoLoginDone\": %s,\n"
               "  \"vaultPresent\": %s,\n"
               "  \"vaultCorrupt\": %s,\n"
               "  \"username\": \"%s\",\n"
               "  \"pinEnabled\": %s,\n"
               "  \"pinLength\": %u,\n"
               "  \"patternEnabled\": %s,\n"
               "  \"defaultMode\": \"%s\",\n"
               "  \"handedness\": \"%s\",\n"
               "  \"hidePattern\": %s,\n"
               "  \"failCount\": %u,\n"
               "  \"cooldownRemaining\": %u,\n"
               "  \"triesUntilNextLock\": %u,\n"
               "  \"forceNativePassword\": %s,\n"
               "  \"displayStatePresent\": %s,\n"
               "  \"displayRotationDeg\": %u,\n"
               "  \"displayScaleMilli\": %u\n"
               "}\n",
               isAuthDbEnabled() ? "true" : "false",
               isAutoLoginEnabled() ? "true" : "false",
               isDevAutoLoginBootArgEnabled() ? "true" : "false",
               hasBootAutoLoginMarker() ? "true" : "false",
               vaultOk ? "true" : "false",
               (vaultExists && !vaultOk) ? "true" : "false",
               user.c_str(),
               (vaultOk && env.pinSlot.enabled) ? "true" : "false",
               (vaultOk && env.pinSlot.enabled) ? env.pinSlot.pinLength : 4u,
               (vaultOk && env.patternSlot.enabled) ? "true" : "false",
               vaultOk ? env.defaultMode.c_str() : "pin",
               vaultOk ? env.handedness.c_str() : "center",
               (vaultOk && env.hidePattern) ? "true" : "false",
               dec.failCount, dec.cooldownRemaining, dec.triesUntilNextLock,
               dec.forceNativePassword ? "true" : "false",
               dstPresent ? "true" : "false",
               dstPresent ? dst.rotationDeg : 0u,
               dstPresent ? dst.scaleMilli : kPianoDefaultScaleMilli);
        return 0;
    }

    if (cmd == "setup-pin" || cmd == "setup-pattern") {
        if (!requireRoot(cmd.c_str())) return 1;
        if (argc < 4) { usage(); return 2; }
        std::string user = argv[2];
        bool autoEnable = true;
        for (int i = 4; i < argc; ++i) {
            if (std::strcmp(argv[i], "--no-enable") == 0) autoEnable = false;
        }
        std::string pass;
        const bool havePass = readPasswordArg(argc, argv, 4, pass);   // the first line of stdin, before the secret's
        std::string rawSecret = takeSecretArg(argv[3]);
        if (!havePass) {
            secureZeroString(rawSecret);
            fprintf(stderr, "FAIL: macOS login password required (--password-stdin or interactive TTY)\n");
            return 1;
        }
        if (!verifyMacOSPassword(user, pass)) {
            secureZeroString(pass);
            secureZeroString(rawSecret);
            fprintf(stderr, "FAIL: OpenDirectory rejected password for user '%s'\n", user.c_str());
            return 1;
        }
        std::string hwUuid = getHardwareUuid();
        if (hwUuid.empty()) {
            secureZeroString(pass);
            secureZeroString(rawSecret);
            fprintf(stderr, "FAIL: could not read IOPlatformUUID\n");
            return 1;
        }
        VaultEnvelope env;
        if (!loadVault(env)) env = VaultEnvelope{};
        setVaultUser(env, user);

        uint8_t salt[kSaltLen], iv[kIvLen];
        if (!randomBytes(salt, sizeof(salt)) || !randomBytes(iv, sizeof(iv))) {
            secureZeroString(pass);
            secureZeroString(rawSecret);
            fprintf(stderr, "FAIL: CSPRNG failed\n");
            return 1;
        }

        bool ok = false;
        if (cmd == "setup-pin") {
            std::string norm;
            if (!normalizePin(rawSecret, norm)) {
                secureZeroString(pass);
                secureZeroString(rawSecret);
                fprintf(stderr, "FAIL: PIN must be 4-8 digits\n");
                return 1;
            }
            ok = encryptSlot(norm, pass, user, hwUuid, "pin", salt, iv, kDefaultPbkdf2Iters, env.pinSlot);
            env.pinSlot.pinLength = static_cast<uint32_t>(norm.size());
            if (!env.patternSlot.enabled) env.defaultMode = "pin";
            secureZeroString(norm);
        } else {
            std::vector<uint8_t> rawNodes, normNodes;
            if (!parsePatternString(rawSecret, rawNodes) || !normalizePattern(rawNodes, normNodes)) {
                secureZeroString(pass);
                secureZeroString(rawSecret);
                fprintf(stderr, "FAIL: pattern must contain >=4 unique 3x3 nodes (0..8)\n");
                return 1;
            }
            std::string canonical = patternToCanonicalString(normNodes);
            if (newPatternShowsFirst(env)) env.defaultMode = "pattern";
            ok = encryptSlot(canonical, pass, user, hwUuid, "pattern", salt, iv, kDefaultPbkdf2Iters, env.patternSlot);
            secureZeroString(canonical);
        }
        secureZeroString(pass);
        secureZeroString(rawSecret);

        if (!ok || !saveVault(env)) {
            fprintf(stderr, "FAIL: failed to save encrypted vault\n");
            return 1;
        }
        LockoutState lst = loadLockout();
        recordSuccessfulAuth(lst, static_cast<int64_t>(std::time(nullptr)));
        saveLockout(lst);

        (void)notify_post(kChangedNotifyName);
        if (autoEnable && access(kPluginBundle, R_OK) == 0) {
            std::string err;
            if (!enableAuthDb(err)) {
                fprintf(stderr, "WARN: vault saved, but enable-authdb failed: %s\n", err.c_str());
            }
        }
        printf("PASS: %s configured for user '%s' (0600 root:wheel, PBKDF2=%u iters, AES-256-GCM, authdb=%s)\n",
               cmd.c_str(), user.c_str(), kDefaultPbkdf2Iters, isAuthDbEnabled() ? "enabled" : "disabled");
        return 0;
    }

    if (cmd == "verify-pin" || cmd == "verify-pattern") {
        if (!requireRoot(cmd.c_str())) return 1;
        if (argc < 3) { usage(); return 2; }
        const int64_t now = static_cast<int64_t>(std::time(nullptr));
        LockoutState lst = loadLockout();
        LockoutDecision pre = evaluateLockout(lst, now);
        if (!pre.allowed) {
            printf("LOCKED_OUT: failCount=%u cooldownRemaining=%us forceNative=%d\n",
                   pre.failCount, pre.cooldownRemaining, (int)pre.forceNativePassword);
            return 3;
        }
        VaultEnvelope env;
        if (!loadVault(env)) {
            fprintf(stderr, "FAIL: vault missing or corrupt\n");
            return 1;
        }
        std::string hwUuid = getHardwareUuid();
        std::string given = takeSecretArg(argv[2]);
        std::string canonical;
        const VaultSlot *slot = nullptr;
        const char *slotName = nullptr;
        if (cmd == "verify-pin") {
            if (!normalizePin(given, canonical)) {
                fprintf(stderr, "FAIL: invalid PIN format\n");
                return 2;
            }
            slot = &env.pinSlot;
            slotName = "pin";
        } else {
            std::vector<uint8_t> rawNodes, normNodes;
            if (!parsePatternString(given, rawNodes) || !normalizePattern(rawNodes, normNodes)) {
                fprintf(stderr, "FAIL: invalid pattern format\n");
                return 2;
            }
            canonical = patternToCanonicalString(normNodes);
            slot = &env.patternSlot;
            slotName = "pattern";
        }
        secureZeroString(given);
        std::string plainPass;
        bool ok = decryptSlot(*slot, canonical, env.username, hwUuid, env.version, slotName, plainPass);
        secureZeroString(canonical);
        if (!ok) {
            LockoutDecision after = recordFailedAttempt(lst, now);
            saveLockout(lst);
            printf("DENIED: failCount=%u cooldownRemaining=%us triesUntilNextLock=%u forceNative=%d\n",
                   after.failCount, after.cooldownRemaining, after.triesUntilNextLock, (int)after.forceNativePassword);
            return 1;
        }
        bool odOk = verifyMacOSPassword(env.username, plainPass);
        secureZeroString(plainPass);
        if (!odOk) {
            printf("PASSWORD_CHANGED: vault decrypted OK but macOS login password changed\n");
            return 4;
        }
        recordSuccessfulAuth(lst, now);
        saveLockout(lst);
        printf("PASS: %s verified + OpenDirectory match for user '%s'\n", cmd.c_str(), env.username.c_str());
        return 0;
    }

    if (cmd == "set-prefs") {
        bool touchedLocalPref = false;
        for (int i = 2; i < argc; ++i) {
            if (std::strcmp(argv[i], "--prefer-native-lock") == 0 && i + 1 < argc) {
                writePreferNativeLockPref(std::strcmp(argv[++i], "1") == 0);
                touchedLocalPref = true;
            }
        }
        bool hasVaultFlags = false;
        for (int i = 2; i < argc; ++i) {
            if (std::strcmp(argv[i], "--default-mode") == 0 ||
                std::strcmp(argv[i], "--handedness") == 0 ||
                std::strcmp(argv[i], "--hide-pattern") == 0) {
                hasVaultFlags = true;
            }
        }
        if (!hasVaultFlags && touchedLocalPref) {
            printf("PASS: preferNativeAquaLockScreen=%d\n", (int)readPreferNativeLockPref());
            return 0;
        }
        if (!requireRoot("set-prefs")) return 1;
        VaultEnvelope env;
        if (!loadVault(env)) {
            fprintf(stderr, "FAIL: vault missing\n");
            return 1;
        }
        for (int i = 2; i < argc; ++i) {
            if (std::strcmp(argv[i], "--default-mode") == 0 && i + 1 < argc) {
                std::string m = argv[++i];
                if (m == "pin" || m == "pattern") env.defaultMode = m;
            } else if (std::strcmp(argv[i], "--handedness") == 0 && i + 1 < argc) {
                std::string h = argv[++i];
                if (h == "center" || h == "left" || h == "right") env.handedness = h;
            } else if (std::strcmp(argv[i], "--hide-pattern") == 0 && i + 1 < argc) {
                env.hidePattern = (std::strcmp(argv[++i], "1") == 0);
            } else if (std::strcmp(argv[i], "--prefer-native-lock") == 0 && i + 1 < argc) {
                ++i;
            }
        }
        if (!saveVault(env)) {
            fprintf(stderr, "FAIL: saveVault failed\n");
            return 1;
        }
        (void)notify_post(kChangedNotifyName);
        printf("PASS: prefs updated (defaultMode=%s handedness=%s hidePattern=%d)\n",
               env.defaultMode.c_str(), env.handedness.c_str(), (int)env.hidePattern);
        return 0;
    }

    if (cmd == "reset-lockout") {
        if (!requireRoot("reset-lockout")) return 1;
        LockoutState lst;
        recordSuccessfulAuth(lst, static_cast<int64_t>(std::time(nullptr)));
        if (!saveLockout(lst)) {
            fprintf(stderr, "FAIL: saveLockout failed\n");
            return 1;
        }
        printf("PASS: lockout state reset\n");
        return 0;
    }

    if (cmd == "enable-authdb") {
        if (!requireRoot("enable-authdb")) return 1;
        bool keepAuto = false;
        for (int i = 2; i < argc; ++i) {
            if (std::strcmp(argv[i], "--keep-autologin") == 0) keepAuto = true;
        }
        std::string err;
        if (!enableAuthDb(err, keepAuto)) {
            fprintf(stderr, "FAIL: enable-authdb: %s\n", err.c_str());
            return 1;
        }
        printf("PASS: system.login.console updated to %s (autoLogin %s)\n",
               kPluginMechanism, keepAuto ? "kept ON" : "disabled");
        return 0;
    }

    if (cmd == "disable-authdb") {
        if (!requireRoot("disable-authdb")) return 1;
        bool reAuto = false;
        std::string autoUser;
        for (int i = 2; i < argc; ++i) {
            if (std::strcmp(argv[i], "--enable-autologin") == 0) {
                reAuto = true;
                if (i + 1 < argc && argv[i + 1][0] != '-') {
                    autoUser = argv[++i];
                }
            }
        }
        std::string err;
        if (!disableAuthDb(reAuto, err, autoUser)) {
            fprintf(stderr, "FAIL: disable-authdb: %s\n", err.c_str());
            return 1;
        }
        printf("PASS: AuthorizationDB restored to stock (autoLogin=%d)\n", (int)reAuto);
        return 0;
    }

    if (cmd == "autologin") {
        if (!requireRoot("autologin")) return 1;
        if (argc < 3) { usage(); return 2; }
        bool on = (std::strcmp(argv[2], "on") == 0);
        std::string user = (argc >= 4) ? argv[3] : defaultConsoleUsername();
        if (!setAutoLogin(on, user)) {
            fprintf(stderr, "FAIL: autologin toggle failed\n");
            return 1;
        }
        printf("PASS: autoLogin=%s\n", on ? "on" : "off");
        return 0;
    }

    usage();
    return 2;
}
