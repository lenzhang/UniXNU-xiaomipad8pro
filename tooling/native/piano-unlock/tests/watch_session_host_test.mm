// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2027, Leo Zhang. All rights reserved.
//
// The session watcher itself (piano-unlock-ctl.mm, included below) through locks, sleeps and wakes (W-553): what the display shows at each
// moment it is lit. Played are the clock, the keybag, the session, the cover's window, the switch and the kernel's power calls.

#import <IOKit/pwr_mgt/IOPMLib.h>

#include "LockCover.h"
#include "PianoUnlockSystem.h"

#include <atomic>
#include <functional>
#include <iostream>
#include <unistd.h>

namespace played {

using piano_unlock::KeybagLockState;
using piano_unlock::LockCover;

struct System {
    uint64_t up = 1000, asleep = 0;                 // seconds awake and in sleep since the start
    KeybagLockState keybag = KeybagLockState::Unlocked;
    uint64_t grace = 300;
    bool ask = true, preferApple = false;
    bool locked = false, lit = true;
    std::atomic<bool> onConsole{true};
    bool coverWorks = true, switchWorks = true;
    std::atomic<bool> switchHangs{false};
    std::atomic<int> switches{0};
    bool switchedWhileDark = false;
    LockCover cover = LockCover::None;
    int covers = 0, reads = 0, readsAtCover = -1, allowed = 0;
    std::vector<dispatch_block_t> later;            // what dispatch_after holds
};
System *sys;

struct CoverWindow {
    bool show(LockCover what) {
        if (what != LockCover::None && !sys->coverWorks) return false;
        if (what != LockCover::None && sys->cover == LockCover::None) {
            ++sys->covers;
            if (sys->lit) { std::cerr << "FAIL: a cover came up over a lit display\n"; exit(1); }
        }
        sys->cover = what;
        sys->readsAtCover = sys->reads;
        return true;
    }
};
uint64_t now(clockid_t clock) { return (sys->up + (clock == CLOCK_MONOTONIC_RAW ? sys->asleep : 0)) * NSEC_PER_SEC; }
KeybagLockState keybag() { ++sys->reads; return sys->keybag; }
void policy(bool &ask, uint64_t &grace) { ++sys->reads; ask = sys->ask; grace = sys->grace; }
boolean_t isAsleep(CGDirectDisplayID) { return !sys->lit; }
IOReturn allow(io_connect_t, intptr_t) { ++sys->allowed; return kIOReturnSuccess; }

} // namespace played

bool readCurrentSessionState(bool &onConsole, bool &locked) {
    ++played::sys->reads;
    onConsole = played::sys->onConsole;
    locked = played::sys->locked;
    return true;
}
bool readPreferNativeLockPref() { return played::sys->preferApple; }
int invokeSwitchToLoginWindow() {
    played::System *sys = played::sys;
    if (!sys->lit) sys->switchedWhileDark = true;
    ++sys->switches;
    while (sys->switchHangs) usleep(1000);
    if (sys->switchWorks) sys->onConsole = false;
    return 0;
}

#define PIANO_WATCH_HOST_TEST 1
#define LockCoverWindow played::CoverWindow
#define clock_gettime_nsec_np played::now
#define readKeybagLockState played::keybag
#define readScreensaverPasswordPolicy played::policy
#define CGDisplayIsAsleep played::isAsleep
#define IOAllowPowerChange played::allow
#define dispatch_after(when, queue, ...) played::sys->later.push_back(__VA_ARGS__)
#define private public
#define main ctl_main
#include "../piano-unlock-ctl.mm"
#undef main
#undef private

static int gChecks = 0;
static std::string gCase;
static void check(bool ok, const std::string &what) {
    ++gChecks;
    if (ok) return;
    std::cerr << "FAIL: " << gCase << ": " << what << "\n";
    exit(1);
}

// One tablet with its watcher. Every step is an event as the system sends it.
struct Tablet {
    played::System sys;
    AquaLockGraceWatcher watcher;

    explicit Tablet(const char *name, bool driverTells = true) {
        gCase = name;
        played::sys = &sys;
        watcher.authdbEnabled_ = watcher.hasKnownState_ = true;
        if (driverTells) watcher.onDisplay(true);
    }
    ~Tablet() {   // the switch on its way still writes here
        sys.switchHangs = false;
        pump();
        watcher.cancelGraceTimer();
    }
    void pump() {
        for (int i = 0; i < 2000; ++i) {
            [NSRunLoop.mainRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.002]];
            if (!watcher.switching_ || sys.switchHangs) return;
        }
        check(false, "the switch never came back");
    }
    void pass(uint64_t sec) { sys.up += sec; }
    void lock(KeybagLockState state) { sys.keybag = state; sys.locked = true; watcher.onScreenLocked(); pump(); }
    void dark() { sys.lit = false; watcher.onDisplay(false); pump(); }
    void willSleep() {
        watcher.sleepWaits_ = true;
        watcher.letSleep(watcher.onWillSleep());
    }
    void sleep(uint64_t sec) { sys.asleep += sec; }
    void poweredOn() { watcher.onPoweredOn(); pump(); }
    // What the first picture is, before anything else has a chance to run
    std::string light() {
        sys.lit = true;
        sys.reads = 0;
        sys.readsAtCover = -1;
        watcher.onDisplay(true);
        return picture();
    }
    std::string picture() const {
        if (!sys.lit) return "dark";
        if (!sys.onConsole) return "ours";
        if (sys.cover == LockCover::Page) return "cover";
        if (sys.cover == LockCover::Black) return "black";
        if (!sys.locked) return "desktop";
        // Inside the grace period the system opens the session by itself.
        return sys.keybag == KeybagLockState::Locking ? "desktop" : "Apple's";
    }
    void runLater() {
        auto blocks = std::move(sys.later);
        sys.later.clear();
        for (const auto &block : blocks) block();
        pump();
    }
    // To the login window and back with the right PIN
    void unlock() {
        sys.onConsole = true;
        sys.locked = false;
        sys.keybag = KeybagLockState::Unlocked;
        watcher.onSessionBack();
        watcher.onScreenUnlocked();
        check(picture() == "desktop", "after the unlock: " + picture());
    }
};

int main() {
    @autoreleasepool {
        {
            Tablet t("asleep for 379 s, password after 300 s (the owner's wake)");
            t.lock(KeybagLockState::Locking);
            t.dark();
            check(t.sys.cover == LockCover::None, "awake inside the grace period: no cover");
            t.pass(15);
            t.willSleep();
            check(t.sys.allowed == 1 && t.sys.cover == LockCover::Black, "the cover stands before the sleep");
            t.sleep(364);
            t.sys.keybag = KeybagLockState::Locked;
            t.poweredOn();
            check(t.sys.cover == LockCover::Page, "our page before the display is lit");
            const std::string first = t.light();
            check(first == "cover" || first == "ours", "the first picture: " + first);
            check(t.sys.switches <= 1, "one switch");
            t.pump();
            check(t.sys.switches == 1 && !t.sys.switchedWhileDark && t.picture() == "ours", "the login window: " + t.picture());
            check(t.sys.cover == LockCover::None, "the cover is gone once our page is there");
            t.runLater();
            t.unlock();
        }
        {
            Tablet t("the wake without the early message, the keybag still saying Locking");
            t.lock(KeybagLockState::Locking);
            t.dark();
            t.willSleep();
            t.sleep(400);
            t.sys.switchHangs = true;
            check(t.light() == "cover", "the first picture: " + t.picture());
            check(t.sys.readsAtCover == 0, "the cover waits for another process's answer");
            t.sys.switchHangs = false;
            t.pump();
            check(t.sys.switches == 1 && t.picture() == "ours", "the sleep counts in the grace period: " + t.picture());
        }
        {
            Tablet t("asleep for 20 s");
            t.lock(KeybagLockState::Locking);
            t.dark();
            t.pass(15);
            t.willSleep();
            t.sleep(20);
            t.poweredOn();
            check(t.sys.cover == LockCover::Black, "still inside the grace period");
            check(t.light() == "desktop" && t.sys.readsAtCover == 0, "the first picture: " + t.picture());
            t.pump();
            t.sys.locked = false;
            t.watcher.onScreenUnlocked();
            t.runLater();
            check(t.sys.switches == 0 && t.picture() == "desktop", "no PIN page");
        }
        {
            Tablet t("the display off and on inside the grace period, no sleep");
            t.lock(KeybagLockState::Locking);
            t.dark();
            t.pass(60);
            check(t.light() == "desktop" && t.sys.covers == 0 && t.sys.switches == 0, "as today: " + t.picture());
        }
        {
            Tablet t("the grace period ends while the display is dark, no sleep");
            t.lock(KeybagLockState::Locking);
            t.dark();
            t.pass(300);
            t.sys.keybag = KeybagLockState::Locked;
            t.watcher.evaluateLockedSession("grace_timer_expired");
            t.pump();
            check(t.sys.cover == LockCover::Page && t.sys.switches == 0, "our page, and no switch while dark");
            check(t.light() != "Apple's", "the first picture");
            t.pump();
            check(t.sys.switches == 1 && t.picture() == "ours", t.picture());
        }
        {
            Tablet t("lid closed on a lit desktop, password at once");
            t.sys.grace = 0;
            t.willSleep();
            check(t.sys.allowed == 0, "the sleep waits for the lock and the dark display");
            t.lock(KeybagLockState::Locked);
            check(t.sys.allowed == 0 && t.sys.switches == 0, "a sleep is not stopped by a switch");
            t.dark();
            check(t.sys.allowed == 1 && t.sys.cover == LockCover::Page, "then the cover, then the sleep");
            t.sleep(3);
            check(t.light() != "Apple's", "the first picture");
        }
        {
            Tablet t("a sleep without a lock");
            t.willSleep();
            check(t.sys.allowed == 0, "it waits");
            t.watcher.letSleep(true);
            check(t.sys.allowed == 1, "and goes on");
            t.watcher.letSleep(true);
            check(t.sys.allowed == 1, "answered once");
            t.watcher.onSleepCalledOff();
            check(t.picture() == "desktop" && t.sys.covers == 0, t.picture());
        }
        {
            Tablet t("wakes that leave the display dark");
            t.lock(KeybagLockState::Locking);
            t.dark();
            t.willSleep();
            t.sleep(100);
            t.poweredOn();
            check(t.sys.cover == LockCover::Black, "100 s: still black");
            t.sleep(250);
            t.poweredOn();
            check(t.sys.cover == LockCover::Page && t.sys.switches == 0, "350 s: our page, and no switch");
            check(t.light() != "Apple's", "the first picture");
        }
        {
            Tablet t("the switch does nothing");
            t.sys.switchWorks = false;
            t.lock(KeybagLockState::Locked);
            t.sys.switches = 0;
            t.watcher.switchedThisCycle_ = false;
            t.dark();
            check(t.light() == "cover", t.picture());
            t.pump();
            check(t.picture() == "cover", "until the limit");
            t.runLater();
            check(t.picture() == "Apple's", "never locked out: " + t.picture());
            t.dark();
            check(t.light() == "Apple's" && t.sys.covers == 1, "not again in this lock");
            t.unlock();
            t.lock(KeybagLockState::Locking);
            t.dark();
            t.willSleep();
            check(t.sys.cover == LockCover::Black, "the next lock tries again");
        }
        {
            Tablet t("the switch never returns");
            t.sys.grace = 0;
            t.dark();
            t.lock(KeybagLockState::Locked);
            t.sys.switchHangs = true;
            check(t.light() == "cover", t.picture());
            t.runLater();
            check(t.picture() == "Apple's", "never locked out: " + t.picture());
            t.sys.switchHangs = false;
            t.pump();
        }
        {
            Tablet t("the limit of one wake does not reach the next");
            t.sys.grace = 0;
            t.dark();
            t.lock(KeybagLockState::Locked);
            t.sys.switchHangs = true;
            check(t.light() == "cover", t.picture());
            t.dark();
            t.runLater();
            check(t.sys.cover == LockCover::Page, "dark again: the cover stays");
            t.sys.switchHangs = false;
            t.pump();
        }
        for (int i = 0; i < 3; ++i) {
            Tablet t(i == 0 ? "Apple's lock screen chosen" : i == 1 ? "no password asked" : "touch lock off");
            if (i == 0) t.sys.preferApple = true;
            if (i == 1) t.sys.ask = false;
            if (i == 2) t.watcher.authdbEnabled_ = false;
            t.lock(KeybagLockState::Locking);
            t.dark();
            t.willSleep();
            check(t.sys.allowed == 1, "the sleep does not wait");
            t.sleep(400);
            t.sys.keybag = KeybagLockState::Locked;
            t.poweredOn();
            check(t.light() == "Apple's", t.picture());
            t.pump();
            check(t.sys.covers == 0 && t.sys.switches == 0, "nothing of ours");
        }
        {
            Tablet t("the cover cannot be made");
            t.sys.coverWorks = false;
            t.lock(KeybagLockState::Locking);
            t.dark();
            t.willSleep();
            check(t.sys.allowed == 1, "the sleep goes on");
            t.sleep(400);
            t.sys.keybag = KeybagLockState::Locked;
            (void)t.light();
            t.pump();
            check(t.sys.switches == 1 && t.picture() == "ours", "the switch as before: " + t.picture());
        }
        {
            Tablet t("a display driver without messages", false);
            t.lock(KeybagLockState::Locking);
            t.sys.lit = false;
            t.watcher.displaySleeping_ = true;
            t.willSleep();
            check(t.sys.allowed == 1 && t.sys.covers == 0, "no cover that nothing would take away");
            t.sleep(400);
            t.sys.keybag = KeybagLockState::Locked;
            t.sys.lit = true;
            t.watcher.displaySleeping_ = t.watcher.sleepHoldArmed_ = false;
            t.watcher.evaluateLockedSession("screens_did_wake");
            t.pump();
            check(t.sys.switches == 1 && t.picture() == "ours", "the late way still works: " + t.picture());
        }
        std::cout << "PASS: piano-unlock watch_session_host_test (" << gChecks << " checks)\n";
    }
    return 0;
}
