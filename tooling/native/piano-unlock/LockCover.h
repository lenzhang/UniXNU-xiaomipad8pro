// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2027, Leo Zhang. All rights reserved.
//
// The window above Apple's lock screen while piano-unlock-ctl watch-session goes to our page (W-553; when it stands: lockCover() in
// PianoUnlockCore.h). It is black, or a picture of our page that takes no PIN: the real page is the login window's. Main thread only.
// The windows of a process go with it, so nothing here can outlive the watcher.

#pragma once

#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>
#import <os/log.h>

#include <dlfcn.h>
#include <string>

#include "PianoUnlockClient.h"
#include "PianoUnlockCore.h"
#include "PianoUnlockSystem.h"

// A press on the cover ends here instead of on Apple's lock screen under it.
@interface PianoLockCoverPanel : NSPanel
@end
@implementation PianoLockCoverPanel
- (BOOL)canBecomeKeyWindow { return NO; }
- (BOOL)canBecomeMainWindow { return NO; }
@end

namespace piano_unlock_sys {

class LockCoverWindow {
public:
    // False: there is no cover, and Apple's lock screen is what the wake shows.
    bool show(piano_unlock::LockCover what) {
        if (what == piano_unlock::LockCover::None) {
            drop();
            return true;
        }
        @try {
            if (!panel_ && !make()) {
                drop();
                return false;
            }
            tick();
            black_.hidden = what == piano_unlock::LockCover::Page;
            [panel_ displayIfNeeded];
            [CATransaction flush];   // with the window server before the system sleeps
        } @catch (NSException *ex) {
            os_log_error(OS_LOG_DEFAULT, "[piano-unlock-session] no cover: %{public}@", ex.reason);
            drop();
            return false;
        }
        return true;
    }

    // The clock on the picture has stood since the display went dark.
    void tick() { [NSNotificationCenter.defaultCenter postNotificationName:@"PianoLockCoverClock" object:nil]; }

private:
    static NSRect builtinFrame() {
        NSScreen *found = NSScreen.screens.firstObject;
        for (NSScreen *screen in NSScreen.screens) {
            if (CGDisplayIsBuiltin([screen.deviceDescription[@"NSScreenNumber"] unsignedIntValue])) found = screen;
        }
        return found ? found.frame : NSZeroRect;
    }

    bool make() {
        typedef NSView *(*CreateFn)(NSString *) NS_RETURNS_RETAINED;
        static CreateFn create = []() -> CreateFn {
            void *h = dlopen(kPluginProgram, RTLD_NOW | RTLD_LOCAL);
            return h ? reinterpret_cast<CreateFn>(dlsym(h, "PianoCreateLockCover")) : nullptr;
        }();
        std::string status;
        const NSRect frame = builtinFrame();
        if (!create || NSIsEmptyRect(frame) || !piano_unlock_client::rpc("{\"cmd\":\"status\"}", status, 2)) return false;

        panel_ = [[PianoLockCoverPanel alloc] initWithContentRect:frame
                                                        styleMask:NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel
                                                          backing:NSBackingStoreBuffered
                                                            defer:NO];
        panel_.backgroundColor = NSColor.blackColor;
        panel_.hasShadow = NO;
        panel_.releasedWhenClosed = NO;
        panel_.hidesOnDeactivate = NO;
        panel_.animationBehavior = NSWindowAnimationBehaviorNone;
        const NSRect all = NSMakeRect(0, 0, frame.size.width, frame.size.height);
        NSView *content = [[NSView alloc] initWithFrame:all];
        content.wantsLayer = YES;
        NSView *page = create([NSString stringWithUTF8String:status.c_str()] ?: @"{}");
        // Above the page, which is drawn by the time it is wanted
        black_ = [[NSView alloc] initWithFrame:all];
        black_.wantsLayer = YES;
        black_.layer.backgroundColor = NSColor.blackColor.CGColor;
        for (NSView *view in @[page, black_]) {
            view.frame = all;
            view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
            [content addSubview:view];
        }
        panel_.contentView = content;
        // The tablet may be turned while it is dark.
        NSPanel *panel = panel_;
        __weak NSPanel *weakPanel = panel;
        turned_ = [NSNotificationCenter.defaultCenter addObserverForName:NSApplicationDidChangeScreenParametersNotification
                                                                  object:nil
                                                                   queue:NSOperationQueue.mainQueue
                                                              usingBlock:^(NSNotification *) {
            [weakPanel setFrame:builtinFrame() display:YES];
        }];
        [panel orderFrontRegardless];
        return putAboveLockScreen(panel);
    }

    // As piano-osk's keyboard (TouchKeyboard.m putAboveLockScreen: level 400; the lock screen's space is at 300), and above that keyboard.
    // Needs com.apple.private.SkyLight.accessibility.ui (build.sh).
    static bool putAboveLockScreen(NSPanel *panel) {
        static void *h = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY | RTLD_LOCAL);
        static const auto connectionID = reinterpret_cast<int (*)()>(h ? dlsym(h, "SLSMainConnectionID") : nullptr);
        static const auto makeSpace = reinterpret_cast<uint64_t (*)(int, int, int)>(h ? dlsym(h, "SLSSpaceCreate") : nullptr);
        static const auto setLevel = reinterpret_cast<CGError (*)(int, uint64_t, int)>(h ? dlsym(h, "SLSSpaceSetAbsoluteLevel") : nullptr);
        // These two return no CGError: 1 on a Mac where they worked.
        static const auto showSpaces = reinterpret_cast<void (*)(int, CFArrayRef)>(h ? dlsym(h, "SLSShowSpaces") : nullptr);
        static const auto addWindows = reinterpret_cast<void (*)(int, uint64_t, CFArrayRef, int)>(
            h ? dlsym(h, "SLSSpaceAddWindowsAndRemoveFromSpaces") : nullptr);
        if (!connectionID || !makeSpace || !setLevel || !showSpaces || !addWindows) return false;
        static uint64_t space = 0;   // one for the process
        const int connection = connectionID();
        if (!space) {
            space = makeSpace(connection, 1, 0);
            if (!space) return false;
            const CGError refused = setLevel(connection, space, 401);
            if (refused) os_log_error(OS_LOG_DEFAULT, "[piano-unlock-session] the cover's space: level refused (%d)", refused);
        }
        showSpaces(connection, (__bridge CFArrayRef)@[@(space)]);
        addWindows(connection, space, (__bridge CFArrayRef)@[@(panel.windowNumber)], 7);
        return true;
    }

    void drop() {
        if (turned_) [NSNotificationCenter.defaultCenter removeObserver:turned_];
        turned_ = nil;
        [panel_ orderOut:nil];
        panel_.contentView = nil;
        [panel_ close];
        panel_ = nil;
        black_ = nil;
        [CATransaction flush];
    }

    NSPanel * __strong panel_ = nil;
    NSView * __strong black_ = nil;
    id __strong turned_ = nil;
};

} // namespace piano_unlock_sys
