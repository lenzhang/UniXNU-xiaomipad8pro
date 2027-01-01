// SPDX-License-Identifier: BSD-2-Clause-Patent
// What the keyboard uses of macOS 27's AppKit, said again for a build with the SDK of macOS 26 (GitHub's machines). Each use stands
// behind @available(macOS 27, *), so the programs are the same with either SDK.
#pragma once
#import <AppKit/AppKit.h>

#if __MAC_OS_X_VERSION_MAX_ALLOWED < 270000
typedef NS_ENUM(NSInteger, NSViewExclusiveGestureBehavior) {
    NSViewExclusiveGestureBehaviorInherit = 0,
    NSViewExclusiveGestureBehaviorExclusive = 1,
    NSViewExclusiveGestureBehaviorNotExclusive = 2,
};
@interface NSEvent (PianoAppKit27)
@property (class, readonly, getter=isTouchSwipeNavigationEnabled) BOOL touchSwipeNavigationEnabled;
@end
@interface NSView (PianoAppKit27)
@property NSViewExclusiveGestureBehavior exclusiveGestureBehavior;
@end
#endif
