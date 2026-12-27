// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import <AppKit/AppKit.h>

@interface PianoPreview : NSObject
- (instancetype)initWithWindow:(NSWindow *)window;
- (void)stopWithCompletion:(dispatch_block_t)completion;
@end
