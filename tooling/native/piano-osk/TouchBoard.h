// SPDX-License-Identifier: BSD-2-Clause-Patent
// The touch keyboard's look and its fingers. What the keys do is TouchKeyboard.m's.
#pragma once
#import <AppKit/AppKit.h>
#include "TouchHands.h"
#include "TouchMini.h"

@class TouchBoard;

@protocol TouchBoardKeys <NSObject>
- (void)press:(unsigned)key on:(TouchBoard *)board point:(NSPoint)point at:(NSTimeInterval)time;
- (void)move:(unsigned)key on:(TouchBoard *)board point:(NSPoint)point;
- (void)lift:(unsigned)key at:(NSTimeInterval)time;
@optional
- (void)pinch:(BOOL)shrink on:(TouchBoard *)board center:(NSPoint)screenCenter;
- (void)dragFloatingBy:(NSPoint)delta ended:(BOOL)ended;
- (void)expandFromFloating;
@end

@interface TouchBoard : NSView
@property (weak) id<TouchBoardKeys> hands;
@property (nonatomic) TouchPart part;
@property (nonatomic) BOOL floating;
@property BOOL deaf;  // no finger that comes down is taken
@property (weak) TouchBoard *other;  // the right half's for the left one, and the other way round
- (float)keysHeight;
// UPPER: a second legend above the first, empty for none.
- (void)showLegends:(NSArray<NSString *> *)legends upper:(NSArray<NSString *> *)upper;
// FLICKS: subtle top-corner downward-flick legends on letter keys, empty for none.
- (void)showFlickLegends:(NSArray<NSString *> *)flicks;
- (void)showHands:(const TouchHands *)hands capsLock:(BOOL)capsLock;
// The forms of the letter that is held; nil: none.
- (void)showForms:(NSArray<NSString *> *)forms;
- (void)forgetFingers;
// Multi-touch & floating bar gesture entry points (used by NSTouch and deterministic host tests).
- (void)beginTouch:(id<NSCopying>)finger point:(NSPoint)p at:(NSTimeInterval)time;
- (void)moveTouch:(id<NSCopying>)finger point:(NSPoint)p;
- (void)endTouch:(id<NSCopying>)finger point:(NSPoint)p at:(NSTimeInterval)time;
@end

@interface TouchPanel : NSPanel
@property (weak) TouchBoard *board;
@end

// The window, not on the screen yet: its content view has one subview, the backdrop, which has the board.
TouchPanel *touchPanel(TouchBoard *board);
