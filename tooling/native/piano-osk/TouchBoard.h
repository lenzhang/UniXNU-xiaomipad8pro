// SPDX-License-Identifier: BSD-2-Clause-Patent
// The touch keyboard's look and its fingers. What the keys do is TouchKeyboard.m's.
#pragma once
#import <AppKit/AppKit.h>
#include "TouchHands.h"

@class TouchBoard;

@protocol TouchBoardKeys
- (void)press:(unsigned)key on:(TouchBoard *)board point:(NSPoint)point at:(NSTimeInterval)time;
- (void)move:(unsigned)key on:(TouchBoard *)board point:(NSPoint)point;
- (void)lift:(unsigned)key at:(NSTimeInterval)time;
@end

@interface TouchBoard : NSView
@property (weak) id<TouchBoardKeys> hands;
@property (nonatomic) TouchPart part;
@property BOOL deaf;  // no finger that comes down is taken
// UPPER: a second legend above the first, empty for none.
- (void)showLegends:(NSArray<NSString *> *)legends upper:(NSArray<NSString *> *)upper;
- (void)showHands:(const TouchHands *)hands capsLock:(BOOL)capsLock;
// The forms of the letter that is held; nil: none.
- (void)showForms:(NSArray<NSString *> *)forms;
- (void)forgetFingers;
@end

// The window, not on the screen yet: its content view has one subview, the backdrop, which has the board.
NSPanel *touchPanel(TouchBoard *board);
