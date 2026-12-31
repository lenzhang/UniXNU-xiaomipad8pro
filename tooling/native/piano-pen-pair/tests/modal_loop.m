// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// The arrangement of piano-pen-pair 1.0: an NSAlert run from a timer inside a bare CFRunLoopRun. Says whether the end of the alert ends the
// outer loop too, which is what 1.0 took for its own end ("return kExitMissing"). It reports; it is no test of the program.
#import <AppKit/AppKit.h>
#include <stdio.h>
#include <stdlib.h>

int main(void) {
    @autoreleasepool {
        [NSApplication.sharedApplication setActivationPolicy:NSApplicationActivationPolicyAccessory];
        static NSAlert *alert;
        static bool answered;
        [NSTimer scheduledTimerWithTimeInterval:0.2 repeats:NO block:^(NSTimer *t) {
            (void)t;
            alert = [NSAlert new];
            [alert addButtonWithTitle:@"Pair"];
            NSTimer *click = [NSTimer timerWithTimeInterval:0.3 repeats:NO block:^(NSTimer *c) {
                (void)c;
                [alert.buttons.firstObject performClick:nil];
            }];
            [NSRunLoop.mainRunLoop addTimer:click forMode:NSModalPanelRunLoopMode];
            answered = [alert runModal] == NSAlertFirstButtonReturn;
        }];
        // Longer than any late stop: the loop stayed.
        [NSTimer scheduledTimerWithTimeInterval:4 repeats:NO block:^(NSTimer *t) {
            (void)t;
            puts("modal_loop: the outer loop stayed");
            exit(0);
        }];
        CFRunLoopRun();
        printf("modal_loop: the outer loop returned, answered=%d\n", answered);
    }
    return 0;
}
