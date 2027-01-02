// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Pairs the pen that lies on the tablet's charger, and says which of the steps to a working pen is missing: found on the air, connected,
// bonded, a HID device, taken by PianoPenReports. System Settings lists only some of the peripherals it hears; a program hears them all.
//   piano-pen-pair status           the registry only, no Bluetooth
//   piano-pen-pair scan [SECONDS]   what the pen advertises; connects to nothing
//   piano-pen-pair pair [SECONDS]   asks for a yes on stdin, then has bluetoothd connect to the pen and bond with it
//   piano-pen-pair keep             piano-pen-agent's: the radio setup of a connected Focus Pen Pro, until its stdin ends (PenKeep.h)
// Keys, encryption and the bond are bluetoothd's; nothing here sees them.
// PenPair.h decides, PenRun.h does it, PenLog.h keeps it, PenSystem.h is what it asks of the system.
#ifndef PEN_TEST
#include "PenSystem.h"
#endif
#include "PenKeep.h"
#include "PenRun.h"
#include <errno.h>
#include <signal.h>
#include <sys/sysctl.h>
#include <termios.h>

static int status(void) {
    NSString *phase = nil;
    const Dock dock = readDock(&phase);
    const PenStages stages = {.dock = dock.known, .hid = penHid([NSMutableSet set]), .reports = penTaken()};
    say(@"dock: driver=%d phase=%@ docked=%d attached=%d address=%s %s", dock.driver, phase ?: @"none", dock.docked, dock.attached,
        dock.known ? "read" : "none", dock.charger);
    sayRadio();
    say(@"driver: hid=%d reports=%d scan_on=%d", stages.hid, stages.reports, penScanned());
    sayPen();
    if (stages.hid || stages.reports || !stages.dock)
        say(@"next: %s", penResult(stages.reports ? kEndDone : stages.hid ? kEndDriver : kEndNoDock).text.en);
    else say(@"next: piano-pen-pair scan, then piano-pen-pair pair");
    return stages.reports ? kExitDone : kExitMissing;
}

// One line of stdin, a terminal's or Piano Monitor's, read on another thread: the main queue has the clock, the charger and the signals to see
// to meanwhile. read(2) and not stdio, whose lock on stdin exit() would wait for. An end of the input is a no.
static void readAnswer(void (^answered)(bool yes, bool nobody)) {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        char line[64] = "";
        ssize_t size;
        do size = read(STDIN_FILENO, line, sizeof line);
        while (size < 0 && errno == EINTR);
        const bool yes = size > 0 && (line[0] == 'y' || line[0] == 'Y'), nobody = size <= 0;
        dispatch_async(dispatch_get_main_queue(), ^{ answered(yes, nobody); });
    });
}

// The question is a line, and so is the answer.
static void answerFromInput(PenRun *run) {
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
            printf("%s [y/N]\n", penPhaseText(kPhaseAsk).en);
            if (reading) return;
            reading = true;
            readAnswer(^(bool yes, bool nobody) {
                reading = false;
                PenRun *now = weak;
                if (now.phase != kPhaseAsk) return;
                if (yes) [now confirm];
                else if (nobody) [now unanswered];
                else [now cancel];
            });
        }
    };
    [run start];
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        static const struct { const char *name; Verb verb; long seconds; } verbs[] = {
            {"status", kStatus, 0}, {"scan", kScan, 30}, {"pair", kPair, 120}, {"keep", kKeep, 0},
        };
        int at = -1;
        for (int i = 0; argc > 1 && i < (int)(sizeof verbs / sizeof verbs[0]); ++i)
            if (!strcmp(argv[1], verbs[i].name)) at = i;
        char *rest = NULL;
        const long seconds = argc > 2 ? strtol(argv[2], &rest, 10) : at < 0 ? 0 : verbs[at].seconds;
        if (at < 0 || argc > 3 || (argc > 2 && (verbs[at].seconds == 0 || *rest || seconds < 10 || seconds > 600))) {
            fputs("usage: piano-pen-pair status | scan [SECONDS] | pair [SECONDS]   (10..600)\n", stderr);
            return kExitUsage;
        }
        setvbuf(stdout, NULL, _IOLBF, 0);
        if (verbs[at].verb == kStatus) return status();
        penLogOpen(penLogDirectory());
        char build[32] = "?";
        size_t size = sizeof build;
        sysctlbyname("kern.osversion", build, &size, NULL, 0);
        say(@"open: piano-pen-pair %s macos=%s %s", argv[1], build, isatty(STDIN_FILENO) ? "terminal" : "pipe");

        if (verbs[at].verb == kKeep) {
            signal(SIGPIPE, SIG_IGN);
            static PenKeep *keep;
            keep = [PenKeep new];
            [keep start];
            keepFromInput(keep);
            dispatch_main();
        }

        static PenRun *run;
        run = [[PenRun alloc] initWithVerb:verbs[at].verb seconds:seconds];
        static dispatch_source_t signals[4];
        const int ends[] = {SIGHUP, SIGINT, SIGTERM, SIGPIPE};   // SIGPIPE: who asked for it is gone
        for (int i = 0; i < 4; ++i) {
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
        answerFromInput(run);
    }
    dispatch_main();
}
