// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Portions adapted from GuangYiDing/OPPO-Pad-Mini-macOS-Release c35cf89582a94cb484649b448839ea98672d941d
// (tools/tablet/OPDTouchControl/TouchEnhancements/, BSD-2-Clause-Patent, Copyright (c) 2026, UniXNU contributors
// and OPPO Pad Mini (OPD2515) Native macOS Port contributors).
//
// Desktop companion UI for PianoTouchKeyboard:
//   1. PianoQuickPill: CALayer-rendered draggable collapsed quick-restore pill (Undo | Copy | Paste | Keyboard)
//   2. PianoTouchAssist: direct-touch text-selection teardrop handles + Liquid Glass 剪切|复制|粘贴|全选 bar,
//      and 3-finger top-quarter swipe-down fullscreen exit / split tiling card.
#pragma once
#import <AppKit/AppKit.h>
#include "TouchAssist.h"

NS_ASSUME_NONNULL_BEGIN

// Builds a Liquid Glass backdrop on macOS 26/27 (NSGlassEffectView dynamically resolved)
// with frosted NSVisualEffectView fallback on earlier macOS.
NSView *pianoMakeLiquidGlassView(NSRect frame, CGFloat cornerRadius, NSView * _Nullable * _Nullable outContentHost);

@interface PianoQuickPill : NSObject
@property (nonatomic, readonly) NSPanel *panel;
@property (nonatomic) BOOL dotMode;
@property (nonatomic, readonly) BOOL visible;
@property (nonatomic, copy, nullable) void (^onAction)(TouchPillAction action);

- (void)showInVisibleFrame:(NSRect)visibleFrame;
- (void)hide;
- (void)rotateFromVisibleFrame:(NSRect)oldVisible toVisibleFrame:(NSRect)newVisible;
// Test hooks
- (void)handlePressAtLocal:(NSPoint)localPt screen:(NSPoint)screenPt;
- (void)handleDragToLocal:(NSPoint)localPt screen:(NSPoint)screenPt;
- (void)handleLiftAtLocal:(NSPoint)localPt cancelled:(BOOL)cancelled;
@end

typedef struct {
    BOOL hasSelection;
    BOOL isEditable;
    BOOL canCut;
    BOOL canPaste;
    BOOL hasStartCaret;
    NSRect startCaretCocoa;
    BOOL hasEndCaret;
    NSRect endCaretCocoa;
    BOOL hasExactTopCenter;
    NSPoint exactTopCenterCocoa;
    pid_t pid;
} PianoSelectionInfo;

typedef struct {
    pid_t pid;
    CGWindowID number;
    CGPoint origin;   // of the window, from the top left of the first display
} PianoSwipeWindow;

@interface PianoTouchAssist : NSObject
@property (nonatomic, copy, nullable) void (^sendShortcut)(uint8_t modifiers, uint8_t usage);
@property (nonatomic, copy, nullable) NSRect (^keyboardFrameProvider)(void);
@property (nonatomic, readonly) NSPanel *actionBarPanel;
@property (nonatomic, readonly) NSPanel *startHandleVisualPanel;
@property (nonatomic, readonly) NSPanel *endHandleVisualPanel;
@property (nonatomic, readonly) NSPanel *fullScreenPanel;
@property (nonatomic, readonly) BOOL isSelectionBarVisible;
@property (nonatomic, readonly) BOOL areHandlesVisible;
@property (nonatomic, readonly) BOOL isFullScreenPullVisible;
@property (nonatomic, readonly) BOOL isFullScreenCardExpanded;
@property (nonatomic, readonly) NSArray<NSString *> *currentActionBarTitles;

// CGDisplayRotation of the panel's display when reports are in the panel's axes, 0 when they are already the desktop's.
@property (nonatomic) unsigned reportRotation;

- (instancetype)initWithLiveMonitors:(BOOL)liveMonitors;
- (void)setSessionAway:(BOOL)away;
- (void)notifyKeyboardTyped;
// Where the last finger came down, when that was less than two seconds ago (the keyboard looks at most one after it).
- (BOOL)fingerCameDown:(NSPoint *)at;
- (void)dismissOverlays;

// Test & synthetic injection hooks (used by osk_u2_u3_host.m without touching host HID/AX):
- (void)injectScreenReport:(const uint8_t *)report length:(size_t)length screenFrame:(NSRect)screenFrame now:(double)now;
- (void)injectContacts:(const TouchContactPoint *)pts count:(unsigned)count cancelled:(BOOL)cancelled screenFrame:(NSRect)screenFrame now:(double)now;
- (void)injectPointerMotion:(NSPoint)cursorPt buttonOrWheel:(BOOL)buttonOrWheel now:(double)now;
- (void)injectScrollOrKey;
- (void)presentSelectionInfo:(PianoSelectionInfo)info fallbackAnchor:(NSPoint)anchor onScreenFrame:(NSRect)screenFrame visibleFrame:(NSRect)visibleFrame;
- (void)tapActionBarButtonAtIndex:(NSUInteger)index;
- (void)beginHandleDrag:(BOOL)isStart atScreen:(NSPoint)fingerScreen;
- (void)moveHandleDrag:(BOOL)isStart toScreen:(NSPoint)fingerScreen isFinal:(BOOL)isFinal;
- (void)endHandleDrag:(BOOL)isStart;
- (void)setMockTouchMode:(uint32_t)touchMode secureInput:(BOOL)secureInput;
- (void)setMockFullScreen:(BOOL)isFullScreen nativeAX:(BOOL)nativeAX pid:(pid_t)pid screenFrame:(NSRect)screenFrame visibleFrame:(NSRect)visibleFrame;
@property (nonatomic, copy, nullable) void (^onMockFullScreenAction)(TouchFsTileKind tileKind, pid_t pid);
- (void)tapFullScreenTileKind:(TouchFsTileKind)tileKind;
// The swipe between pages (TouchSwipe.h): whether the elements from the finger up to the window leave it free, each as @[role, whether it
// scrolls sideways]; for a test, the window that gets it and where its events go.
+ (BOOL)swipeIsFreeOver:(NSArray<NSArray *> *)elements;
@property (nonatomic, copy, nullable) BOOL (^mockSwipeWindow)(CGPoint at, PianoSwipeWindow *window);
@property (nonatomic, copy, nullable) void (^onMockSwipeEvent)(CGEventRef event, pid_t pid);
@end

NS_ASSUME_NONNULL_END
