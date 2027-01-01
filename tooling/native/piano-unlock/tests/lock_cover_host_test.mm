// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2027, Leo Zhang. All rights reserved.
//
// The cover's real window (LockCover.h) with the page of a built PianoUnlock.bundle: black, our page, gone, and again; and no cover without
// the bundle. Its screen is far outside every display: nothing shows on this Mac. Above a lock screen it stands on the tablet alone.
// lock_cover_host_test PianoUnlock.bundle/Contents/MacOS/PianoUnlock

#include "PianoUnlockClient.h"
#include "PianoUnlockSystem.h"

#import <AppKit/AppKit.h>
#include <iostream>

@interface FarScreen : NSObject
@property(readonly) NSRect frame;
@property(readonly) NSDictionary *deviceDescription;
+ (NSArray *)screens;
@end
@implementation FarScreen
+ (NSArray *)screens { return @[[FarScreen new]]; }
- (NSRect)frame { return NSMakeRect(-20000, -20000, 1600, 1068); }
- (NSDictionary *)deviceDescription { return @{@"NSScreenNumber": @(CGMainDisplayID())}; }
@end

static const char *gPlugin;
namespace piano_unlock_client {
static bool playedRpc(const std::string &, std::string &reply, int) {
    reply = "{\"username\":\"macos\",\"pinEnabled\":true,\"pinLength\":4}";
    return true;
}
} // namespace piano_unlock_client

#define NSScreen FarScreen
#define kPluginProgram gPlugin
#define rpc playedRpc
#define private public
#include "LockCover.h"
#undef private
#undef NSScreen

using piano_unlock::LockCover;

static void fail(const char *what) {
    std::cerr << "FAIL: " << what << "\n";
    _exit(1);
}
static void pump(double seconds) { [NSRunLoop.mainRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:seconds]]; }

// The mean brightness of the window as the window server composes it, 0 to 255
static double brightness(NSWindow *window) {
    typedef CGImageRef (*Capture)(CGRect, uint32_t, uint32_t, uint32_t);
    const auto capture = reinterpret_cast<Capture>(dlsym(RTLD_DEFAULT, "CGWindowListCreateImage"));
    CGImageRef image = capture ? capture(CGRectNull, 1u << 3, static_cast<uint32_t>(window.windowNumber), 1) : nullptr;
    if (!image) fail("no picture of the window");
    uint8_t pixels[64 * 64] = {};
    CGColorSpaceRef grey = CGColorSpaceCreateDeviceGray();
    CGContextRef context = CGBitmapContextCreate(pixels, 64, 64, 8, 64, grey, kCGImageAlphaNone);
    CGContextDrawImage(context, CGRectMake(0, 0, 64, 64), image);
    CGContextRelease(context);
    CGColorSpaceRelease(grey);
    CGImageRelease(image);
    double sum = 0;
    for (const uint8_t pixel : pixels) sum += pixel;
    return sum / sizeof(pixels);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc != 2) return 2;
        gPlugin = argv[1];
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyProhibited];
        piano_unlock_sys::LockCoverWindow cover;
        if (!cover.show(LockCover::None) || cover.panel_) fail("nothing to take away");
        for (int round = 0; round < 3; ++round) {
            __weak NSView *content = nil;
            @autoreleasepool {
                const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                if (!cover.show(LockCover::Black)) fail("no cover");
                const double made = static_cast<double>(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) / 1e6;
                NSPanel *panel = cover.panel_;
                if (panel.canBecomeKeyWindow || panel.ignoresMouseEvents || !panel.opaque) fail("it takes the keys, or lets a touch through");
                pump(0.3);
                const double black = brightness(panel);
                if (!cover.show(LockCover::Page) || cover.panel_ != panel) fail("another window for the page");
                pump(0.1);
                const double page = brightness(panel);
                if (black > 0.5 || page < 5) fail("black, then our page");
                content = panel.contentView;
                panel = nil;
                if (!cover.show(LockCover::None) || cover.panel_) fail("it is still there");
                std::cout << "round " << round + 1 << ": made in " << static_cast<int>(made) << " ms, black " << black << ", page " << page << "\n";
            }
            for (int i = 0; i < 20 && content; ++i) pump(0.1);
            if (content) fail("the page is kept");
        }
        std::cout << "PASS: piano-unlock lock_cover_host_test\n" << std::flush;
        _exit(0);
    }
}
