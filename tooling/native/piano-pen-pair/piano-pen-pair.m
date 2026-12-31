// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Pairs the pen that lies on the tablet's charger, and says which of the steps to a working pen is missing: found on the air, connected,
// bonded, a HID device, taken by PianoPenReports. System Settings lists only some of the peripherals it hears; an application hears them all.
//   piano-pen-pair status           the registry only, no Bluetooth
//   piano-pen-pair scan [SECONDS]   what the pen advertises; connects to nothing
//   piano-pen-pair pair [SECONDS]   asks, then has bluetoothd connect to it and bond with it
//   piano-pen-pair system [SECONDS] the same with public calls only: macOS asks for the pairing itself
// Keys, encryption and the bond are bluetoothd's; nothing here sees them.
// PenPair.h decides, PenRun.h does it, PenWindow.h shows it, PenLog.h keeps it, PenSystem.h is what it asks of the system.
#ifndef PEN_TEST
#include "PenSystem.h"
#endif
#include "PenRun.h"
#include "PenWindow.h"
#include <errno.h>
#include <signal.h>
#include <sys/sysctl.h>
#include <termios.h>

static int status(void) {
    NSString *phase = nil;
    const Dock dock = readDock(&phase);
    const PenStages stages = {.dock = dock.known, .hid = penHid([NSMutableSet set]), .reports = penTaken()};
    say(@"dock: driver=%d phase=%@ docked=%d attached=%d address=%s", dock.driver, phase ?: @"none", dock.docked, dock.attached,
        dock.known ? "read" : "none");
    sayRadio();
    say(@"driver: hid=%d reports=%d scan_on=%d", stages.hid, stages.reports, penScanned());
    if (stages.hid || stages.reports || !stages.dock)
        say(@"next: %s", penResult(stages.reports ? kEndDone : stages.hid ? kEndDriver : kEndNoDock).text.en);
    else say(@"next: piano-pen-pair scan, then piano-pen-pair pair");
    return stages.reports ? kExitDone : kExitMissing;
}

// One line from the terminal, read on another thread: the main one has the clock, the charger and the signals to see to meanwhile. read(2)
// and not stdio, whose lock on stdin exit() would wait for.
static void readAnswer(void (^answered)(bool yes)) {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        char line[64] = "";
        ssize_t size;
        do size = read(STDIN_FILENO, line, sizeof line);
        while (size < 0 && errno == EINTR);
        const bool yes = size > 0 && (line[0] == 'y' || line[0] == 'Y');
        dispatch_async(dispatch_get_main_queue(), ^{ answered(yes); });
    });
}

// In a terminal the question and the end are lines; the run is the same.
static void useTerminal(PenRun *run) {
    __weak PenRun *weak = run;
    __block bool asked = false, reading = false;
    run.changed = ^{
        PenRun *r = weak;
        if (r.phase == kPhaseEnd) {
            const PenResult result = penResult(r.result);
            penLeave(result.code, @(result.name));
        }
        if (r.phase != kPhaseAsk) asked = false;
        else if (!asked) {
            asked = true;
            tcflush(STDIN_FILENO, TCIFLUSH);    // what was typed before the question is no answer to it
            printf("%s\n%s [y/N] ", penPhaseText(kPhaseAsk).en, penPhaseHint(kPhaseAsk).en);
            fflush(stdout);
            if (reading) return;
            reading = true;
            readAnswer(^(bool yes) {
                reading = false;
                PenRun *now = weak;
                if (now.phase != kPhaseAsk) return;
                if (yes) [now confirm];
                else [now cancel];
            });
        }
    };
    [run start];
}

// A loop belongs to everything that runs in it, and any of that may stop it. The run ends the program through penLeave and nothing else does,
// so a loop that returns is entered again. One that will not stay is an error of its own, not a missing step.
static void stay(void (^loop)(void)) {
    enum { kReturns = 20 };
    for (unsigned returned = 1; returned <= kReturns; ++returned) {
        loop();
        say(@"loop: returned %u, entered again", returned);
        usleep(50 * 1000);
    }
    penLeave(kExitBroken, @"the run loop does not stay");
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        static const struct { const char *name; Verb verb; long seconds; } verbs[] = {
            {"status", kStatus, 0}, {"scan", kScan, 30}, {"pair", kPair, 120}, {"system", kSystem, 120},
        };
        const char *name = argc > 1 ? argv[1] : "pair";   // opened from the Finder
        int at = -1;
        for (int i = 0; i < (int)(sizeof verbs / sizeof verbs[0]); ++i)
            if (!strcmp(name, verbs[i].name)) at = i;
        char *rest = NULL;
        const long seconds = argc > 2 ? strtol(argv[2], &rest, 10) : at < 0 ? 0 : verbs[at].seconds;
        if (at < 0 || argc > 3 || (argc > 2 && (verbs[at].verb == kStatus || *rest || seconds < 10 || seconds > 600))) {
            fputs("usage: piano-pen-pair status | scan [SECONDS] | pair [SECONDS] | system [SECONDS]   (10..600)\n", stderr);
            return kExitUsage;
        }
        setvbuf(stdout, NULL, _IOLBF, 0);
        if (verbs[at].verb == kStatus) return status();
        penLogOpen(penLogDirectory());
        char build[32] = "?";
        size_t size = sizeof build;
        sysctlbyname("kern.osversion", build, &size, NULL, 0);
        const bool terminal = isatty(STDIN_FILENO);
        say(@"open: piano-pen-pair 1.1.1 %s macos=%s %s", name, build, terminal ? "terminal" : "window");

        // Hidden behind another window an application is slowed down; a pairing cannot wait for that.
        static id activity;
        activity = [NSProcessInfo.processInfo beginActivityWithOptions:NSActivityUserInitiatedAllowingIdleSystemSleep reason:@"pairing the pen"];
        (void)activity;
        static PenRun *run;
        run = [[PenRun alloc] initWithVerb:verbs[at].verb seconds:seconds];
        static dispatch_source_t signals[3];
        const int ends[] = {SIGHUP, SIGINT, SIGTERM};
        for (int i = 0; i < 3; ++i) {
            const int number = ends[i];
            signal(number, SIG_IGN);
            signals[i] = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, (uintptr_t)number, 0, dispatch_get_main_queue());
            dispatch_source_set_event_handler(signals[i], ^{
                run.changed = nil;
                [run cancel];
                penLeave(128 + number, [NSString stringWithFormat:@"signal %d", number]);
            });
            dispatch_resume(signals[i]);
        }
        if (terminal) {
            useTerminal(run);
            stay(^{ CFRunLoopRun(); });
        }
        static PenWindow *window;
        [NSApplication.sharedApplication setActivationPolicy:NSApplicationActivationPolicyRegular];
        window = [[PenWindow alloc] initWithRun:run];
        NSApp.delegate = window;
        stay(^{ [NSApp run]; });
    }
    return kExitBroken;
}
