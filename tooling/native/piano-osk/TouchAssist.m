// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Portions adapted from GuangYiDing/OPPO-Pad-Mini-macOS-Release c35cf89582a94cb484649b448839ea98672d941d
// (tools/tablet/OPDTouchControl/TouchEnhancements/ and OPDInteractionCore.swift, BSD-2-Clause-Patent,
// Copyright (c) 2026, UniXNU contributors and OPPO Pad Mini (OPD2515) Native macOS Port contributors).
#import "TouchAssistObjc.h"
#import "AppKit27.h"
#include "TouchSwipe.h"
#import <ApplicationServices/ApplicationServices.h>
#import <Carbon/Carbon.h>
#import <IOKit/hid/IOHIDKeys.h>
#import <IOKit/hid/IOHIDLib.h>
#import <IOKit/hid/IOHIDManager.h>
#import <IOKit/hid/IOHIDUsageTables.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/message.h>
#include "IslandStrip.h"
#include <dlfcn.h>
#include <sys/sysctl.h>
#include <unistd.h>

static BOOL pianoShouldIgnoreBundle(NSString *bundleID);
static BOOL pianoSwipeWindowAt(CGPoint at, PianoSwipeWindow *window);

static const int64_t kPianoAssistSyntheticTag = 0x504E4F53LL;  // 'PNOS'

static NSScreen *pianoBuiltinScreen(void) {
    NSScreen *best = NSScreen.screens.firstObject;
    for (NSScreen *s in NSScreen.screens) {
        if (CGDisplayIsBuiltin([s.deviceDescription[@"NSScreenNumber"] unsignedIntValue])) {
            best = s;
            break;
        }
    }
    return best ?: NSScreen.mainScreen;
}

static NSScreen *pianoScreenForPoint(NSPoint pt) {
    for (NSScreen *s in NSScreen.screens) {
        if (NSPointInRect(pt, s.frame)) return s;
    }
    return pianoBuiltinScreen();
}

static CGFloat pianoPrimaryScreenMaxY(void) {
    NSScreen *first = NSScreen.screens.firstObject;
    return first ? NSMaxY(first.frame) : 0.0;
}

// PianoTouch's input mode: 0 = direct touch, 1 = virtual trackpad. A PianoTouch without the sysctl has only direct touch.
static uint32_t pianoTouchMode(void) {
    int mode = 0;
    size_t size = sizeof(mode);
    return sysctlbyname("machdep.piano_touch_mode", &mode, &size, NULL, 0) == 0 && size == sizeof(mode) ? (uint32_t)mode : 0;
}

// Whether PianoTouch was told to send the rotated desktop's axes (piano-touch-native-axes=0) instead of the panel's.
static BOOL pianoReportsDesktopAxes(void) {
    char status[4096] = "";
    size_t size = sizeof(status) - 1;
    if (sysctlbyname("machdep.piano_touch_native", status, &size, NULL, 0) != 0) return NO;
    status[sizeof(status) - 1] = 0;
    return strstr(status, " axes=desktop ") != NULL;
}

static TouchRect pianoToTouchRect(NSRect r) {
    return (TouchRect){(float)r.origin.x, (float)r.origin.y, (float)r.size.width, (float)r.size.height};
}

static NSRect pianoToNSRect(TouchRect r) {
    return NSMakeRect(r.x, r.y, r.w, r.h);
}

static BOOL pianoIsDarkAppearance(NSView *view) {
    NSAppearance *app = view.effectiveAppearance ?: NSApp.effectiveAppearance;
    NSAppearanceName match = [app bestMatchFromAppearancesWithNames:@[NSAppearanceNameAqua, NSAppearanceNameDarkAqua]];
    return [match isEqualToString:NSAppearanceNameDarkAqua];
}

#pragma mark - Non-Activating Overlay Panel (Off-Screen Safe in Host Tests)

@interface PianoAssistPanel : NSPanel
@property (nonatomic) BOOL suppressOrderFront;
@property (nonatomic, copy, nullable) void (^onGestureInterrupt)(void);
@end

@implementation PianoAssistPanel {
    BOOL _virtualVisible;
}

- (instancetype)initWithContentRect:(NSRect)contentRect {
    self = [super initWithContentRect:contentRect
                            styleMask:NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel
                              backing:NSBackingStoreBuffered
                                defer:NO];
    if (self) {
        self.floatingPanel = YES;
        self.level = NSFloatingWindowLevel + 2;
        self.hidesOnDeactivate = NO;
        self.opaque = NO;
        self.backgroundColor = NSColor.clearColor;
        self.hasShadow = YES;
        self.animationBehavior = NSWindowAnimationBehaviorNone;
        self.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
                                  NSWindowCollectionBehaviorFullScreenAuxiliary |
                                  NSWindowCollectionBehaviorStationary |
                                  NSWindowCollectionBehaviorIgnoresCycle;
#ifdef PIANO_OSK_HOST_TEST
        _suppressOrderFront = YES;
#endif
    }
    return self;
}

- (BOOL)canBecomeKeyWindow { return NO; }
- (BOOL)canBecomeMainWindow { return NO; }

- (BOOL)isVisible {
    return _suppressOrderFront ? _virtualVisible : [super isVisible];
}

- (void)orderFrontRegardless {
    if (_suppressOrderFront) {
        _virtualVisible = YES;
        return;
    }
    [super orderFrontRegardless];
}

- (void)orderOut:(id)sender {
    if (_suppressOrderFront) {
        _virtualVisible = NO;
        return;
    }
    [super orderOut:sender];
}

- (void)setFrame:(NSRect)frameRect display:(BOOL)flag {
    [super setFrame:frameRect display:_suppressOrderFront ? NO : flag];
}

- (void)sendEvent:(NSEvent *)event {
    switch (event.type) {
        case NSEventTypeScrollWheel:
        case NSEventTypeBeginGesture:
        case NSEventTypeMagnify:
        case NSEventTypeSmartMagnify:
        case NSEventTypeRotate:
            if (self.onGestureInterrupt) self.onGestureInterrupt();
            return;
        case NSEventTypeDirectTouch:
            if ([event touchesMatchingPhase:NSTouchPhaseTouching inView:nil].count >= 2) {
                if (self.onGestureInterrupt) self.onGestureInterrupt();
                return;
            }
            break;
        default:
            break;
    }
    [super sendEvent:event];
}

@end

#pragma mark - Liquid Glass Surface Builder (NSGlassEffectView on macOS 26/27 + VisualEffect Fallback)

static void pianoApplyRoundedVisualMask(NSVisualEffectView *ve, CGFloat r) {
    ve.wantsLayer = YES;
    ve.layer.cornerRadius = r;
    ve.layer.masksToBounds = YES;
    if (r <= 0.5) {
        ve.maskImage = nil;
        return;
    }
    const CGFloat edge = ceil(r * 2.0 + 2.0);
    const NSSize sz = NSMakeSize(edge, edge);
    NSImage *mask = [NSImage imageWithSize:sz flipped:NO drawingHandler:^BOOL(NSRect dst) {
        [NSColor.clearColor setFill];
        NSRectFill(dst);
        [NSColor.blackColor setFill];
        [[NSBezierPath bezierPathWithRoundedRect:dst xRadius:r yRadius:r] fill];
        return YES;
    }];
    mask.capInsets = NSEdgeInsetsMake(r, r, r, r);
    mask.resizingMode = NSImageResizingModeStretch;
    ve.maskImage = mask;
}

NSView *pianoMakeLiquidGlassView(NSRect frame, CGFloat cornerRadius, NSView * _Nullable * _Nullable outContentHost) {
    NSView *wrapper = [[NSView alloc] initWithFrame:frame];
    wrapper.wantsLayer = YES;
    wrapper.layer.backgroundColor = NSColor.clearColor.CGColor;
    wrapper.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;

    NSView *host = [[NSView alloc] initWithFrame:wrapper.bounds];
    host.wantsLayer = YES;
    host.layer.backgroundColor = NSColor.clearColor.CGColor;
    host.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;

    Class glassCls = NSClassFromString(@"NSGlassEffectView");
    SEL setRadiusSel = sel_registerName("setCornerRadius:");
    SEL setContentSel = sel_registerName("setContentView:");
    SEL setStyleSel = sel_registerName("setStyle:");
    if (glassCls && [glassCls instancesRespondToSelector:setRadiusSel] && [glassCls instancesRespondToSelector:setContentSel]) {
        NSView *glass = [[glassCls alloc] initWithFrame:wrapper.bounds];
        glass.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        if ([glass respondsToSelector:setStyleSel]) {
            ((void (*)(id, SEL, NSInteger))objc_msgSend)(glass, setStyleSel, 0);
        }
        ((void (*)(id, SEL, CGFloat))objc_msgSend)(glass, setRadiusSel, cornerRadius);
        ((void (*)(id, SEL, id))objc_msgSend)(glass, setContentSel, host);
        [wrapper addSubview:glass];
    } else {
        NSVisualEffectView *ve = [[NSVisualEffectView alloc] initWithFrame:wrapper.bounds];
        ve.material = NSVisualEffectMaterialHUDWindow;
        ve.blendingMode = NSVisualEffectBlendingModeBehindWindow;
        ve.state = NSVisualEffectStateActive;
        ve.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        pianoApplyRoundedVisualMask(ve, cornerRadius);
        ve.layer.borderWidth = 0.5;
        ve.layer.borderColor = [NSColor colorWithWhite:1.0 alpha:0.25].CGColor;
        [ve addSubview:host];
        [wrapper addSubview:ve];
    }

    if (outContentHost) *outContentHost = host;
    return wrapper;
}

#pragma mark - Touch-Safe Overlay Button

@interface PianoOverlayButton : NSView
@property (nonatomic, copy) NSString *titleText;
@property (nonatomic, copy, nullable) NSString *symbolName;
@property (nonatomic) BOOL emphasized;
@property (nonatomic, copy, nullable) void (^onTap)(void);
@property (nonatomic, copy, nullable) void (^onMultiTouchCancel)(void);
@end

@implementation PianoOverlayButton {
    BOOL _pressed;
    id<NSCopying> _touchId;
    NSTimeInterval _lastTouchTime;
}

- (instancetype)initWithFrame:(NSRect)frameRect title:(NSString *)title symbol:(nullable NSString *)symbol {
    self = [super initWithFrame:frameRect];
    if (self) {
        _titleText = [title copy];
        _symbolName = [symbol copy];
        self.wantsLayer = YES;
        self.allowedTouchTypes = NSTouchTypeMaskDirect;
    }
    return self;
}

- (BOOL)acceptsFirstMouse:(NSEvent *)event { (void)event; return YES; }

- (void)setPressed:(BOOL)p {
    if (_pressed == p) return;
    _pressed = p;
    self.needsDisplay = YES;
}

- (void)touchesBeganWithEvent:(NSEvent *)event {
    if ([event touchesMatchingPhase:NSTouchPhaseTouching inView:nil].count >= 2) {
        _touchId = nil;
        [self setPressed:NO];
        if (self.onMultiTouchCancel) self.onMultiTouchCancel();
        return;
    }
    NSTouch *t = [event touchesMatchingPhase:NSTouchPhaseBegan inView:self].anyObject;
    if (!t) return;
    const NSPoint pt = [t locationInView:self];
    if (!NSPointInRect(pt, self.bounds)) return;
    _touchId = (id<NSCopying>)t.identity;
    _lastTouchTime = NSProcessInfo.processInfo.systemUptime;
    [self setPressed:YES];
}

- (void)touchesMovedWithEvent:(NSEvent *)event {
    if ([event touchesMatchingPhase:NSTouchPhaseTouching inView:nil].count >= 2) {
        _touchId = nil;
        [self setPressed:NO];
        if (self.onMultiTouchCancel) self.onMultiTouchCancel();
        return;
    }
    if (!_touchId) return;
    for (NSTouch *t in [event touchesMatchingPhase:NSTouchPhaseMoved inView:self]) {
        if ([(NSObject *)t.identity isEqual:_touchId]) {
            [self setPressed:NSPointInRect([t locationInView:self], NSInsetRect(self.bounds, -10, -10))];
            break;
        }
    }
}

- (void)touchesEndedWithEvent:(NSEvent *)event {
    if (!_touchId) return;
    for (NSTouch *t in [event touchesMatchingPhase:NSTouchPhaseEnded inView:self]) {
        if ([(NSObject *)t.identity isEqual:_touchId]) {
            const BOOL inside = NSPointInRect([t locationInView:self], NSInsetRect(self.bounds, -10, -10));
            _touchId = nil;
            _lastTouchTime = NSProcessInfo.processInfo.systemUptime;
            [self setPressed:NO];
            if (inside && self.onTap) self.onTap();
            break;
        }
    }
}

- (void)touchesCancelledWithEvent:(NSEvent *)event {
    (void)event;
    _touchId = nil;
    [self setPressed:NO];
}

- (void)mouseDown:(NSEvent *)event {
    (void)event;
    if (NSProcessInfo.processInfo.systemUptime - _lastTouchTime < 0.30) return;
    [self setPressed:YES];
}

- (void)mouseDragged:(NSEvent *)event {
    if (NSProcessInfo.processInfo.systemUptime - _lastTouchTime < 0.30) return;
    const NSPoint pt = [self convertPoint:event.locationInWindow fromView:nil];
    [self setPressed:NSPointInRect(pt, NSInsetRect(self.bounds, -10, -10))];
}

- (void)mouseUp:(NSEvent *)event {
    if (NSProcessInfo.processInfo.systemUptime - _lastTouchTime < 0.30) {
        [self setPressed:NO];
        return;
    }
    const NSPoint pt = [self convertPoint:event.locationInWindow fromView:nil];
    const BOOL inside = NSPointInRect(pt, NSInsetRect(self.bounds, -10, -10));
    [self setPressed:NO];
    if (inside && self.onTap) self.onTap();
}

- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    if (_pressed || _emphasized) {
        NSColor *bg = _pressed ? [NSColor.controlAccentColor colorWithAlphaComponent:0.88]
                               : [NSColor.controlAccentColor colorWithAlphaComponent:0.18];
        [bg setFill];
        [[NSBezierPath bezierPathWithRoundedRect:NSInsetRect(self.bounds, 3, 4) xRadius:10 yRadius:10] fill];
    }
    NSColor *fg = _pressed ? NSColor.whiteColor : (_emphasized ? NSColor.controlAccentColor : NSColor.labelColor);
    NSFont *font = [NSFont systemFontOfSize:13.5 weight:_emphasized ? NSFontWeightSemibold : NSFontWeightMedium];
    NSDictionary *attrs = @{NSFontAttributeName: font, NSForegroundColorAttributeName: fg};
    const NSSize tsz = [_titleText sizeWithAttributes:attrs];

    CGFloat totalW = tsz.width;
    NSImage *icon = nil;
    if (_symbolName.length) {
        NSImageSymbolConfiguration *cfg = [[NSImageSymbolConfiguration configurationWithPointSize:12.5 weight:NSFontWeightMedium]
            configurationByApplyingConfiguration:[NSImageSymbolConfiguration configurationWithHierarchicalColor:fg]];
        icon = [[NSImage imageWithSystemSymbolName:_symbolName accessibilityDescription:_titleText] imageWithSymbolConfiguration:cfg];
        if (icon) totalW += icon.size.width + (_titleText.length ? 4.0 : 0.0);
    }

    CGFloat x = round((NSWidth(self.bounds) - totalW) * 0.5);
    if (icon) {
        const NSRect ir = NSMakeRect(x, round((NSHeight(self.bounds) - icon.size.height) * 0.5), icon.size.width, icon.size.height);
        [icon drawInRect:ir];
        x += icon.size.width + 4.0;
    }
    if (_titleText.length) {
        [_titleText drawAtPoint:NSMakePoint(x, round((NSHeight(self.bounds) - tsz.height) * 0.5)) withAttributes:attrs];
    }
}

@end

#pragma mark - 1. Collapsed Floating Quick Pill (CALayer-only Zero-Lag Rendering)

static CGImageRef pianoDrawImage(NSSize size, CGFloat scale, void (^block)(void)) CF_RETURNS_RETAINED {
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    const size_t pxW = (size_t)MAX(1, ceil(size.width * scale));
    const size_t pxH = (size_t)MAX(1, ceil(size.height * scale));
    CGContextRef ctx = CGBitmapContextCreate(NULL, pxW, pxH, 8, 0, space,
                                             (uint32_t)kCGImageAlphaPremultipliedFirst | (uint32_t)kCGBitmapByteOrder32Host);
    CGContextScaleCTM(ctx, scale, scale);
    [NSGraphicsContext saveGraphicsState];
    NSGraphicsContext.currentContext = [NSGraphicsContext graphicsContextWithCGContext:ctx flipped:NO];
    block();
    [NSGraphicsContext restoreGraphicsState];
    CGImageRef img = CGBitmapContextCreateImage(ctx);
    CGContextRelease(ctx);
    CGColorSpaceRelease(space);
    return img;
}

@interface PianoQuickPillView : NSView
@property (nonatomic, weak) PianoQuickPill *owner;
@property (nonatomic) BOOL dotMode;
@property (nonatomic) TouchPillAction pressedSlot;
- (void)arrangeLayers;
@end

@implementation PianoQuickPillView {
    CALayer *_slotLayers[4];
    CALayer *_sepLayers[3];
    CALayer *_highlightLayer;
    id<NSCopying> _touchId;
    NSTimeInterval _lastTouchTime;
}

- (instancetype)initWithFrame:(NSRect)frameRect {
    self = [super initWithFrame:frameRect];
    if (self) {
        _pressedSlot = TOUCH_PILL_NONE;
        self.wantsLayer = YES;
        self.layerContentsRedrawPolicy = NSViewLayerContentsRedrawNever;
        self.allowedTouchTypes = NSTouchTypeMaskDirect;
        _highlightLayer = [CALayer layer];
        _highlightLayer.cornerRadius = 15.0;
        _highlightLayer.hidden = YES;
        [self.layer addSublayer:_highlightLayer];
        for (unsigned i = 0; i < 3; ++i) {
            _sepLayers[i] = [CALayer layer];
            [self.layer addSublayer:_sepLayers[i]];
        }
        for (unsigned i = 0; i < 4; ++i) {
            _slotLayers[i] = [CALayer layer];
            [self.layer addSublayer:_slotLayers[i]];
        }
    }
    return self;
}

- (BOOL)acceptsFirstMouse:(NSEvent *)event { (void)event; return YES; }

- (void)arrangeLayers {
    if (NSIsEmptyRect(self.bounds)) return;
    const CGFloat scale = self.window ? MAX(1.0, self.window.backingScaleFactor) : 2.0;
    const BOOL dark = pianoIsDarkAppearance(self);
    NSColor *fg = dark ? [NSColor colorWithWhite:0.96 alpha:1.0] : [NSColor colorWithWhite:0.12 alpha:1.0];
    NSColor *accent = [NSColor colorWithSRGBRed:0.04 green:0.52 blue:1.0 alpha:1.0];

    [CATransaction begin];
    [CATransaction setDisableActions:YES];

    if (_dotMode) {
        for (unsigned i = 0; i < 3; ++i) _sepLayers[i].hidden = YES;
        for (unsigned i = 1; i < 4; ++i) _slotLayers[i].hidden = YES;
        _slotLayers[0].hidden = NO;
        _highlightLayer.hidden = (_pressedSlot == TOUCH_PILL_NONE);
        _highlightLayer.frame = NSInsetRect(self.bounds, 3, 3);
        _highlightLayer.backgroundColor = [accent colorWithAlphaComponent:0.28].CGColor;
        [self placeSymbol:@"keyboard" color:accent scale:scale inLayer:_slotLayers[0] over:self.bounds];
    } else {
        static NSString *const kSyms[4] = {@"arrow.uturn.backward", @"doc.on.doc", @"doc.on.clipboard", @"keyboard"};
        const CGFloat cellW = NSWidth(self.bounds) / 4.0;
        const CGFloat h = NSHeight(self.bounds);
        for (unsigned i = 0; i < 3; ++i) {
            _sepLayers[i].hidden = NO;
            _sepLayers[i].backgroundColor = [NSColor colorWithWhite:dark ? 1.0 : 0.0 alpha:0.14].CGColor;
            _sepLayers[i].frame = NSMakeRect(round(cellW * (i + 1)), 10, 0.5, MAX(0, h - 20));
        }
        for (unsigned i = 0; i < 4; ++i) {
            _slotLayers[i].hidden = NO;
            const NSRect cell = NSMakeRect(cellW * i, 0, cellW, h);
            NSColor *ink = ((int)i == _pressedSlot) ? NSColor.whiteColor : (i == 3 ? accent : fg);
            [self placeSymbol:kSyms[i] color:ink scale:scale inLayer:_slotLayers[i] over:cell];
        }
        if (_pressedSlot >= 0 && _pressedSlot <= 3) {
            _highlightLayer.hidden = NO;
            _highlightLayer.backgroundColor = [accent colorWithAlphaComponent:0.88].CGColor;
            _highlightLayer.frame = NSInsetRect(NSMakeRect(cellW * _pressedSlot, 0, cellW, h), 4, 5);
        } else {
            _highlightLayer.hidden = YES;
        }
    }

    [CATransaction commit];
}

- (void)placeSymbol:(NSString *)sym color:(NSColor *)color scale:(CGFloat)scale inLayer:(CALayer *)layer over:(NSRect)cell {
    NSImageSymbolConfiguration *cfg = [[NSImageSymbolConfiguration configurationWithPointSize:15.0 weight:NSFontWeightSemibold]
        configurationByApplyingConfiguration:[NSImageSymbolConfiguration configurationWithHierarchicalColor:color]];
    NSImage *shape = [[NSImage imageWithSystemSymbolName:sym accessibilityDescription:sym] imageWithSymbolConfiguration:cfg];
    if (!shape) {
        layer.contents = nil;
        return;
    }
    CGImageRef img = pianoDrawImage(shape.size, scale, ^{
        [shape drawInRect:(NSRect){NSZeroPoint, shape.size}];
    });
    layer.contents = CFBridgingRelease(img);
    layer.contentsScale = scale;
    layer.frame = NSMakeRect(round(NSMidX(cell) - shape.size.width * 0.5),
                             round(NSMidY(cell) - shape.size.height * 0.5),
                             shape.size.width, shape.size.height);
}

- (void)setFrameSize:(NSSize)newSize {
    [super setFrameSize:newSize];
    [self arrangeLayers];
}

- (void)viewDidChangeEffectiveAppearance {
    [self arrangeLayers];
}

- (NSPoint)screenPointForLocal:(NSPoint)localPt {
    if (!self.window) return localPt;
    return [self.window convertPointToScreen:[self convertPoint:localPt toView:nil]];
}

- (void)touchesBeganWithEvent:(NSEvent *)event {
    NSTouch *t = [event touchesMatchingPhase:NSTouchPhaseBegan inView:self].anyObject;
    if (!t) return;
    _touchId = (id<NSCopying>)t.identity;
    _lastTouchTime = NSProcessInfo.processInfo.systemUptime;
    const NSPoint local = [t locationInView:self];
    [self.owner handlePressAtLocal:local screen:[self screenPointForLocal:local]];
}

- (void)touchesMovedWithEvent:(NSEvent *)event {
    if (!_touchId) return;
    for (NSTouch *t in [event touchesMatchingPhase:NSTouchPhaseMoved inView:self]) {
        if ([(NSObject *)t.identity isEqual:_touchId]) {
            const NSPoint local = [t locationInView:self];
            [self.owner handleDragToLocal:local screen:[self screenPointForLocal:local]];
            break;
        }
    }
}

- (void)touchesEndedWithEvent:(NSEvent *)event {
    if (!_touchId) return;
    for (NSTouch *t in [event touchesMatchingPhase:NSTouchPhaseEnded inView:self]) {
        if ([(NSObject *)t.identity isEqual:_touchId]) {
            const NSPoint local = [t locationInView:self];
            _touchId = nil;
            _lastTouchTime = NSProcessInfo.processInfo.systemUptime;
            [self.owner handleLiftAtLocal:local cancelled:NO];
            break;
        }
    }
}

- (void)touchesCancelledWithEvent:(NSEvent *)event {
    (void)event;
    if (!_touchId) return;
    _touchId = nil;
    [self.owner handleLiftAtLocal:NSZeroPoint cancelled:YES];
}

- (void)mouseDown:(NSEvent *)event {
    if (NSProcessInfo.processInfo.systemUptime - _lastTouchTime < 0.30) return;
    const NSPoint local = [self convertPoint:event.locationInWindow fromView:nil];
    [self.owner handlePressAtLocal:local screen:[self screenPointForLocal:local]];
}

- (void)mouseDragged:(NSEvent *)event {
    if (NSProcessInfo.processInfo.systemUptime - _lastTouchTime < 0.30) return;
    const NSPoint local = [self convertPoint:event.locationInWindow fromView:nil];
    [self.owner handleDragToLocal:local screen:[self screenPointForLocal:local]];
}

- (void)mouseUp:(NSEvent *)event {
    if (NSProcessInfo.processInfo.systemUptime - _lastTouchTime < 0.30) return;
    const NSPoint local = [self convertPoint:event.locationInWindow fromView:nil];
    [self.owner handleLiftAtLocal:local cancelled:NO];
}

@end

@implementation PianoQuickPill {
    PianoAssistPanel *_panel;
    PianoQuickPillView *_pillView;
    BOOL _hasCustomFrame;
    NSRect _lastVisibleFrame;
    NSPoint _downScreenPt;
    NSPoint _lastScreenPt;
    BOOL _dragged;
}

- (instancetype)init {
    self = [super init];
    if (self) {
        const NSRect r = NSMakeRect(0, 0, kTouchPillWidth, kTouchPillHeight);
        _panel = [[PianoAssistPanel alloc] initWithContentRect:r];
        NSView *host = nil;
        NSView *glass = pianoMakeLiquidGlassView(r, kTouchPillHeight * 0.5, &host);
        _pillView = [[PianoQuickPillView alloc] initWithFrame:host.bounds];
        _pillView.owner = self;
        _pillView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        [host addSubview:_pillView];
        _panel.contentView = glass;
        [_pillView arrangeLayers];
    }
    return self;
}

- (NSPanel *)panel { return _panel; }
- (BOOL)visible { return _panel.isVisible; }

- (void)setDotMode:(BOOL)dotMode {
    if (_dotMode == dotMode) return;
    _dotMode = dotMode;
    _pillView.dotMode = dotMode;
    if (!NSIsEmptyRect(_lastVisibleFrame)) {
        TouchRect cur = pianoToTouchRect(_panel.frame);
        cur = touch_pill_clamp(cur, pianoToTouchRect(_lastVisibleFrame), dotMode);
        [_panel setFrame:pianoToNSRect(cur) display:YES];
    }
    [_pillView arrangeLayers];
}

- (void)showInVisibleFrame:(NSRect)visibleFrame {
    if (NSIsEmptyRect(visibleFrame)) return;
    _lastVisibleFrame = visibleFrame;
    TouchRect target;
    if (_hasCustomFrame) {
        target = touch_pill_clamp(pianoToTouchRect(_panel.frame), pianoToTouchRect(visibleFrame), _dotMode);
    } else {
        target = touch_pill_default_frame(pianoToTouchRect(visibleFrame), _dotMode);
    }
    [_panel setFrame:pianoToNSRect(target) display:YES];
    [_pillView arrangeLayers];
    [_panel orderFrontRegardless];
}

- (void)hide {
    _pillView.pressedSlot = TOUCH_PILL_NONE;
    [_pillView arrangeLayers];
    if (_panel.isVisible) [_panel orderOut:nil];
}

- (void)rotateFromVisibleFrame:(NSRect)oldVisible toVisibleFrame:(NSRect)newVisible {
    if (NSIsEmptyRect(newVisible)) return;
    _lastVisibleFrame = newVisible;
    if (_hasCustomFrame && !NSIsEmptyRect(oldVisible)) {
        TouchRect next = touch_pill_rotate(pianoToTouchRect(_panel.frame),
                                           pianoToTouchRect(oldVisible),
                                           pianoToTouchRect(newVisible),
                                           _dotMode);
        [_panel setFrame:pianoToNSRect(next) display:_panel.isVisible];
    } else if (_panel.isVisible) {
        [self showInVisibleFrame:newVisible];
    }
}

- (void)handlePressAtLocal:(NSPoint)localPt screen:(NSPoint)screenPt {
    _downScreenPt = _lastScreenPt = screenPt;
    _dragged = NO;
    const NSSize sz = _pillView.bounds.size;
    _pillView.pressedSlot = touch_pill_hit((float)localPt.x, (float)(sz.height - localPt.y),
                                           (float)sz.width, (float)sz.height, _dotMode);
    [_pillView arrangeLayers];
}

- (void)handleDragToLocal:(NSPoint)localPt screen:(NSPoint)screenPt {
    (void)localPt;
    if (!_dragged && hypot(screenPt.x - _downScreenPt.x, screenPt.y - _downScreenPt.y) > 7.0) {
        _dragged = YES;
        _pillView.pressedSlot = TOUCH_PILL_NONE;
        [_pillView arrangeLayers];
    }
    if (_dragged) {
        const CGFloat dx = screenPt.x - _lastScreenPt.x;
        const CGFloat dy = screenPt.y - _lastScreenPt.y;
        _lastScreenPt = screenPt;
        NSRect f = _panel.frame;
        f.origin.x += dx;
        f.origin.y += dy;
        NSScreen *scr = pianoScreenForPoint(screenPt);
        NSRect vf = !NSIsEmptyRect(_lastVisibleFrame) ? _lastVisibleFrame : (scr ? scr.visibleFrame : f);
        TouchRect clamped = touch_pill_clamp(pianoToTouchRect(f), pianoToTouchRect(vf), _dotMode);
        _hasCustomFrame = YES;
        [_panel setFrame:pianoToNSRect(clamped) display:YES];
    }
}

- (void)handleLiftAtLocal:(NSPoint)localPt cancelled:(BOOL)cancelled {
    const TouchPillAction wasSlot = _pillView.pressedSlot;
    _pillView.pressedSlot = TOUCH_PILL_NONE;
    [_pillView arrangeLayers];
    if (cancelled || _dragged) {
        _dragged = NO;
        return;
    }
    const NSSize sz = _pillView.bounds.size;
    const TouchPillAction endSlot = touch_pill_hit((float)localPt.x, (float)(sz.height - localPt.y),
                                                   (float)sz.width, (float)sz.height, _dotMode);
    if (endSlot != TOUCH_PILL_NONE && endSlot == wasSlot && self.onAction) {
        self.onAction(endSlot);
    }
}

@end

#pragma mark - 2. Teardrop Selection Handle Views

@interface PianoTeardropVisualView : NSView
@property (nonatomic) TouchTeardropLayout teardropGeometry;
@property (nonatomic) BOOL handleActive;
@end

@implementation PianoTeardropVisualView

- (instancetype)initWithFrame:(NSRect)frameRect {
    self = [super initWithFrame:frameRect];
    if (self) self.wantsLayer = YES;
    return self;
}

- (void)setTeardropGeometry:(TouchTeardropLayout)teardropGeometry {
    _teardropGeometry = teardropGeometry;
    self.needsDisplay = YES;
}

- (void)setHandleActive:(BOOL)handleActive {
    if (_handleActive == handleActive) return;
    _handleActive = handleActive;
    self.needsDisplay = YES;
}

- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    const CGFloat cx = _teardropGeometry.localStemX;
    const CGFloat stemW = kTouchHandleStemW;
    const CGFloat stemH = MAX(14.0, _teardropGeometry.localStemHeight);
    const CGFloat stemY = _teardropGeometry.localStemBottom;
    const CGFloat scale = _handleActive ? 1.15 : 1.0;
    const CGFloat r = _teardropGeometry.bulbRadius * scale;
    const CGFloat bulbY = _teardropGeometry.localBulbCenterY;
    const CGFloat apexY = _teardropGeometry.localApexY;

    NSColor *blue = [NSColor colorWithSRGBRed:0.04 green:0.52 blue:1.0 alpha:1.0];

    [NSGraphicsContext saveGraphicsState];
    NSShadow *shadow = [NSShadow new];
    shadow.shadowColor = [NSColor colorWithWhite:0.0 alpha:0.24];
    shadow.shadowBlurRadius = 3.0;
    shadow.shadowOffset = NSMakeSize(0, -1);
    [shadow set];

    [blue setFill];
    NSRect stemRect = NSMakeRect(cx - stemW * 0.5, stemY, stemW, stemH);
    [[NSBezierPath bezierPathWithRoundedRect:stemRect xRadius:stemW * 0.5 yRadius:stemW * 0.5] fill];

    // Ergonomic teardrop droplet whose pointed apex meets the stem tip smoothly.
    NSBezierPath *drop = [NSBezierPath bezierPath];
    if (_teardropGeometry.isStart) {
        // Bulb above stem, apex pointing down at apexY.
        [drop moveToPoint:NSMakePoint(cx, apexY)];
        [drop curveToPoint:NSMakePoint(cx - r, bulbY)
             controlPoint1:NSMakePoint(cx - r * 0.55, apexY + (bulbY - apexY) * 0.35)
             controlPoint2:NSMakePoint(cx - r, bulbY - r * 0.45)];
        [drop appendBezierPathWithArcWithCenter:NSMakePoint(cx, bulbY) radius:r startAngle:180.0 endAngle:0.0 clockwise:YES];
        [drop curveToPoint:NSMakePoint(cx, apexY)
             controlPoint1:NSMakePoint(cx + r, bulbY - r * 0.45)
             controlPoint2:NSMakePoint(cx + r * 0.55, apexY + (bulbY - apexY) * 0.35)];
    } else {
        // Bulb below stem, apex pointing up at apexY.
        [drop moveToPoint:NSMakePoint(cx, apexY)];
        [drop curveToPoint:NSMakePoint(cx + r, bulbY)
             controlPoint1:NSMakePoint(cx + r * 0.55, apexY - (apexY - bulbY) * 0.35)
             controlPoint2:NSMakePoint(cx + r, bulbY + r * 0.45)];
        [drop appendBezierPathWithArcWithCenter:NSMakePoint(cx, bulbY) radius:r startAngle:0.0 endAngle:180.0 clockwise:YES];
        [drop curveToPoint:NSMakePoint(cx, apexY)
             controlPoint1:NSMakePoint(cx - r, bulbY + r * 0.45)
             controlPoint2:NSMakePoint(cx - r * 0.55, apexY - (apexY - bulbY) * 0.35)];
    }
    [drop closePath];
    [drop fill];
    [NSGraphicsContext restoreGraphicsState];

    [[NSColor colorWithWhite:1.0 alpha:0.82] setStroke];
    drop.lineWidth = 0.85;
    [drop stroke];
}

@end

@interface PianoHandleCaptureView : NSView
@property (nonatomic, copy) NSPoint (^caretMidLocalProvider)(void);
@property (nonatomic, copy, nullable) void (^onDragBegan)(void);
@property (nonatomic, copy, nullable) void (^onDragMoved)(NSPoint targetCaretScreenCocoa);
@property (nonatomic, copy, nullable) void (^onDragEnded)(void);
@property (nonatomic, copy, nullable) void (^onDragCancelled)(void);
- (void)beginAtScreen:(NSPoint)fingerScreen;
- (void)moveAtScreen:(NSPoint)fingerScreen isFinal:(BOOL)isFinal;
- (void)finishDrag;
- (void)cancelActiveDrag;
@end

@implementation PianoHandleCaptureView {
    BOOL _dragging;
    BOOL _pastDeadzone;
    id<NSCopying> _touchId;
    NSTimeInterval _lastTouchTime;
    NSTimeInterval _lastDeliverTime;
    NSPoint _startFingerScreen;
    NSPoint _startCaretScreen;
}

- (instancetype)initWithFrame:(NSRect)frameRect {
    self = [super initWithFrame:frameRect];
    if (self) {
        self.wantsLayer = YES;
        self.layer.backgroundColor = NSColor.clearColor.CGColor;
        self.allowedTouchTypes = NSTouchTypeMaskDirect;
    }
    return self;
}

- (BOOL)acceptsFirstMouse:(NSEvent *)event { (void)event; return YES; }

- (NSPoint)screenForLocal:(NSPoint)local {
    if (!self.window) return local;
    return [self.window convertPointToScreen:[self convertPoint:local toView:nil]];
}

- (void)beginAtScreen:(NSPoint)fingerScreen {
    if (!self.window.isVisible) return;
    const NSPoint localCaret = self.caretMidLocalProvider ? self.caretMidLocalProvider() : NSMakePoint(22, 29);
    _startCaretScreen = [self screenForLocal:localCaret];
    _startFingerScreen = fingerScreen;
    _dragging = YES;
    _pastDeadzone = NO;
    _lastDeliverTime = 0;
    if (self.onDragBegan) self.onDragBegan();
}

- (void)moveAtScreen:(NSPoint)fingerScreen isFinal:(BOOL)isFinal {
    if (!_dragging) return;
    const CGFloat dx = fingerScreen.x - _startFingerScreen.x;
    const CGFloat dy = fingerScreen.y - _startFingerScreen.y;
    if (!_pastDeadzone) {
        if (hypot(dx, dy) < 4.5) return;
        _pastDeadzone = YES;
    }
    const NSTimeInterval now = NSProcessInfo.processInfo.systemUptime;
    if (!isFinal && (now - _lastDeliverTime) < 0.024) return;
    _lastDeliverTime = now;
    if (self.onDragMoved) self.onDragMoved(NSMakePoint(_startCaretScreen.x + dx, _startCaretScreen.y + dy));
}

- (void)finishDrag {
    if (_dragging) {
        _dragging = NO;
        _pastDeadzone = NO;
        if (self.onDragEnded) self.onDragEnded();
    }
}

- (void)cancelActiveDrag {
    _touchId = nil;
    _dragging = NO;
    _pastDeadzone = NO;
}

- (void)touchesBeganWithEvent:(NSEvent *)event {
    if ([event touchesMatchingPhase:NSTouchPhaseTouching inView:nil].count >= 2) {
        [self cancelActiveDrag];
        if (self.onDragCancelled) self.onDragCancelled();
        return;
    }
    NSTouch *t = [event touchesMatchingPhase:NSTouchPhaseBegan inView:self].anyObject;
    if (!t) return;
    _touchId = (id<NSCopying>)t.identity;
    _lastTouchTime = NSProcessInfo.processInfo.systemUptime;
    [self beginAtScreen:[self screenForLocal:[t locationInView:self]]];
}

- (void)touchesMovedWithEvent:(NSEvent *)event {
    if ([event touchesMatchingPhase:NSTouchPhaseTouching inView:nil].count >= 2) {
        [self cancelActiveDrag];
        if (self.onDragCancelled) self.onDragCancelled();
        return;
    }
    if (!_touchId) return;
    for (NSTouch *t in [event touchesMatchingPhase:NSTouchPhaseMoved inView:self]) {
        if ([(NSObject *)t.identity isEqual:_touchId]) {
            _lastTouchTime = NSProcessInfo.processInfo.systemUptime;
            [self moveAtScreen:[self screenForLocal:[t locationInView:self]] isFinal:NO];
            break;
        }
    }
}

- (void)touchesEndedWithEvent:(NSEvent *)event {
    if (!_touchId) return;
    for (NSTouch *t in [event touchesMatchingPhase:NSTouchPhaseEnded inView:self]) {
        if ([(NSObject *)t.identity isEqual:_touchId]) {
            _touchId = nil;
            _lastTouchTime = NSProcessInfo.processInfo.systemUptime;
            [self moveAtScreen:[self screenForLocal:[t locationInView:self]] isFinal:YES];
            if (_dragging) {
                _dragging = NO;
                _pastDeadzone = NO;
                if (self.onDragEnded) self.onDragEnded();
            }
            break;
        }
    }
}

- (void)touchesCancelledWithEvent:(NSEvent *)event {
    (void)event;
    [self cancelActiveDrag];
    if (self.onDragCancelled) self.onDragCancelled();
}

- (void)mouseDown:(NSEvent *)event {
    if (event.CGEvent && CGEventGetIntegerValueField(event.CGEvent, kCGEventSourceUserData) == kPianoAssistSyntheticTag) return;
    if (NSProcessInfo.processInfo.systemUptime - _lastTouchTime < 0.30) return;
    [self beginAtScreen:[self screenForLocal:[self convertPoint:event.locationInWindow fromView:nil]]];
}

- (void)mouseDragged:(NSEvent *)event {
    if (event.CGEvent && CGEventGetIntegerValueField(event.CGEvent, kCGEventSourceUserData) == kPianoAssistSyntheticTag) return;
    if (NSProcessInfo.processInfo.systemUptime - _lastTouchTime < 0.30) return;
    [self moveAtScreen:[self screenForLocal:[self convertPoint:event.locationInWindow fromView:nil]] isFinal:NO];
}

- (void)mouseUp:(NSEvent *)event {
    if (event.CGEvent && CGEventGetIntegerValueField(event.CGEvent, kCGEventSourceUserData) == kPianoAssistSyntheticTag) return;
    if (_touchId || NSProcessInfo.processInfo.systemUptime - _lastTouchTime < 0.30) return;
    [self moveAtScreen:[self screenForLocal:[self convertPoint:event.locationInWindow fromView:nil]] isFinal:YES];
    if (_dragging) {
        _dragging = NO;
        _pastDeadzone = NO;
        if (self.onDragEnded) self.onDragEnded();
    }
}

@end

#pragma mark - 3. 3-Finger Fullscreen Pull Pill View

@interface PianoPullPillStatusView : NSView
@property (nonatomic) BOOL readyToExit;
@end

@implementation PianoPullPillStatusView

- (void)setReadyToExit:(BOOL)readyToExit {
    if (_readyToExit == readyToExit) return;
    _readyToExit = readyToExit;
    self.needsDisplay = YES;
}

- (NSView *)hitTest:(NSPoint)point { (void)point; return nil; }

- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    if (_readyToExit) {
        [[NSColor.controlAccentColor colorWithAlphaComponent:0.20] setFill];
        NSRect inset = NSInsetRect(self.bounds, 2, 2);
        [[NSBezierPath bezierPathWithRoundedRect:inset xRadius:NSHeight(inset) * 0.5 yRadius:NSHeight(inset) * 0.5] fill];
    }
    NSString *sym = _readyToExit ? @"arrow.down.right.and.arrow.up.left" : @"chevron.compact.down";
    NSString *title = _readyToExit ? @"松手退出全屏" : @"松手分屏 · 继续下滑退出全屏";
    NSColor *fg = _readyToExit ? NSColor.controlAccentColor : [NSColor.labelColor colorWithAlphaComponent:0.92];
    NSFont *font = [NSFont systemFontOfSize:13.0 weight:NSFontWeightSemibold];
    NSDictionary *attrs = @{NSFontAttributeName: font, NSForegroundColorAttributeName: fg};
    const NSSize tsz = [title sizeWithAttributes:attrs];

    NSImageSymbolConfiguration *cfg = [[NSImageSymbolConfiguration configurationWithPointSize:12.5 weight:NSFontWeightSemibold]
        configurationByApplyingConfiguration:[NSImageSymbolConfiguration configurationWithHierarchicalColor:fg]];
    NSImage *icon = [[NSImage imageWithSystemSymbolName:sym accessibilityDescription:title] imageWithSymbolConfiguration:cfg];
    const CGFloat iconW = icon ? icon.size.width + 6.0 : 0.0;
    const CGFloat startX = round((NSWidth(self.bounds) - (iconW + tsz.width)) * 0.5);
    if (icon) {
        [icon drawInRect:NSMakeRect(startX, round((NSHeight(self.bounds) - icon.size.height) * 0.5), icon.size.width, icon.size.height)];
    }
    [title drawAtPoint:NSMakePoint(startX + iconW, round((NSHeight(self.bounds) - tsz.height) * 0.5)) withAttributes:attrs];
}

@end

#pragma mark - WebKit / HIServices AXTextMarker Dynamic Helpers

typedef CFTypeRef (*PianoAXCopyMarkerFn)(CFTypeRef);
typedef CFTypeRef (*PianoAXCreateMarkerRangeFn)(CFAllocatorRef, CFTypeRef, CFTypeRef);

static PianoAXCopyMarkerFn pianoAXCopyStartMarker(void) {
    static PianoAXCopyMarkerFn fn = NULL;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *h = dlopen("/System/Library/Frameworks/ApplicationServices.framework/ApplicationServices", RTLD_LAZY);
        if (h) fn = (PianoAXCopyMarkerFn)dlsym(h, "AXTextMarkerRangeCopyStartMarker");
    });
    return fn;
}

static PianoAXCopyMarkerFn pianoAXCopyEndMarker(void) {
    static PianoAXCopyMarkerFn fn = NULL;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *h = dlopen("/System/Library/Frameworks/ApplicationServices.framework/ApplicationServices", RTLD_LAZY);
        if (h) fn = (PianoAXCopyMarkerFn)dlsym(h, "AXTextMarkerRangeCopyEndMarker");
    });
    return fn;
}

static PianoAXCreateMarkerRangeFn pianoAXCreateMarkerRange(void) {
    static PianoAXCreateMarkerRangeFn fn = NULL;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *h = dlopen("/System/Library/Frameworks/ApplicationServices.framework/ApplicationServices", RTLD_LAZY);
        if (h) fn = (PianoAXCreateMarkerRangeFn)dlsym(h, "AXTextMarkerRangeCreate");
    });
    return fn;
}

#pragma mark - 4. PianoTouchAssist Implementation

typedef NS_ENUM(NSInteger, PianoAXHandleKind) {
    PianoAXHandleNone = 0,
    PianoAXHandleCFRange = 1,
    PianoAXHandleWebMarker = 2,
};

@implementation PianoTouchAssist {
    BOOL _liveMonitors;
    BOOL _away;
    BOOL _desktopAxes;
    uint32_t _mockTouchMode;
    BOOL _mockSecureInput;

    // HID digitizer & pointer takeover monitors
    IOHIDManagerRef _hidManager;
    NSMutableSet<NSValue *> *_pointerDevices;
    uint8_t _screenReportBuf[128];
    IOHIDDeviceRef _screenDevice;
    NSArray *_globalEventMonitors;
    id _appActivateObserver;
    id _spaceChangeObserver;

    // Pure-C state machines
    TouchSelectionTracker _selTracker;
    BOOL _fingerThere;
    NSPoint _cameDown;
    NSTimeInterval _cameDownAt;   // since the system started, 0: none yet
    TouchFsPull _fsPull;

    // Two fingers sideways: what the trackpad sends for it, to the window below them
    TouchSwipe _swipe;
    enum { PianoSwipeIdle, PianoSwipeAsking, PianoSwipeGoing } _swipeState;
    unsigned _swipeGen;
    BOOL _swipeLifted;      // before the answer
    float _swipeWaiting;    // how far they went before the answer
    float _swipeWay;        // how far they went in all
    CGPoint _swipeAt;
    PianoSwipeWindow _swipeWindow;

    // Action Bar UI
    PianoAssistPanel *_actionBarPanel;
    NSView *_actionBarHost;
    NSMutableArray<PianoOverlayButton *> *_actionButtons;
    NSMutableArray<NSString *> *_actionTitles;
    NSMutableArray<NSView *> *_actionDividers;
    unsigned _barAutoHideGen;

    // Teardrop Handle UI
    PianoAssistPanel *_startVisualPanel;
    PianoAssistPanel *_endVisualPanel;
    PianoTeardropVisualView *_startVisualView;
    PianoTeardropVisualView *_endVisualView;
    PianoAssistPanel *_startTouchPanel;
    PianoAssistPanel *_endTouchPanel;
    PianoHandleCaptureView *_startTouchView;
    PianoHandleCaptureView *_endTouchView;
    BOOL _draggingHandle;
    BOOL _draggingIsStart;
    CFIndex _dragAnchorIndex;      // the selection's other end while a handle is dragged: it stays when the handles cross
    CFTypeRef _dragAnchorMarker;

    // Live AX selection target (serial queue)
    dispatch_queue_t _axQueue;
    unsigned _axReadGen;
    PianoAXHandleKind _handleKind;
    AXUIElementRef _activeAXElement;
    CFRange _activeCFRange;
    CFTypeRef _activeStartMarker;
    CFTypeRef _activeEndMarker;
    pid_t _activeSelectionPid;
    AXObserverRef _appAXObserver;
    pid_t _observedPid;

    // Fullscreen 3-finger pull UI & state
    PianoAssistPanel *_fsPanel;
    NSView *_fsHost;
    PianoPullPillStatusView *_pullStatusView;
    NSView *_splitCardContainer;
    NSMutableArray<PianoOverlayButton *> *_splitButtons;
    BOOL _fsPulling;
    BOOL _fsExpanded;
    unsigned _fsAutoHideGen;
    BOOL _isFullScreen;
    BOOL _isNativeAXFullScreen;
    pid_t _fullScreenPid;
    NSRect _fullScreenFrame;
    NSRect _fullScreenVisibleFrame;
    BOOL _usingMockFullScreen;
    BOOL _fsRefreshRunning, _fsRefreshAgain;
}

- (instancetype)initWithLiveMonitors:(BOOL)liveMonitors {
    self = [super init];
    if (self) {
        _liveMonitors = liveMonitors && geteuid() >= kTouchFirstUserId;
        _pointerDevices = [NSMutableSet new];
        _actionButtons = [NSMutableArray new];
        _actionTitles = [NSMutableArray new];
        _actionDividers = [NSMutableArray new];
        _splitButtons = [NSMutableArray new];
        _axQueue = dispatch_queue_create("com.unixnu.piano-osk.assist-ax", DISPATCH_QUEUE_SERIAL);
        touch_sel_tracker_init(&_selTracker);
        memset(&_fsPull, 0, sizeof(_fsPull));

        [self buildSelectionUI];
        [self buildFullScreenUI];

        if (_liveMonitors) {
            [self startLiveMonitors];
        }
    }
    return self;
}

- (void)dealloc {
    [self clearSavedAXTarget];
    [self detachAXObserver];
    if (_hidManager) {
        IOHIDManagerClose(_hidManager, kIOHIDOptionsTypeNone);
        CFRelease(_hidManager);
        _hidManager = NULL;
    }
    for (id mon in _globalEventMonitors) [NSEvent removeMonitor:mon];
    if (_appActivateObserver) [NSWorkspace.sharedWorkspace.notificationCenter removeObserver:_appActivateObserver];
    if (_spaceChangeObserver) [NSWorkspace.sharedWorkspace.notificationCenter removeObserver:_spaceChangeObserver];
}

- (NSPanel *)actionBarPanel { return _actionBarPanel; }
- (NSPanel *)startHandleVisualPanel { return _startVisualPanel; }
- (NSPanel *)endHandleVisualPanel { return _endVisualPanel; }
- (NSPanel *)fullScreenPanel { return _fsPanel; }
- (BOOL)isSelectionBarVisible { return _actionBarPanel.isVisible; }
- (BOOL)areHandlesVisible { return _startVisualPanel.isVisible || _endVisualPanel.isVisible; }
- (BOOL)isFullScreenPullVisible { return _fsPanel.isVisible && _fsPulling; }
- (BOOL)isFullScreenCardExpanded { return _fsPanel.isVisible && _fsExpanded; }
- (NSArray<NSString *> *)currentActionBarTitles { return [_actionTitles copy]; }

- (void)clearSavedAXTarget {
    _handleKind = PianoAXHandleNone;
    if (_activeAXElement) { CFRelease(_activeAXElement); _activeAXElement = NULL; }
    if (_activeStartMarker) { CFRelease(_activeStartMarker); _activeStartMarker = NULL; }
    if (_activeEndMarker) { CFRelease(_activeEndMarker); _activeEndMarker = NULL; }
    if (_dragAnchorMarker) { CFRelease(_dragAnchorMarker); _dragAnchorMarker = NULL; }
}

- (BOOL)secureInput { return _liveMonitors ? IsSecureEventInputEnabled() : _mockSecureInput; }

- (BOOL)allowed {
    return touch_assist_allowed(geteuid(), _away, [self secureInput], _liveMonitors ? pianoTouchMode() : _mockTouchMode);
}

- (void)setMockTouchMode:(uint32_t)touchMode secureInput:(BOOL)secureInput {
    _mockTouchMode = touchMode;
    _mockSecureInput = secureInput;
}

- (void)forgetTouches {
    [self dismissOverlays];
    [self cancelSwipe];
    memset(&_swipe, 0, sizeof(_swipe));
    touch_sel_tracker_init(&_selTracker);
    touch_fs_pull_reset(&_fsPull);
}

#pragma mark - UI Construction

- (void)buildSelectionUI {
    const NSRect barRect = NSMakeRect(0, 0, 260, kTouchActionBarHeight);
    _actionBarPanel = [[PianoAssistPanel alloc] initWithContentRect:barRect];
    if (!_liveMonitors) _actionBarPanel.suppressOrderFront = YES;
    NSView *host = nil;
    NSView *glass = pianoMakeLiquidGlassView(barRect, kTouchActionBarHeight * 0.5, &host);
    _actionBarHost = host;
    _actionBarPanel.contentView = glass;
    __weak typeof(self) weakSelf = self;
    _actionBarPanel.onGestureInterrupt = ^{
        [weakSelf injectScrollOrKey];
    };

    const NSRect hRect = NSMakeRect(0, 0, kTouchHandlePanelW, kTouchHandlePanelH);
    _startVisualPanel = [[PianoAssistPanel alloc] initWithContentRect:hRect];
    _endVisualPanel = [[PianoAssistPanel alloc] initWithContentRect:hRect];
    _startTouchPanel = [[PianoAssistPanel alloc] initWithContentRect:hRect];
    _endTouchPanel = [[PianoAssistPanel alloc] initWithContentRect:hRect];
    for (PianoAssistPanel *p in @[_startVisualPanel, _endVisualPanel, _startTouchPanel, _endTouchPanel]) {
        p.hasShadow = NO;
        if (!_liveMonitors) p.suppressOrderFront = YES;
        p.onGestureInterrupt = ^{ [weakSelf injectScrollOrKey]; };
    }
    _startVisualPanel.ignoresMouseEvents = YES;
    _endVisualPanel.ignoresMouseEvents = YES;

    _startVisualView = [[PianoTeardropVisualView alloc] initWithFrame:hRect];
    _endVisualView = [[PianoTeardropVisualView alloc] initWithFrame:hRect];
    _startVisualPanel.contentView = _startVisualView;
    _endVisualPanel.contentView = _endVisualView;

    _startTouchView = [[PianoHandleCaptureView alloc] initWithFrame:hRect];
    _endTouchView = [[PianoHandleCaptureView alloc] initWithFrame:hRect];
    _startTouchPanel.contentView = _startTouchView;
    _endTouchPanel.contentView = _endTouchView;

    [self wireHandleView:_startTouchView visual:_startVisualView isStart:YES];
    [self wireHandleView:_endTouchView visual:_endVisualView isStart:NO];
}

- (void)wireHandleView:(PianoHandleCaptureView *)touchView visual:(PianoTeardropVisualView *)visualView isStart:(BOOL)isStart {
    __weak PianoTeardropVisualView *weakVis = visualView;
    __weak typeof(self) weakSelf = self;
    touchView.caretMidLocalProvider = ^NSPoint{
        PianoTeardropVisualView *v = weakVis;
        if (!v) return NSMakePoint(22, 29);
        return NSMakePoint(v.teardropGeometry.localStemX,
                           v.teardropGeometry.localStemBottom + v.teardropGeometry.localStemHeight * 0.5);
    };
    touchView.onDragBegan = ^{
        PianoTouchAssist *s = weakSelf;
        if (!s) return;
        s->_draggingHandle = YES;
        s->_draggingIsStart = isStart;
        ++s->_axReadGen;  // a look still under way would replace the selection being dragged
        s->_dragAnchorIndex = s->_activeCFRange.location + (isStart ? s->_activeCFRange.length : 0);
        CFTypeRef other = isStart ? s->_activeEndMarker : s->_activeStartMarker;
        if (other) CFRetain(other);
        if (s->_dragAnchorMarker) CFRelease(s->_dragAnchorMarker);
        s->_dragAnchorMarker = other;
        weakVis.handleActive = YES;
        [s hideActionBarOnly];
    };
    touchView.onDragMoved = ^(NSPoint targetCaretCocoa) {
        [weakSelf updateHandleDragToScreenCocoa:targetCaretCocoa isStart:isStart];
    };
    touchView.onDragEnded = ^{
        PianoTouchAssist *s = weakSelf;
        if (!s) return;
        s->_draggingHandle = NO;
        weakVis.handleActive = NO;
        [s syncHandleTouchPanelsToVisual];
        if (s->_liveMonitors) {
            [s scheduleSelectionInspectAtPoint:[s midTopOfVisibleHandles] delay:0.08];
        }
    };
    touchView.onDragCancelled = ^{
        PianoTouchAssist *s = weakSelf;
        if (!s) return;
        s->_draggingHandle = NO;
        weakVis.handleActive = NO;
        [s hideSelectionUI];
    };
}

- (void)buildFullScreenUI {
    const NSRect pullRect = NSMakeRect(0, 0, 244, 38);
    _fsPanel = [[PianoAssistPanel alloc] initWithContentRect:pullRect];
    if (!_liveMonitors) _fsPanel.suppressOrderFront = YES;
    NSView *host = nil;
    NSView *glass = pianoMakeLiquidGlassView(pullRect, 19.0, &host);
    _fsHost = host;
    _fsPanel.contentView = glass;

    _pullStatusView = [[PianoPullPillStatusView alloc] initWithFrame:host.bounds];
    _pullStatusView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    [host addSubview:_pullStatusView];

    _splitCardContainer = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 264, 134)];
    _splitCardContainer.hidden = YES;
    [host addSubview:_splitCardContainer];

    struct {
        NSString *title;
        NSString *symbol;
        TouchFsTileKind kind;
        NSRect frame;
        BOOL emph;
    } const kItems[4] = {
        {@"左半屏", @"rectangle.lefthalf.inset.filled", TOUCH_TILE_LEFT_HALF, NSMakeRect(10, 72, 78, 48), NO},
        {@"右半屏", @"rectangle.righthalf.inset.filled", TOUCH_TILE_RIGHT_HALF, NSMakeRect(93, 72, 78, 48), NO},
        {@"填充", @"rectangle.inset.filled", TOUCH_TILE_FILL, NSMakeRect(176, 72, 78, 48), NO},
        {@"退出全屏", @"arrow.down.right.and.arrow.up.left", TOUCH_TILE_EXIT_ONLY, NSMakeRect(10, 12, 244, 44), YES},
    };
    __weak typeof(self) weakSelf = self;
    for (unsigned i = 0; i < 4; ++i) {
        TouchFsTileKind kind = kItems[i].kind;
        PianoOverlayButton *btn = [[PianoOverlayButton alloc] initWithFrame:kItems[i].frame
                                                                      title:kItems[i].title
                                                                     symbol:kItems[i].symbol];
        btn.emphasized = kItems[i].emph;
        btn.onTap = ^{
            [weakSelf tapFullScreenTileKind:kind];
        };
        btn.onMultiTouchCancel = ^{
            [weakSelf hideFullScreenUI];
        };
        [_splitCardContainer addSubview:btn];
        [_splitButtons addObject:btn];
    }
}

#pragma mark - Session & Overlay Dismissal

- (void)setSessionAway:(BOOL)away {
    _away = away;
    if (away) {
        [self forgetTouches];
    } else if (_liveMonitors) {
        [self attachFrontAppObserver];
        [self refreshFullScreenStateAsync];
    }
}

- (void)notifyKeyboardTyped {
    touch_sel_tracker_on_scroll_or_key(&_selTracker);
    [self hideSelectionUI];
}

- (void)dismissOverlays {
    ++_axReadGen;
    [self hideSelectionUI];
    [self hideFullScreenUI];
}

- (void)hideActionBarOnly {
    ++_barAutoHideGen;
    if (_actionBarPanel.isVisible) [_actionBarPanel orderOut:nil];
}

- (void)hideSelectionUI {
    [self hideActionBarOnly];
    [_startTouchView cancelActiveDrag];
    [_endTouchView cancelActiveDrag];
    _draggingHandle = NO;
    _startVisualView.handleActive = NO;
    _endVisualView.handleActive = NO;
    for (PianoAssistPanel *p in @[_startVisualPanel, _endVisualPanel, _startTouchPanel, _endTouchPanel]) {
        if (p.isVisible) [p orderOut:nil];
    }
    _startTouchPanel.ignoresMouseEvents = NO;
    _endTouchPanel.ignoresMouseEvents = NO;
}

- (void)hideFullScreenUI {
    ++_fsAutoHideGen;
    _fsPulling = NO;
    _fsExpanded = NO;
    touch_fs_pull_reset(&_fsPull);
    if (_fsPanel.isVisible) [_fsPanel orderOut:nil];
}

- (BOOL)pointInsideOwnOverlays:(NSPoint)cocoaPt {
    if (_actionBarPanel.isVisible && NSPointInRect(cocoaPt, NSInsetRect(_actionBarPanel.frame, -4, -4))) return YES;
    if (_startTouchPanel.isVisible && NSPointInRect(cocoaPt, NSInsetRect(_startTouchPanel.frame, -8, -8))) return YES;
    if (_endTouchPanel.isVisible && NSPointInRect(cocoaPt, NSInsetRect(_endTouchPanel.frame, -8, -8))) return YES;
    if (_fsPanel.isVisible && NSPointInRect(cocoaPt, NSInsetRect(_fsPanel.frame, -4, -4))) return YES;
    if (self.keyboardFrameProvider) {
        NSRect kf = self.keyboardFrameProvider();
        if (!NSIsEmptyRect(kf) && NSPointInRect(cocoaPt, kf)) return YES;
    }
    return NO;
}

#pragma mark - Selection Presentation & Action Bar

- (void)presentSelectionInfo:(PianoSelectionInfo)info
              fallbackAnchor:(NSPoint)anchor
               onScreenFrame:(NSRect)screenFrame
                visibleFrame:(NSRect)visibleFrame {
    (void)screenFrame;
    if (![self allowed]) {
        [self hideSelectionUI];
        return;
    }
    if (!info.hasSelection && !(info.isEditable || info.canPaste)) {
        [self hideSelectionUI];
        return;
    }

    // 1. Build action bar items: 剪切 | 复制 | 粘贴 | 全选
    for (NSView *v in _actionButtons) [v removeFromSuperview];
    for (NSView *v in _actionDividers) [v removeFromSuperview];
    [_actionButtons removeAllObjects];
    [_actionTitles removeAllObjects];
    [_actionDividers removeAllObjects];

    NSMutableArray<NSDictionary *> *specs = [NSMutableArray new];
    if (info.hasSelection && (info.isEditable || info.canCut)) {
        [specs addObject:@{@"title": @"剪切", @"usage": @(0x1bu), @"keep": @NO}];
    }
    if (info.hasSelection) {
        [specs addObject:@{@"title": @"复制", @"usage": @(0x06u), @"keep": @NO}];
    }
    if (info.isEditable || info.canPaste) {
        [specs addObject:@{@"title": @"粘贴", @"usage": @(0x19u), @"keep": @NO}];
    }
    [specs addObject:@{@"title": @"全选", @"usage": @(0x04u), @"keep": @YES}];

    if (!specs.count) {
        [self hideSelectionUI];
        return;
    }

    // 2. Position teardrop selection handles when start/end carets are known.
    BOOL handlesShown = NO;
    CGFloat minY = anchor.y;
    CGFloat maxY = anchor.y;
    CGFloat centerX = anchor.x;

    if (info.hasSelection && (info.hasStartCaret || info.hasEndCaret)) {
        handlesShown = YES;
        if (info.hasStartCaret) {
            TouchTeardropLayout lg = touch_teardrop_layout(pianoToTouchRect(info.startCaretCocoa), true);
            _startVisualView.teardropGeometry = lg;
            const NSRect pf = pianoToNSRect(lg.panelFrame);
            [_startVisualPanel setFrame:pf display:YES];
            [_startVisualPanel orderFrontRegardless];
            if (!_draggingHandle) {
                [_startTouchPanel setFrame:pf display:NO];
                [_startTouchPanel orderFrontRegardless];
            }
            minY = NSMinY(info.startCaretCocoa);
            maxY = NSMaxY(info.startCaretCocoa);
            centerX = NSMinX(info.startCaretCocoa);
        } else {
            [_startVisualPanel orderOut:nil];
            if (!_draggingHandle) [_startTouchPanel orderOut:nil];
        }

        if (info.hasEndCaret) {
            TouchTeardropLayout rg = touch_teardrop_layout(pianoToTouchRect(info.endCaretCocoa), false);
            _endVisualView.teardropGeometry = rg;
            const NSRect pf = pianoToNSRect(rg.panelFrame);
            [_endVisualPanel setFrame:pf display:YES];
            [_endVisualPanel orderFrontRegardless];
            if (!_draggingHandle) {
                [_endTouchPanel setFrame:pf display:NO];
                [_endTouchPanel orderFrontRegardless];
            }
            if (info.hasStartCaret) {
                minY = MIN(minY, NSMinY(info.endCaretCocoa));
                maxY = MAX(maxY, NSMaxY(info.endCaretCocoa));
                centerX = (NSMinX(info.startCaretCocoa) + NSMaxX(info.endCaretCocoa)) * 0.5;
            } else {
                minY = NSMinY(info.endCaretCocoa);
                maxY = NSMaxY(info.endCaretCocoa);
                centerX = NSMaxX(info.endCaretCocoa);
            }
        } else {
            [_endVisualPanel orderOut:nil];
            if (!_draggingHandle) [_endTouchPanel orderOut:nil];
        }
    } else {
        for (PianoAssistPanel *p in @[_startVisualPanel, _endVisualPanel, _startTouchPanel, _endTouchPanel]) {
            if (p.isVisible) [p orderOut:nil];
        }
    }

    if (info.hasExactTopCenter) {
        centerX = info.exactTopCenterCocoa.x;
        maxY = MAX(maxY, info.exactTopCenterCocoa.y);
    }

    // 3. Lay out Liquid Glass action buttons horizontally.
    const CGFloat padX = 8.0;
    CGFloat x = padX;
    __weak typeof(self) weakSelf = self;
    NSFont *font = [NSFont systemFontOfSize:13.5 weight:NSFontWeightMedium];
    for (NSUInteger i = 0; i < specs.count; ++i) {
        if (i > 0) {
            NSView *div = [[NSView alloc] initWithFrame:NSMakeRect(x, 11, 0.5, kTouchActionBarHeight - 22)];
            div.wantsLayer = YES;
            div.layer.backgroundColor = [NSColor.labelColor colorWithAlphaComponent:0.16].CGColor;
            [_actionBarHost addSubview:div];
            [_actionDividers addObject:div];
            x += 1.0;
        }
        NSString *title = specs[i][@"title"];
        const uint8_t usage = (uint8_t)[specs[i][@"usage"] unsignedCharValue];
        const BOOL keepOpen = [specs[i][@"keep"] boolValue];
        const CGFloat textW = ceil([title sizeWithAttributes:@{NSFontAttributeName: font}].width);
        const CGFloat btnW = MAX(56.0, textW + 24.0);
        PianoOverlayButton *btn = [[PianoOverlayButton alloc] initWithFrame:NSMakeRect(x, 0, btnW, kTouchActionBarHeight)
                                                                      title:title
                                                                     symbol:nil];
        btn.onTap = ^{
            PianoTouchAssist *s = weakSelf;
            if (!s) return;
            if (s->_away || [s secureInput]) {
                [s hideSelectionUI];
                return;
            }
            if (s.sendShortcut) s.sendShortcut(0x08, usage);  // Left Command + X / C / V / A
            if (keepOpen) {
                if (s->_liveMonitors) [s scheduleSelectionInspectAtPoint:NSMakePoint(centerX, maxY) delay:0.10];
            } else {
                [s hideSelectionUI];
            }
        };
        btn.onMultiTouchCancel = ^{
            [weakSelf injectScrollOrKey];
        };
        [_actionBarHost addSubview:btn];
        [_actionButtons addObject:btn];
        [_actionTitles addObject:title];
        x += btnW;
    }
    const CGFloat totalW = x + padX;

    NSRect kbdRect = self.keyboardFrameProvider ? self.keyboardFrameProvider() : NSZeroRect;
    TouchRect barFrame = touch_selection_bar_frame((float)centerX,
                                                   (float)minY,
                                                   (float)maxY,
                                                   (float)totalW,
                                                   kTouchActionBarHeight,
                                                   handlesShown,
                                                   pianoToTouchRect(visibleFrame),
                                                   pianoToTouchRect(kbdRect),
                                                   !NSIsEmptyRect(kbdRect));
    NSView *newHost = nil;
    NSView *newGlass = pianoMakeLiquidGlassView(NSMakeRect(0, 0, barFrame.w, barFrame.h), barFrame.h * 0.5, &newHost);
    for (NSView *sub in [_actionBarHost.subviews copy]) {
        [sub removeFromSuperview];
        [newHost addSubview:sub];
    }
    _actionBarHost = newHost;
    _actionBarPanel.contentView = newGlass;
    [_actionBarPanel setFrame:pianoToNSRect(barFrame) display:YES];
    [_actionBarPanel orderFrontRegardless];

    // One-shot 9 s idle auto-hide via dispatch_after (zero NSTimer).
    const unsigned myGen = ++_barAutoHideGen;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 9 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        PianoTouchAssist *s = weakSelf;
        if (s && s->_barAutoHideGen == myGen) [s hideSelectionUI];
    });
}

- (void)tapActionBarButtonAtIndex:(NSUInteger)index {
    if (index < _actionButtons.count && _actionButtons[index].onTap) {
        _actionButtons[index].onTap();
    }
}

- (void)beginHandleDrag:(BOOL)isStart atScreen:(NSPoint)fingerScreen {
    [(isStart ? _startTouchView : _endTouchView) beginAtScreen:fingerScreen];
}

- (void)moveHandleDrag:(BOOL)isStart toScreen:(NSPoint)fingerScreen isFinal:(BOOL)isFinal {
    [(isStart ? _startTouchView : _endTouchView) moveAtScreen:fingerScreen isFinal:isFinal];
}

- (void)endHandleDrag:(BOOL)isStart {
    [(isStart ? _startTouchView : _endTouchView) finishDrag];
}

- (void)syncHandleTouchPanelsToVisual {
    if (_startVisualPanel.isVisible) {
        [_startTouchPanel setFrame:_startVisualPanel.frame display:NO];
        [_startTouchPanel orderFrontRegardless];
    } else {
        [_startTouchPanel orderOut:nil];
    }
    if (_endVisualPanel.isVisible) {
        [_endTouchPanel setFrame:_endVisualPanel.frame display:NO];
        [_endTouchPanel orderFrontRegardless];
    } else {
        [_endTouchPanel orderOut:nil];
    }
}

- (NSPoint)midTopOfVisibleHandles {
    if (_startVisualPanel.isVisible && _endVisualPanel.isVisible) {
        return NSMakePoint((NSMidX(_startVisualPanel.frame) + NSMidX(_endVisualPanel.frame)) * 0.5,
                           MAX(NSMaxY(_startVisualPanel.frame), NSMaxY(_endVisualPanel.frame)));
    }
    if (_startVisualPanel.isVisible) return NSMakePoint(NSMaxX(_startVisualPanel.frame), NSMaxY(_startVisualPanel.frame));
    if (_endVisualPanel.isVisible) return NSMakePoint(NSMinX(_endVisualPanel.frame), NSMaxY(_endVisualPanel.frame));
    return NSEvent.mouseLocation;
}

#pragma mark - Touch & Pointer Event Injection / Routing

- (void)injectScreenReport:(const uint8_t *)report
                    length:(size_t)length
               screenFrame:(NSRect)screenFrame
                       now:(double)now {
    TouchContactPoint pts[kTouchHidScreenSlots];
    bool cancelled = false;
    const unsigned count = touch_parse_screen_report(report, length, pianoToTouchRect(screenFrame), self.reportRotation, pts, &cancelled);
    [self injectContacts:pts count:count cancelled:cancelled screenFrame:screenFrame now:now];
}

- (void)injectContacts:(const TouchContactPoint *)pts
                 count:(unsigned)count
             cancelled:(BOOL)cancelled
           screenFrame:(NSRect)screenFrame
                   now:(double)now {
    if (count && !_fingerThere) {
        _cameDown = NSMakePoint(pts[0].x, pts[0].y);
        _cameDownAt = NSProcessInfo.processInfo.systemUptime;
    }
    _fingerThere = count > 0 && !cancelled;
    // Also when it begins with a finger down: the lift would not come, and a bar would stay over a password field.
    if (cancelled || ![self allowed]) {
        [self forgetTouches];
        return;
    }

    // 1. 3-finger top-quarter fullscreen pull check (never interferes with 1 or 2 fingers!).
    if (_fsExpanded) {
        if (count >= 1 && !NSPointInRect(NSMakePoint(pts[0].x, pts[0].y), NSInsetRect(_fsPanel.frame, -6, -6))) {
            [self hideFullScreenUI];
        }
    } else if (_isFullScreen && NSEqualRects(screenFrame, _fullScreenFrame)) {
        float pullDy = 0.0f;
        bool readyToExit = false;
        const TouchFsEvent fsEv = touch_fs_pull_update(&_fsPull, pts, count, pianoToTouchRect(screenFrame),
                                                       true, now, &pullDy, &readyToExit);
        switch (fsEv) {
            case TOUCH_FS_PROGRESS:
                [self showFullScreenPullProgress:pullDy readyToExit:readyToExit onScreenFrame:screenFrame];
                break;
            case TOUCH_FS_EXIT_NOW:
                [self hideFullScreenUI];
                [self performFullScreenTile:TOUCH_TILE_EXIT_ONLY];
                break;
            case TOUCH_FS_SHOW_SPLIT_CARD:
                [self showFullScreenSplitCardOnScreenFrame:screenFrame];
                break;
            case TOUCH_FS_CANCEL:
                [self hideFullScreenUI];
                break;
            case TOUCH_FS_NONE:
                break;
        }
    }

    [self swipeContacts:pts count:count];

    // 2. Direct-touch text selection tracker.
    if (_draggingHandle) {
        touch_sel_tracker_follow(&_selTracker, count, now);
        return;
    }
    const TouchSelectionEvent selEv = touch_sel_tracker_on_touch(&_selTracker, pts, count, now);
    if (selEv == TOUCH_SEL_EVENT_DISMISS) {
        const NSPoint anchor = NSMakePoint(_selTracker.anchorX, _selTracker.anchorY);
        if (![self pointInsideOwnOverlays:anchor]) {
            [self hideSelectionUI];
        }
    } else if (selEv == TOUCH_SEL_EVENT_INSPECT_LIFT) {
        const NSPoint anchor = NSMakePoint(_selTracker.anchorX, _selTracker.anchorY);
        if ([self pointInsideOwnOverlays:anchor]) return;
        if (_liveMonitors) {
            [self scheduleSelectionInspectAtPoint:anchor delay:0.12];
        }
    }
}

- (BOOL)fingerCameDown:(NSPoint *)at {
    *at = _cameDown;
    return _cameDownAt > 0 && NSProcessInfo.processInfo.systemUptime - _cameDownAt < 2;
}

- (void)injectPointerMotion:(NSPoint)cursorPt buttonOrWheel:(BOOL)buttonOrWheel now:(double)now {
    const TouchSelectionEvent ev = touch_sel_tracker_on_pointer(&_selTracker,
                                                                (float)cursorPt.x,
                                                                (float)cursorPt.y,
                                                                buttonOrWheel,
                                                                now);
    if (ev == TOUCH_SEL_EVENT_DISMISS) {
        [self hideSelectionUI];
    }
}

- (void)injectScrollOrKey {
    touch_sel_tracker_on_scroll_or_key(&_selTracker);
    [self hideSelectionUI];
    if (_fsExpanded) [self hideFullScreenUI];
}

#pragma mark - Two fingers sideways: the trackpad's swipe between pages

- (void)swipeContacts:(const TouchContactPoint *)pts count:(unsigned)count {
    float dx = 0;
    switch (touch_swipe_update(&_swipe, pts, count, &dx)) {
        case TOUCH_SWIPE_NONE:
            return;
        case TOUCH_SWIPE_ASK: {
            const NSPoint at = NSMakePoint((pts[0].x + pts[1].x) / 2, (pts[0].y + pts[1].y) / 2);
            // Touch Display › Swipe between pages, the user's own switch.
            if (@available(macOS 27, *)) if (!NSEvent.touchSwipeNavigationEnabled) return;
            if (_draggingHandle || [self pointInsideOwnOverlays:at]) return;
            _swipeState = PianoSwipeAsking, _swipeLifted = NO, _swipeWaiting = dx, _swipeWay = 0;
            _swipeAt = CGPointMake(at.x, pianoPrimaryScreenMaxY() - at.y);
            const CGPoint where = _swipeAt;
            const unsigned gen = ++_swipeGen;
            BOOL (^find)(CGPoint, PianoSwipeWindow *) = self.mockSwipeWindow ?: ^BOOL(CGPoint p, PianoSwipeWindow *w) { return pianoSwipeWindowAt(p, w); };
            dispatch_async(_axQueue, ^{
                PianoSwipeWindow window = {0};
                const BOOL found = find(where, &window);
                dispatch_async(dispatch_get_main_queue(), ^{ [self swipeAnswer:gen found:found window:window]; });
            });
            return;
        }
        case TOUCH_SWIPE_MOVE:
            if (_swipeState == PianoSwipeAsking) _swipeWaiting += dx;
            else if (_swipeState == PianoSwipeGoing) [self swipeMove:dx];
            return;
        case TOUCH_SWIPE_END:
            if (_swipeState == PianoSwipeAsking) _swipeLifted = YES;
            else if (_swipeState == PianoSwipeGoing) [self swipeEnd];
            return;
        case TOUCH_SWIPE_CANCEL:
            [self cancelSwipe];
            return;
    }
}

- (void)swipeAnswer:(unsigned)gen found:(BOOL)found window:(PianoSwipeWindow)window {
    if (gen != _swipeGen || _swipeState != PianoSwipeAsking) return;
    _swipeState = found ? PianoSwipeGoing : PianoSwipeIdle;
    if (!found) return;
    _swipeWindow = window;
    // The first event says which way; AppKit counts the distance from the gestures alone.
    [self sendSwipe:TOUCH_SCROLL_BEGAN dx:_swipeWaiting];
    [self sendSwipe:TOUCH_GESTURE_BEGAN dx:0];
    [self swipeMove:_swipeWaiting];
    if (_swipeLifted) [self swipeEnd];
}

- (void)swipeMove:(float)dx {
    _swipeWay += dx;
    [self sendSwipe:TOUCH_SCROLL_MOVED dx:dx];
    [self sendSwipe:TOUCH_GESTURE_MOVED dx:dx];
}

- (void)swipeEnd {
    [self sendSwipe:TOUCH_SCROLL_ENDED dx:0];
    [self sendSwipe:TOUCH_GESTURE_STILL dx:0];
    [self sendSwipe:TOUCH_GESTURE_ENDED dx:0];
    _swipeState = PianoSwipeIdle;
}

// Not a swipe after all: the page goes back where it was.
- (void)cancelSwipe {
    ++_swipeGen;
    if (_swipeState == PianoSwipeGoing) {
        [self swipeMove:-_swipeWay];
        [self swipeEnd];
    }
    _swipeState = PianoSwipeIdle;
}

- (void)sendSwipe:(TouchSwipePart)part dx:(float)dx {
    CGEventRef event = touch_swipe_event(part, dx, _swipeAt);
    if (!event) return;
    // Straight to the window, as WindowServer addresses it: its number, and the place from its top left corner. The pointer stays where it is.
    static void (*place)(CGEventRef, CGPoint);
    static dispatch_once_t once;
    dispatch_once(&once, ^{ place = (void (*)(CGEventRef, CGPoint))dlsym(RTLD_DEFAULT, "CGEventSetWindowLocation"); });
    CGEventSetIntegerValueField(event, kCGEventSourceUserData, kPianoAssistSyntheticTag);
    CGEventSetIntegerValueField(event, (CGEventField)51, _swipeWindow.number);
    if (place) place(event, CGPointMake(_swipeAt.x - _swipeWindow.origin.x, _swipeAt.y - _swipeWindow.origin.y));
    if (self.onMockSwipeEvent) self.onMockSwipeEvent(event, _swipeWindow.pid);
    else if (_liveMonitors) CGEventPostToPid(_swipeWindow.pid, event);
    CFRelease(event);
}

// What scrolls sideways follows the fingers already, and a web page has Apple's own swipe, with one finger.
+ (BOOL)swipeIsFreeOver:(NSArray<NSArray *> *)elements {
    for (NSArray *element in elements)
        if ([element[0] isEqual:@"AXWebArea"] || [element[1] boolValue]) return NO;
    return elements.count > 0;
}

static BOOL pianoSwipeWindowAt(CGPoint at, PianoSwipeWindow *window) {
    if (!AXIsProcessTrusted()) return NO;
    *window = (PianoSwipeWindow){0};
    // The front window there, an application's: below the Dock, which has a clear one over the whole screen.
    for (NSDictionary *info in CFBridgingRelease(CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly, kCGNullWindowID))) {
        const int layer = [info[(__bridge id)kCGWindowLayer] intValue];
        CGRect frame = CGRectNull;
        if (layer < 0 || layer >= CGWindowLevelForKey(kCGDockWindowLevelKey) || ![info[(__bridge id)kCGWindowAlpha] doubleValue] ||
            !CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)info[(__bridge id)kCGWindowBounds], &frame) || !CGRectContainsPoint(frame, at)) continue;
        *window = (PianoSwipeWindow){[info[(__bridge id)kCGWindowOwnerPID] intValue], [info[(__bridge id)kCGWindowNumber] unsignedIntValue], frame.origin};
        break;
    }
    if (window->pid <= 0 || window->pid == getpid() ||
        pianoShouldIgnoreBundle([NSRunningApplication runningApplicationWithProcessIdentifier:window->pid].bundleIdentifier)) return NO;
    id app = CFBridgingRelease(AXUIElementCreateApplication(window->pid));
    AXUIElementSetMessagingTimeout((__bridge AXUIElementRef)app, 0.18f);
    AXUIElementRef hit = NULL;
    if (AXUIElementCopyElementAtPosition((__bridge AXUIElementRef)app, (float)at.x, (float)at.y, &hit) != kAXErrorSuccess || !hit) return NO;
    id (^attribute)(id, CFStringRef) = ^id(id of, CFStringRef name) {
        CFTypeRef value = NULL;
        AXUIElementSetMessagingTimeout((__bridge AXUIElementRef)of, 0.18f);
        return AXUIElementCopyAttributeValue((__bridge AXUIElementRef)of, name, &value) == kAXErrorSuccess ? CFBridgingRelease(value) : nil;
    };
    NSMutableArray<NSArray *> *elements = [NSMutableArray new];
    for (id up = CFBridgingRelease(hit); up && elements.count < 64; up = attribute(up, kAXParentAttribute)) {
        NSString *role = attribute(up, kAXRoleAttribute);
        if (!role || [role isEqual:(__bridge NSString *)kAXWindowRole]) break;
        id bar = [role isEqual:(__bridge NSString *)kAXScrollAreaRole] ? attribute(up, kAXHorizontalScrollBarAttribute) : nil;
        [elements addObject:@[role, @(bar && [attribute(bar, kAXEnabledAttribute) boolValue])]];
    }
    return [PianoTouchAssist swipeIsFreeOver:elements];
}

#pragma mark - 3-Finger Fullscreen Pull & Split Tiling UI

- (void)showFullScreenPullProgress:(float)dy readyToExit:(BOOL)readyToExit onScreenFrame:(NSRect)screenFrame {
    _fsPulling = YES;
    _fsExpanded = NO;
    _splitCardContainer.hidden = YES;
    _pullStatusView.hidden = NO;
    _pullStatusView.readyToExit = readyToExit;

    const CGFloat pillW = 244.0, pillH = 38.0;
    const CGFloat drop = touch_fs_rubber_band(dy);
    const CGFloat top = piano_island_below(20.0, 8.0, NSWidth(screenFrame), NSHeight(screenFrame));
    const NSRect target = NSMakeRect(round(NSMidX(screenFrame) - pillW * 0.5),
                                     round(NSMaxY(screenFrame) - pillH - top - drop),
                                     pillW, pillH);
    if (!NSEqualSizes(_fsPanel.frame.size, target.size)) {
        NSView *newHost = nil;
        NSView *newGlass = pianoMakeLiquidGlassView(NSMakeRect(0, 0, pillW, pillH), pillH * 0.5, &newHost);
        [_pullStatusView removeFromSuperview];
        [_splitCardContainer removeFromSuperview];
        _pullStatusView.frame = newHost.bounds;
        [newHost addSubview:_pullStatusView];
        [newHost addSubview:_splitCardContainer];
        _fsHost = newHost;
        _fsPanel.contentView = newGlass;
    }
    [_fsPanel setFrame:target display:YES];
    [_fsPanel orderFrontRegardless];
}

- (void)showFullScreenSplitCardOnScreenFrame:(NSRect)screenFrame {
    _fsPulling = NO;
    _fsExpanded = YES;
    const CGFloat cardW = 264.0, cardH = 134.0;
    const CGFloat top = piano_island_below(36.0, 8.0, NSWidth(screenFrame), NSHeight(screenFrame));
    const NSRect target = NSMakeRect(round(NSMidX(screenFrame) - cardW * 0.5),
                                     round(NSMaxY(screenFrame) - cardH - top),
                                     cardW, cardH);
    NSView *newHost = nil;
    NSView *newGlass = pianoMakeLiquidGlassView(NSMakeRect(0, 0, cardW, cardH), 20.0, &newHost);
    [_pullStatusView removeFromSuperview];
    [_splitCardContainer removeFromSuperview];
    _pullStatusView.hidden = YES;
    _splitCardContainer.frame = newHost.bounds;
    _splitCardContainer.hidden = NO;
    [newHost addSubview:_pullStatusView];
    [newHost addSubview:_splitCardContainer];
    _fsHost = newHost;
    _fsPanel.contentView = newGlass;
    [_fsPanel setFrame:target display:YES];
    [_fsPanel orderFrontRegardless];

    const unsigned myGen = ++_fsAutoHideGen;
    __weak typeof(self) weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 8 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        PianoTouchAssist *s = weakSelf;
        if (s && s->_fsAutoHideGen == myGen) [s hideFullScreenUI];
    });
}

- (void)setMockFullScreen:(BOOL)isFullScreen
                 nativeAX:(BOOL)nativeAX
                      pid:(pid_t)pid
              screenFrame:(NSRect)screenFrame
             visibleFrame:(NSRect)visibleFrame {
    _usingMockFullScreen = YES;
    _isFullScreen = isFullScreen;
    _isNativeAXFullScreen = nativeAX;
    _fullScreenPid = pid;
    _fullScreenFrame = screenFrame;
    _fullScreenVisibleFrame = visibleFrame;
    if (!isFullScreen) [self hideFullScreenUI];
}

- (void)tapFullScreenTileKind:(TouchFsTileKind)tileKind {
    [self hideFullScreenUI];
    [self performFullScreenTile:tileKind];
}

- (void)performFullScreenTile:(TouchFsTileKind)tileKind {
    const pid_t pid = _fullScreenPid;
    if (_usingMockFullScreen) {
        _isFullScreen = NO;
        if (self.onMockFullScreenAction) self.onMockFullScreenAction(tileKind, pid);
        return;
    }
    if (!_liveMonitors || pid <= 0 || ![self allowed] || !AXIsProcessTrusted()) return;
    NSRunningApplication *front = NSWorkspace.sharedWorkspace.frontmostApplication;
    if (!front || front.processIdentifier != pid) return;

    AXUIElementRef app = AXUIElementCreateApplication(pid);
    AXUIElementSetMessagingTimeout(app, 0.20f);
    AXUIElementRef win = [self copyPrimaryWindowOfApp:app];
    if (!win) {
        CFRelease(app);
        return;
    }

    if (_isNativeAXFullScreen) {
        Boolean settable = false;
        AXError err = kAXErrorAttributeUnsupported;
        if (AXUIElementIsAttributeSettable(win, CFSTR("AXFullScreen"), &settable) == kAXErrorSuccess && settable) {
            err = AXUIElementSetAttributeValue(win, CFSTR("AXFullScreen"), kCFBooleanFalse);
        }
        if (err != kAXErrorSuccess) {
            CFTypeRef btnRef = NULL;
            if (AXUIElementCopyAttributeValue(win, CFSTR("AXFullScreenButton"), &btnRef) == kAXErrorSuccess && btnRef) {
                if (CFGetTypeID(btnRef) == AXUIElementGetTypeID()) {
                    err = AXUIElementPerformAction((AXUIElementRef)btnRef, kAXPressAction);
                }
                CFRelease(btnRef);
            }
            if (err != kAXErrorSuccess && self.sendShortcut) {
                self.sendShortcut(0x09, 0x09);  // Control + Command + F
            }
        }
    } else {
        if (self.sendShortcut) self.sendShortcut(0x00, 0x29);  // Escape for borderless fullscreen
    }

    _isFullScreen = NO;
    if (tileKind != TOUCH_TILE_EXIT_ONLY) {
        const NSRect targetScreenFrame = _fullScreenFrame;
        [self waitAndApplyTile:tileKind pid:pid screenFrame:targetScreenFrame attempt:0];
    } else {
        [self scheduleFullScreenRefreshRetries];
    }
    CFRelease(win);
    CFRelease(app);
}

- (void)waitAndApplyTile:(TouchFsTileKind)tileKind pid:(pid_t)pid screenFrame:(NSRect)screenFrame attempt:(unsigned)attempt {
    if (attempt >= 18) {
        [self refreshFullScreenStateAsync];
        return;
    }
    __weak typeof(self) weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.14 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        PianoTouchAssist *s = weakSelf;
        if (!s || s->_away || NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier != pid) return;
        AXUIElementRef app = AXUIElementCreateApplication(pid);
        AXUIElementSetMessagingTimeout(app, 0.20f);
        AXUIElementRef win = [s copyPrimaryWindowOfApp:app];
        if (!win) {  // there may be none while the space goes away
            CFRelease(app);
            [s waitAndApplyTile:tileKind pid:pid screenFrame:screenFrame attempt:attempt + 1];
            return;
        }
        CFTypeRef fsRef = NULL;
        BOOL stillFS = NO;
        if (AXUIElementCopyAttributeValue(win, CFSTR("AXFullScreen"), &fsRef) == kAXErrorSuccess && fsRef) {
            if (CFGetTypeID(fsRef) == CFBooleanGetTypeID()) stillFS = CFBooleanGetValue((CFBooleanRef)fsRef);
            CFRelease(fsRef);
        }
        if (stillFS) {
            CFRelease(win);
            CFRelease(app);
            [s waitAndApplyTile:tileKind pid:pid screenFrame:screenFrame attempt:attempt + 1];
            return;
        }
        NSScreen *scr = pianoBuiltinScreen();
        for (NSScreen *cand in NSScreen.screens) {
            if (NSEqualRects(cand.frame, screenFrame)) { scr = cand; break; }
        }
        const NSRect vf = scr ? scr.visibleFrame : screenFrame;
        const TouchRect qRect = touch_fs_tile_quartz_rect(tileKind, pianoToTouchRect(vf), (float)pianoPrimaryScreenMaxY());
        [s writeQuartzFrame:CGRectMake(qRect.x, qRect.y, qRect.w, qRect.h) toWindow:win ofApp:app];
        CFRelease(win);
        CFRelease(app);
        [s refreshFullScreenStateAsync];
    });
}

- (void)writeQuartzFrame:(CGRect)rect toWindow:(AXUIElementRef)win ofApp:(AXUIElementRef)app {
    CGSize sz = rect.size;
    CGPoint pt = rect.origin;
    AXValueRef szVal = AXValueCreate(kAXValueTypeCGSize, &sz);
    AXValueRef ptVal = AXValueCreate(kAXValueTypeCGPoint, &pt);
    if (!szVal || !ptVal) {
        if (szVal) CFRelease(szVal);
        if (ptVal) CFRelease(ptVal);
        return;
    }
    CFTypeRef enhRef = NULL;
    BOOL hadEnhanced = NO;
    if (AXUIElementCopyAttributeValue(app, CFSTR("AXEnhancedUserInterface"), &enhRef) == kAXErrorSuccess && enhRef) {
        if (CFGetTypeID(enhRef) == CFBooleanGetTypeID()) hadEnhanced = CFBooleanGetValue((CFBooleanRef)enhRef);
        CFRelease(enhRef);
    }
    if (hadEnhanced) AXUIElementSetAttributeValue(app, CFSTR("AXEnhancedUserInterface"), kCFBooleanFalse);
    AXUIElementSetAttributeValue(win, kAXSizeAttribute, szVal);
    AXUIElementSetAttributeValue(win, kAXPositionAttribute, ptVal);
    AXUIElementSetAttributeValue(win, kAXSizeAttribute, szVal);
    if (hadEnhanced) AXUIElementSetAttributeValue(app, CFSTR("AXEnhancedUserInterface"), kCFBooleanTrue);
    CFRelease(szVal);
    CFRelease(ptVal);
}

#pragma mark - Live IOHID + Accessibility Wiring (Desktop Session Only)

static void pianoHidDeviceMatched(void *ctx, IOReturn result, void *sender, IOHIDDeviceRef dev) {
    (void)sender;
    if (result != kIOReturnSuccess || !ctx || !dev) return;
    PianoTouchAssist *self = (__bridge PianoTouchAssist *)ctx;
    [self handleHidMatched:dev];
}

static void pianoHidDeviceRemoved(void *ctx, IOReturn result, void *sender, IOHIDDeviceRef dev) {
    (void)result; (void)sender;
    if (!ctx || !dev) return;
    PianoTouchAssist *self = (__bridge PianoTouchAssist *)ctx;
    [self handleHidRemoved:dev];
}

static void pianoScreenReportCallback(void *ctx, IOReturn result, void *sender, IOHIDReportType type,
                                      uint32_t reportID, uint8_t *report, CFIndex reportLength) {
    (void)sender; (void)reportID;
    if (result != kIOReturnSuccess || type != kIOHIDReportTypeInput || !ctx || reportLength <= 0) return;
    PianoTouchAssist *self = (__bridge PianoTouchAssist *)ctx;
    NSScreen *scr = pianoBuiltinScreen();
    if (!scr) return;
    if (!self->_desktopAxes) {
        const CGDirectDisplayID display = [scr.deviceDescription[@"NSScreenNumber"] unsignedIntValue];
        self.reportRotation = (unsigned)lround(CGDisplayRotation(display)) % 360;
    }
    [self injectScreenReport:report
                      length:(size_t)reportLength
                 screenFrame:scr.frame
                         now:NSProcessInfo.processInfo.systemUptime];
}

static void pianoPointerValueCallback(void *ctx, IOReturn result, void *sender, IOHIDValueRef value) {
    (void)sender;
    if (result != kIOReturnSuccess || !ctx || !value) return;
    PianoTouchAssist *self = (__bridge PianoTouchAssist *)ctx;
    [self handleHidValue:value];
}

- (void)startLiveMonitors {
    _hidManager = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
    if (_hidManager) {
        NSArray *matches = @[
            @{@kIOHIDPrimaryUsagePageKey: @(kHIDPage_Digitizer), @kIOHIDPrimaryUsageKey: @(kHIDUsage_Dig_TouchScreen)},
            @{@kIOHIDDeviceUsagePageKey: @(kHIDPage_GenericDesktop), @kIOHIDDeviceUsageKey: @(kHIDUsage_GD_Mouse)},
            @{@kIOHIDPrimaryUsagePageKey: @(kHIDPage_GenericDesktop), @kIOHIDPrimaryUsageKey: @(kHIDUsage_GD_Pointer)},
            @{@kIOHIDDeviceUsagePageKey: @(kHIDPage_Digitizer), @kIOHIDDeviceUsageKey: @(kHIDUsage_Dig_TouchPad)},
        ];
        IOHIDManagerSetDeviceMatchingMultiple(_hidManager, (__bridge CFArrayRef)matches);
        IOHIDManagerRegisterDeviceMatchingCallback(_hidManager, pianoHidDeviceMatched, (__bridge void *)self);
        IOHIDManagerRegisterDeviceRemovalCallback(_hidManager, pianoHidDeviceRemoved, (__bridge void *)self);
        IOHIDManagerRegisterInputValueCallback(_hidManager, pianoPointerValueCallback, (__bridge void *)self);
        IOHIDManagerScheduleWithRunLoop(_hidManager, CFRunLoopGetMain(), kCFRunLoopCommonModes);
        IOHIDManagerOpen(_hidManager, kIOHIDOptionsTypeNone);
    }

    __weak typeof(self) weakSelf = self;
    id scrollMon = [NSEvent addGlobalMonitorForEventsMatchingMask:(NSEventMaskScrollWheel | NSEventMaskBeginGesture |
                                                                   NSEventMaskMagnify | NSEventMaskSmartMagnify | NSEventMaskRotate)
                                                          handler:^(NSEvent *ev) {
        (void)ev;
        [weakSelf injectScrollOrKey];
    }];
    id keyMon = [NSEvent addGlobalMonitorForEventsMatchingMask:NSEventMaskKeyDown handler:^(NSEvent *ev) {
        if (ev.CGEvent && CGEventGetIntegerValueField(ev.CGEvent, kCGEventSourceUserData) == kPianoAssistSyntheticTag) return;
        [weakSelf injectScrollOrKey];
    }];
    id rightClickMon = [NSEvent addGlobalMonitorForEventsMatchingMask:NSEventMaskRightMouseDown handler:^(NSEvent *ev) {
        (void)ev;
        [weakSelf hideSelectionUI];
    }];
    NSMutableArray *mons = [NSMutableArray new];
    if (scrollMon) [mons addObject:scrollMon];
    if (keyMon) [mons addObject:keyMon];
    if (rightClickMon) [mons addObject:rightClickMon];
    _globalEventMonitors = mons;

    NSNotificationCenter *ws = NSWorkspace.sharedWorkspace.notificationCenter;
    _appActivateObserver = [ws addObserverForName:NSWorkspaceDidActivateApplicationNotification
                                           object:nil
                                            queue:NSOperationQueue.mainQueue
                                       usingBlock:^(NSNotification *note) {
        (void)note;
        PianoTouchAssist *s = weakSelf;
        if (!s) return;
        [s dismissOverlays];
        [s attachFrontAppObserver];
        [s refreshFullScreenStateAsync];
    }];
    _spaceChangeObserver = [ws addObserverForName:NSWorkspaceActiveSpaceDidChangeNotification
                                           object:nil
                                            queue:NSOperationQueue.mainQueue
                                       usingBlock:^(NSNotification *note) {
        (void)note;
        [weakSelf scheduleFullScreenRefreshRetries];
    }];

    [self attachFrontAppObserver];
    [self refreshFullScreenStateAsync];
}

- (void)handleHidMatched:(IOHIDDeviceRef)dev {
    uint32_t vid = [(__bridge NSNumber *)IOHIDDeviceGetProperty(dev, CFSTR(kIOHIDVendorIDKey)) unsignedIntValue];
    uint32_t pid = [(__bridge NSNumber *)IOHIDDeviceGetProperty(dev, CFSTR(kIOHIDProductIDKey)) unsignedIntValue];
    uint32_t page = [(__bridge NSNumber *)IOHIDDeviceGetProperty(dev, CFSTR(kIOHIDPrimaryUsagePageKey)) unsignedIntValue];
    uint32_t usage = [(__bridge NSNumber *)IOHIDDeviceGetProperty(dev, CFSTR(kIOHIDPrimaryUsageKey)) unsignedIntValue];
    NSString *prod = (__bridge NSString *)IOHIDDeviceGetProperty(dev, CFSTR(kIOHIDProductKey));
    NSString *trans = (__bridge NSString *)IOHIDDeviceGetProperty(dev, CFSTR(kIOHIDTransportKey));

    if (touch_is_piano_screen_hid(vid, pid, prod.UTF8String, page, usage)) {
        _screenDevice = dev;
        _desktopAxes = pianoReportsDesktopAxes();
        self.reportRotation = 0;
        IOHIDDeviceRegisterInputReportCallback(dev, _screenReportBuf, sizeof(_screenReportBuf),
                                               pianoScreenReportCallback, (__bridge void *)self);
        return;
    }
    if (touch_is_external_or_cover_pointer_hid(vid, pid, prod.UTF8String, trans.UTF8String, page, usage)) {
        [_pointerDevices addObject:[NSValue valueWithPointer:dev]];
    }
}

- (void)handleHidRemoved:(IOHIDDeviceRef)dev {
    if (_screenDevice == dev) _screenDevice = NULL;
    [_pointerDevices removeObject:[NSValue valueWithPointer:dev]];
}

- (void)handleHidValue:(IOHIDValueRef)value {
    if (_selTracker.source == TOUCH_INPUT_POINTER) return;
    IOHIDElementRef elem = IOHIDValueGetElement(value);
    IOHIDDeviceRef dev = IOHIDElementGetDevice(elem);
    if (![_pointerDevices containsObject:[NSValue valueWithPointer:dev]]) return;
    if (IOHIDValueGetLength(value) > (CFIndex)sizeof(CFIndex)) return;
    const uint32_t page = IOHIDElementGetUsagePage(elem);
    const uint32_t usage = IOHIDElementGetUsage(elem);
    const CFIndex amount = IOHIDValueGetIntegerValue(value);
    const BOOL btnOrWheel = (page == kHIDPage_Button && amount > 0) ||
                            (page == kHIDPage_GenericDesktop && usage == kHIDUsage_GD_Wheel && amount != 0) ||
                            (page == kHIDPage_Consumer && usage == kHIDUsage_Csmr_ACPan && amount != 0);
    const BOOL axis = (page == kHIDPage_GenericDesktop && (usage == kHIDUsage_GD_X || usage == kHIDUsage_GD_Y));
    if (!btnOrWheel && !(axis && (!IOHIDElementIsRelative(elem) || amount != 0))) return;
    [self injectPointerMotion:NSEvent.mouseLocation
                buttonOrWheel:btnOrWheel
                          now:NSProcessInfo.processInfo.systemUptime];
}

#pragma mark - Accessibility Selection Inspection & Live Handle Resizing

static BOOL pianoShouldIgnoreBundle(NSString *bundleID) {
    if (!bundleID.length) return NO;
    static NSSet<NSString *> *kIgnored = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        kIgnored = [NSSet setWithArray:@[
            @"com.apple.loginwindow",
            @"com.apple.SecurityAgent",
            @"com.apple.dock",
            @"com.apple.controlcenter",
            @"com.apple.notificationcenterui",
            @"com.apple.WindowManager",
        ]];
    });
    return [kIgnored containsObject:bundleID] || [bundleID containsString:@".inputmethod."];
}

static void pianoAXObserverCallback(AXObserverRef observer, AXUIElementRef element, CFStringRef notification, void *refcon) {
    (void)observer; (void)element;
    if (!refcon) return;
    PianoTouchAssist *self = (__bridge PianoTouchAssist *)refcon;
    if (CFEqual(notification, kAXWindowMovedNotification) || CFEqual(notification, kAXWindowResizedNotification)) {
        [self injectScrollOrKey];
        [self refreshFullScreenStateAsync];
    } else if (CFEqual(notification, kAXFocusedWindowChangedNotification) ||
               CFEqual(notification, kAXMainWindowChangedNotification)) {
        [self hideSelectionUI];
        [self refreshFullScreenStateAsync];
    }
}

- (void)detachAXObserver {
    if (_appAXObserver) {
        CFRunLoopRemoveSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(_appAXObserver), kCFRunLoopCommonModes);
        CFRelease(_appAXObserver);
        _appAXObserver = NULL;
    }
    _observedPid = 0;
}

- (void)attachFrontAppObserver {
    [self detachAXObserver];
    if (_away || !AXIsProcessTrusted()) return;
    NSRunningApplication *front = NSWorkspace.sharedWorkspace.frontmostApplication;
    if (!front || front.processIdentifier == getpid() || pianoShouldIgnoreBundle(front.bundleIdentifier)) return;
    const pid_t pid = front.processIdentifier;
    NSString *bundleID = front.bundleIdentifier ?: @"";
    _observedPid = pid;

    if (![bundleID hasPrefix:@"com.apple."]) {
        dispatch_async(_axQueue, ^{
            if (!IsSecureEventInputEnabled()) {
                AXUIElementRef app = AXUIElementCreateApplication(pid);
                AXUIElementSetMessagingTimeout(app, 0.18f);
                AXUIElementSetAttributeValue(app, CFSTR("AXManualAccessibility"), kCFBooleanTrue);
                CFRelease(app);
            }
        });
    }

    AXObserverRef obs = NULL;
    if (AXObserverCreate(pid, pianoAXObserverCallback, &obs) == kAXErrorSuccess && obs) {
        AXUIElementRef app = AXUIElementCreateApplication(pid);
        AXUIElementSetMessagingTimeout(app, 0.10f);
        AXObserverAddNotification(obs, app, kAXWindowMovedNotification, (__bridge void *)self);
        AXObserverAddNotification(obs, app, kAXWindowResizedNotification, (__bridge void *)self);
        AXObserverAddNotification(obs, app, kAXFocusedWindowChangedNotification, (__bridge void *)self);
        AXObserverAddNotification(obs, app, kAXMainWindowChangedNotification, (__bridge void *)self);
        CFRunLoopAddSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(obs), kCFRunLoopCommonModes);
        _appAXObserver = obs;
        CFRelease(app);
    }
}

- (nullable AXUIElementRef)copyPrimaryWindowOfApp:(AXUIElementRef)app {
    CFTypeRef val = NULL;
    if (AXUIElementCopyAttributeValue(app, kAXFocusedWindowAttribute, &val) == kAXErrorSuccess && val) {
        if (CFGetTypeID(val) == AXUIElementGetTypeID()) {
            AXUIElementSetMessagingTimeout((AXUIElementRef)val, 0.18f);
            return (AXUIElementRef)val;
        }
        CFRelease(val);
    }
    val = NULL;
    if (AXUIElementCopyAttributeValue(app, kAXMainWindowAttribute, &val) == kAXErrorSuccess && val) {
        if (CFGetTypeID(val) == AXUIElementGetTypeID()) {
            AXUIElementSetMessagingTimeout((AXUIElementRef)val, 0.18f);
            return (AXUIElementRef)val;
        }
        CFRelease(val);
    }
    return NULL;
}

static BOOL pianoIsSecureElement(AXUIElementRef elem) {
    if (!elem) return NO;
    CFTypeRef sub = NULL;
    BOOL sec = NO;
    if (AXUIElementCopyAttributeValue(elem, kAXSubroleAttribute, &sub) == kAXErrorSuccess && sub) {
        if (CFGetTypeID(sub) == CFStringGetTypeID() && CFEqual(sub, kAXSecureTextFieldSubrole)) sec = YES;
        CFRelease(sub);
    }
    return sec;
}

static BOOL pianoIsEditableElement(AXUIElementRef elem) {
    if (!elem) return NO;
    CFTypeRef roleRef = NULL;
    if (AXUIElementCopyAttributeValue(elem, kAXRoleAttribute, &roleRef) == kAXErrorSuccess && roleRef) {
        if (CFGetTypeID(roleRef) == CFStringGetTypeID()) {
            NSString *r = (__bridge NSString *)roleRef;
            if ([r isEqualToString:@"AXTextField"] || [r isEqualToString:@"AXTextArea"] ||
                [r isEqualToString:@"AXSearchField"] || [r isEqualToString:@"AXComboBox"]) {
                CFRelease(roleRef);
                return YES;
            }
        }
        CFRelease(roleRef);
    }
    Boolean settable = false;
    return AXUIElementIsAttributeSettable(elem, kAXValueAttribute, &settable) == kAXErrorSuccess && settable;
}

static BOOL pianoValidateCaretQuartz(CGRect q, CGFloat primaryMaxY, NSRect screenFrame, NSRect *outCocoa) {
    if (q.size.height < 5.0 || q.size.height > 80.0 || q.size.width < 0.0 || q.size.width > 200.0) return NO;
    TouchRect c = touch_quartz_to_cocoa_rect((TouchRect){(float)q.origin.x, (float)q.origin.y,
                                                         (float)MAX(1.0, q.size.width), (float)q.size.height},
                                             (float)primaryMaxY);
    NSRect nr = pianoToNSRect(c);
    if (!NSIntersectsRect(NSInsetRect(screenFrame, -8, -8), nr)) return NO;
    if (outCocoa) *outCocoa = nr;
    return YES;
}

- (void)scheduleSelectionInspectAtPoint:(NSPoint)anchorCocoa delay:(NSTimeInterval)delay {
    if (_selTracker.source == TOUCH_INPUT_POINTER || ![self allowed] || !AXIsProcessTrusted()) return;
    const unsigned gen = ++_axReadGen;
    __weak typeof(self) weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(delay * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        PianoTouchAssist *s = weakSelf;
        if (!s || s->_axReadGen != gen || s->_selTracker.fingerDown ||
            s->_selTracker.source == TOUCH_INPUT_POINTER || ![s allowed]) return;
        NSRunningApplication *front = NSWorkspace.sharedWorkspace.frontmostApplication;
        if (!front || pianoShouldIgnoreBundle(front.bundleIdentifier)) return;
        const pid_t pid = front.processIdentifier;
        NSScreen *scr = pianoScreenForPoint(anchorCocoa);
        if (!scr) return;
        const NSRect screenFrame = scr.frame;
        const NSRect visibleFrame = scr.visibleFrame;
        const CGFloat primaryMaxY = pianoPrimaryScreenMaxY();
        const CGPoint quartzPt = CGPointMake(anchorCocoa.x, primaryMaxY - anchorCocoa.y);

        dispatch_async(s->_axQueue, ^{
            PianoSelectionInfo info;
            memset(&info, 0, sizeof(info));
            info.pid = pid;
            AXUIElementRef matchedElem = NULL;
            PianoAXHandleKind kind = PianoAXHandleNone;
            CFRange cfRng = CFRangeMake(0, 0);
            CFTypeRef startMk = NULL;
            CFTypeRef endMk = NULL;

            AXUIElementRef app = AXUIElementCreateApplication(pid);
            AXUIElementSetMessagingTimeout(app, 0.18f);

            NSMutableArray *candidates = [NSMutableArray new];
            CFTypeRef focRef = NULL;
            if (AXUIElementCopyAttributeValue(app, kAXFocusedUIElementAttribute, &focRef) == kAXErrorSuccess && focRef) {
                if (CFGetTypeID(focRef) == AXUIElementGetTypeID()) {
                    AXUIElementRef foc = (AXUIElementRef)focRef;
                    if (pianoIsSecureElement(foc)) {
                        CFRelease(focRef);
                        CFRelease(app);
                        dispatch_async(dispatch_get_main_queue(), ^{ [weakSelf hideSelectionUI]; });
                        return;
                    }
                    [candidates addObject:(__bridge id)foc];
                }
                CFRelease(focRef);
            }
            AXUIElementRef hitElem = NULL;
            if (AXUIElementCopyElementAtPosition(app, (float)quartzPt.x, (float)quartzPt.y, &hitElem) == kAXErrorSuccess && hitElem) {
                if (!pianoIsSecureElement(hitElem)) [candidates addObject:(__bridge id)hitElem];
                CFRelease(hitElem);
            }

            for (id obj in candidates) {
                AXUIElementRef el = (__bridge AXUIElementRef)obj;
                AXUIElementSetMessagingTimeout(el, 0.18f);
                if (pianoIsEditableElement(el)) info.isEditable = YES;

                // A. Standard Cocoa / AppKit AXSelectedTextRange + AXBoundsForRange
                CFTypeRef rngRef = NULL;
                if (AXUIElementCopyAttributeValue(el, kAXSelectedTextRangeAttribute, &rngRef) == kAXErrorSuccess && rngRef) {
                    if (CFGetTypeID(rngRef) == AXValueGetTypeID() &&
                        AXValueGetValue((AXValueRef)rngRef, kAXValueTypeCFRange, &cfRng) &&
                        cfRng.location >= 0 && cfRng.length > 0) {
                        info.hasSelection = YES;
                        kind = PianoAXHandleCFRange;
                        matchedElem = (AXUIElementRef)CFRetain(el);

                        CFTypeRef wholeB = NULL;
                        if (AXUIElementCopyParameterizedAttributeValue(el, kAXBoundsForRangeParameterizedAttribute, rngRef, &wholeB) == kAXErrorSuccess && wholeB) {
                            CGRect qr = CGRectZero;
                            if (CFGetTypeID(wholeB) == AXValueGetTypeID() && AXValueGetValue((AXValueRef)wholeB, kAXValueTypeCGRect, &qr) &&
                                qr.size.width >= 1.0 && qr.size.height >= 5.0) {
                                TouchRect cr = touch_quartz_to_cocoa_rect((TouchRect){(float)qr.origin.x, (float)qr.origin.y,
                                                                                      (float)qr.size.width, (float)qr.size.height},
                                                                          (float)primaryMaxY);
                                info.hasExactTopCenter = YES;
                                info.exactTopCenterCocoa = NSMakePoint(cr.x + cr.w * 0.5, cr.y + cr.h);
                            }
                            CFRelease(wholeB);
                        }

                        CFRange firstCh = CFRangeMake(cfRng.location, 1);
                        CFRange lastCh = CFRangeMake(cfRng.location + cfRng.length - 1, 1);
                        AXValueRef v1 = AXValueCreate(kAXValueTypeCFRange, &firstCh);
                        AXValueRef v2 = AXValueCreate(kAXValueTypeCFRange, &lastCh);
                        CFTypeRef b1 = NULL, b2 = NULL;
                        if (v1 && AXUIElementCopyParameterizedAttributeValue(el, kAXBoundsForRangeParameterizedAttribute, v1, &b1) == kAXErrorSuccess && b1) {
                            CGRect q1 = CGRectZero;
                            if (CFGetTypeID(b1) == AXValueGetTypeID() && AXValueGetValue((AXValueRef)b1, kAXValueTypeCGRect, &q1)) {
                                info.hasStartCaret = pianoValidateCaretQuartz(q1, primaryMaxY, screenFrame, &info.startCaretCocoa);
                            }
                            CFRelease(b1);
                        }
                        if (v2 && AXUIElementCopyParameterizedAttributeValue(el, kAXBoundsForRangeParameterizedAttribute, v2, &b2) == kAXErrorSuccess && b2) {
                            CGRect q2 = CGRectZero;
                            if (CFGetTypeID(b2) == AXValueGetTypeID() && AXValueGetValue((AXValueRef)b2, kAXValueTypeCGRect, &q2)) {
                                info.hasEndCaret = pianoValidateCaretQuartz(q2, primaryMaxY, screenFrame, &info.endCaretCocoa);
                            }
                            CFRelease(b2);
                        }
                        if (v1) CFRelease(v1);
                        if (v2) CFRelease(v2);
                        CFRelease(rngRef);
                        break;
                    }
                    CFRelease(rngRef);
                }

                // B. WebKit / Safari / Chromium AXSelectedTextMarkerRange + AXBoundsForTextMarkerRange
                CFTypeRef mkRng = NULL;
                if (AXUIElementCopyAttributeValue(el, CFSTR("AXSelectedTextMarkerRange"), &mkRng) == kAXErrorSuccess && mkRng) {
                    CFTypeRef strRef = NULL;
                    NSString *selStr = nil;
                    if (AXUIElementCopyParameterizedAttributeValue(el, CFSTR("AXStringForTextMarkerRange"), mkRng, &strRef) == kAXErrorSuccess && strRef) {
                        if (CFGetTypeID(strRef) == CFStringGetTypeID()) selStr = [(__bridge NSString *)strRef copy];
                        CFRelease(strRef);
                    }
                    if ([selStr stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet].length > 0) {
                        info.hasSelection = YES;
                        CFTypeRef bRef = NULL;
                        if (AXUIElementCopyParameterizedAttributeValue(el, CFSTR("AXBoundsForTextMarkerRange"), mkRng, &bRef) == kAXErrorSuccess && bRef) {
                            CGRect qr = CGRectZero;
                            if (CFGetTypeID(bRef) == AXValueGetTypeID() && AXValueGetValue((AXValueRef)bRef, kAXValueTypeCGRect, &qr) &&
                                qr.size.width >= 1.0 && qr.size.height >= 5.0) {
                                TouchRect cr = touch_quartz_to_cocoa_rect((TouchRect){(float)qr.origin.x, (float)qr.origin.y,
                                                                                      (float)qr.size.width, (float)qr.size.height},
                                                                          (float)primaryMaxY);
                                info.hasExactTopCenter = YES;
                                info.exactTopCenterCocoa = NSMakePoint(cr.x + cr.w * 0.5, cr.y + cr.h);
                            }
                            CFRelease(bRef);
                        }
                        PianoAXCopyMarkerFn cpStart = pianoAXCopyStartMarker();
                        PianoAXCopyMarkerFn cpEnd = pianoAXCopyEndMarker();
                        if (cpStart && cpEnd) {
                            startMk = cpStart(mkRng);
                            endMk = cpEnd(mkRng);
                            if (startMk && endMk) {
                                kind = PianoAXHandleWebMarker;
                                matchedElem = (AXUIElementRef)CFRetain(el);
                                info.hasStartCaret = [s readWebCaretForElement:el marker:startMk isEnd:NO primaryMaxY:primaryMaxY screenFrame:screenFrame outCocoa:&info.startCaretCocoa];
                                info.hasEndCaret = [s readWebCaretForElement:el marker:endMk isEnd:YES primaryMaxY:primaryMaxY screenFrame:screenFrame outCocoa:&info.endCaretCocoa];
                            }
                        }
                        CFRelease(mkRng);
                        break;
                    }
                    CFRelease(mkRng);
                }
            }
            CFRelease(app);

            const BOOL hasClipboard = NSPasteboard.generalPasteboard.pasteboardItems.count > 0;
            info.canCut = info.hasSelection && info.isEditable;
            info.canPaste = info.isEditable && hasClipboard;

            dispatch_async(dispatch_get_main_queue(), ^{
                PianoTouchAssist *m = weakSelf;
                if (!m || m->_axReadGen != gen || m->_away || m->_selTracker.source == TOUCH_INPUT_POINTER) {
                    if (matchedElem) CFRelease(matchedElem);
                    if (startMk) CFRelease(startMk);
                    if (endMk) CFRelease(endMk);
                    return;
                }
                [m clearSavedAXTarget];
                m->_handleKind = kind;
                m->_activeAXElement = matchedElem;
                m->_activeCFRange = cfRng;
                m->_activeStartMarker = startMk;
                m->_activeEndMarker = endMk;
                m->_activeSelectionPid = pid;

                if (info.hasSelection || (m->_selTracker.lastLiftWasRapidTap && info.canPaste)) {
                    [m presentSelectionInfo:info fallbackAnchor:anchorCocoa onScreenFrame:screenFrame visibleFrame:visibleFrame];
                } else {
                    [m hideSelectionUI];
                }
            });
        });
    });
}

- (BOOL)readWebCaretForElement:(AXUIElementRef)el
                        marker:(CFTypeRef)marker
                         isEnd:(BOOL)isEnd
                   primaryMaxY:(CGFloat)primaryMaxY
                   screenFrame:(NSRect)screenFrame
                      outCocoa:(NSRect *)outCocoa {
    CFStringRef stepAttr = isEnd ? CFSTR("AXPreviousTextMarkerForTextMarker") : CFSTR("AXNextTextMarkerForTextMarker");
    CFTypeRef neighbor = NULL;
    if (AXUIElementCopyParameterizedAttributeValue(el, stepAttr, marker, &neighbor) == kAXErrorSuccess && neighbor) {
        NSArray *pair = isEnd ? @[(__bridge id)neighbor, (__bridge id)marker] : @[(__bridge id)marker, (__bridge id)neighbor];
        CFTypeRef subRng = NULL;
        if (AXUIElementCopyParameterizedAttributeValue(el, CFSTR("AXTextMarkerRangeForUnorderedTextMarkers"), (__bridge CFArrayRef)pair, &subRng) != kAXErrorSuccess || !subRng) {
            PianoAXCreateMarkerRangeFn mkFn = pianoAXCreateMarkerRange();
            if (mkFn) subRng = mkFn(kCFAllocatorDefault, (__bridge CFTypeRef)pair[0], (__bridge CFTypeRef)pair[1]);
        }
        CFRelease(neighbor);
        if (subRng) {
            CFTypeRef bRef = NULL;
            BOOL ok = NO;
            if (AXUIElementCopyParameterizedAttributeValue(el, CFSTR("AXBoundsForTextMarkerRange"), subRng, &bRef) == kAXErrorSuccess && bRef) {
                CGRect q = CGRectZero;
                if (CFGetTypeID(bRef) == AXValueGetTypeID() && AXValueGetValue((AXValueRef)bRef, kAXValueTypeCGRect, &q)) {
                    ok = pianoValidateCaretQuartz(q, primaryMaxY, screenFrame, outCocoa);
                }
                CFRelease(bRef);
            }
            CFRelease(subRng);
            if (ok) return YES;
        }
    }
    return NO;
}

- (void)updateHandleDragToScreenCocoa:(NSPoint)targetCocoa isStart:(BOOL)isStart {
    if (!_liveMonitors || _handleKind == PianoAXHandleNone || !_activeAXElement) {
        // Off-screen test mode: update visual teardrop handle directly to dragged caret position.
        PianoTeardropVisualView *vis = isStart ? _startVisualView : _endVisualView;
        PianoAssistPanel *panel = isStart ? _startVisualPanel : _endVisualPanel;
        const CGFloat h = MAX(14.0, vis.teardropGeometry.localStemHeight);
        NSRect caret = NSMakeRect(targetCocoa.x, targetCocoa.y - h * 0.5, 0.0, h);
        TouchTeardropLayout lg = touch_teardrop_layout(pianoToTouchRect(caret), isStart);
        vis.teardropGeometry = lg;
        [panel setFrame:pianoToNSRect(lg.panelFrame) display:YES];
        return;
    }

    AXUIElementRef el = (AXUIElementRef)CFRetain(_activeAXElement);
    const PianoAXHandleKind kind = _handleKind;
    const CFRange baseRng = _activeCFRange;
    const CFIndex anchorIdx = _dragAnchorIndex;
    CFTypeRef anchorMarker = _dragAnchorMarker ? CFRetain(_dragAnchorMarker) : NULL;
    const CGFloat primaryMaxY = pianoPrimaryScreenMaxY();
    const CGPoint qPt = CGPointMake(targetCocoa.x, primaryMaxY - targetCocoa.y);
    NSScreen *scr = pianoScreenForPoint(targetCocoa);
    const NSRect screenFrame = scr ? scr.frame : NSMakeRect(0, 0, 1600, 1068);
    __weak typeof(self) weakSelf = self;

    dispatch_async(_axQueue, ^{
        CGPoint pt = qPt;
        AXValueRef ptVal = AXValueCreate(kAXValueTypeCGPoint, &pt);
        BOOL hasS = NO, hasE = NO;
        NSRect sRect = NSZeroRect, eRect = NSZeroRect;
        CFRange updatedCF = baseRng;
        __block CFTypeRef newStartMk = NULL, newEndMk = NULL;

        if (ptVal && kind == PianoAXHandleCFRange) {
            CFTypeRef hitRef = NULL;
            CFRange hitRng = CFRangeMake(0, 0);
            if (AXUIElementCopyParameterizedAttributeValue(el, kAXRangeForPositionParameterizedAttribute, ptVal, &hitRef) == kAXErrorSuccess && hitRef) {
                if (CFGetTypeID(hitRef) == AXValueGetTypeID() && AXValueGetValue((AXValueRef)hitRef, kAXValueTypeCFRange, &hitRng) &&
                    hitRng.location >= 0 && hitRng.location < 1000000) {
                    const CFIndex lo = MIN(anchorIdx, hitRng.location);
                    const CFIndex hi = MAX(anchorIdx, hitRng.location);
                    updatedCF = CFRangeMake(lo, MAX(1, hi - lo));
                    AXValueRef setVal = AXValueCreate(kAXValueTypeCFRange, &updatedCF);
                    if (setVal) {
                        if (AXUIElementSetAttributeValue(el, kAXSelectedTextRangeAttribute, setVal) == kAXErrorSuccess) {
                            CFRange c1 = CFRangeMake(updatedCF.location, 1);
                            CFRange c2 = CFRangeMake(updatedCF.location + updatedCF.length - 1, 1);
                            AXValueRef v1 = AXValueCreate(kAXValueTypeCFRange, &c1);
                            AXValueRef v2 = AXValueCreate(kAXValueTypeCFRange, &c2);
                            CFTypeRef b1 = NULL, b2 = NULL;
                            if (v1 && AXUIElementCopyParameterizedAttributeValue(el, kAXBoundsForRangeParameterizedAttribute, v1, &b1) == kAXErrorSuccess && b1) {
                                CGRect q1 = CGRectZero;
                                if (CFGetTypeID(b1) == AXValueGetTypeID() && AXValueGetValue((AXValueRef)b1, kAXValueTypeCGRect, &q1))
                                    hasS = pianoValidateCaretQuartz(q1, primaryMaxY, screenFrame, &sRect);
                                CFRelease(b1);
                            }
                            if (v2 && AXUIElementCopyParameterizedAttributeValue(el, kAXBoundsForRangeParameterizedAttribute, v2, &b2) == kAXErrorSuccess && b2) {
                                CGRect q2 = CGRectZero;
                                if (CFGetTypeID(b2) == AXValueGetTypeID() && AXValueGetValue((AXValueRef)b2, kAXValueTypeCGRect, &q2))
                                    hasE = pianoValidateCaretQuartz(q2, primaryMaxY, screenFrame, &eRect);
                                CFRelease(b2);
                            }
                            if (v1) CFRelease(v1);
                            if (v2) CFRelease(v2);
                        }
                        CFRelease(setVal);
                    }
                }
                CFRelease(hitRef);
            }
        } else if (ptVal && kind == PianoAXHandleWebMarker && anchorMarker) {
            CFTypeRef movMk = NULL;
            if (AXUIElementCopyParameterizedAttributeValue(el, CFSTR("AXTextMarkerForPosition"), ptVal, &movMk) == kAXErrorSuccess && movMk) {
                NSArray *pair = @[(__bridge id)movMk, (__bridge id)anchorMarker];
                CFTypeRef newRng = NULL;
                if (AXUIElementCopyParameterizedAttributeValue(el, CFSTR("AXTextMarkerRangeForUnorderedTextMarkers"), (__bridge CFArrayRef)pair, &newRng) == kAXErrorSuccess && newRng) {
                    if (AXUIElementSetAttributeValue(el, CFSTR("AXSelectedTextMarkerRange"), newRng) == kAXErrorSuccess) {
                        PianoAXCopyMarkerFn cpS = pianoAXCopyStartMarker();
                        PianoAXCopyMarkerFn cpE = pianoAXCopyEndMarker();
                        if (cpS && cpE) {
                            newStartMk = cpS(newRng);
                            newEndMk = cpE(newRng);
                            if (newStartMk) hasS = [weakSelf readWebCaretForElement:el marker:newStartMk isEnd:NO primaryMaxY:primaryMaxY screenFrame:screenFrame outCocoa:&sRect];
                            if (newEndMk) hasE = [weakSelf readWebCaretForElement:el marker:newEndMk isEnd:YES primaryMaxY:primaryMaxY screenFrame:screenFrame outCocoa:&eRect];
                        }
                    }
                    CFRelease(newRng);
                }
                CFRelease(movMk);
            }
        }
        if (ptVal) CFRelease(ptVal);
        if (anchorMarker) CFRelease(anchorMarker);
        CFRelease(el);

        dispatch_async(dispatch_get_main_queue(), ^{
            PianoTouchAssist *m = weakSelf;
            if (!m || !m->_draggingHandle) {
                if (newStartMk) CFRelease(newStartMk);
                if (newEndMk) CFRelease(newEndMk);
                return;
            }
            if (kind == PianoAXHandleCFRange && (hasS || hasE)) {
                m->_activeCFRange = updatedCF;
            } else if (kind == PianoAXHandleWebMarker && newStartMk && newEndMk) {
                if (m->_activeStartMarker) CFRelease(m->_activeStartMarker);
                if (m->_activeEndMarker) CFRelease(m->_activeEndMarker);
                m->_activeStartMarker = newStartMk;
                m->_activeEndMarker = newEndMk;
                newStartMk = newEndMk = NULL;
            }
            if (newStartMk) CFRelease(newStartMk);
            if (newEndMk) CFRelease(newEndMk);

            if (hasS) {
                TouchTeardropLayout lg = touch_teardrop_layout(pianoToTouchRect(sRect), true);
                m->_startVisualView.teardropGeometry = lg;
                [m->_startVisualPanel setFrame:pianoToNSRect(lg.panelFrame) display:YES];
            }
            if (hasE) {
                TouchTeardropLayout rg = touch_teardrop_layout(pianoToTouchRect(eRect), false);
                m->_endVisualView.teardropGeometry = rg;
                [m->_endVisualPanel setFrame:pianoToNSRect(rg.panelFrame) display:YES];
            }
        });
    });
}

#pragma mark - Fullscreen State Refresh

- (void)scheduleFullScreenRefreshRetries {
    [self refreshFullScreenStateAsync];
    __weak typeof(self) weakSelf = self;
    const double kDelays[3] = {0.20, 0.55, 0.95};
    for (unsigned i = 0; i < 3; ++i) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(kDelays[i] * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
            [weakSelf refreshFullScreenStateAsync];
        });
    }
}

- (void)refreshFullScreenStateAsync {
    if (_usingMockFullScreen || !_liveMonitors) return;
    if (_away || IsSecureEventInputEnabled() || !AXIsProcessTrusted()) {
        _isFullScreen = NO;
        [self hideFullScreenUI];
        return;
    }
    NSRunningApplication *front = NSWorkspace.sharedWorkspace.frontmostApplication;
    if (!front || pianoShouldIgnoreBundle(front.bundleIdentifier)) {
        _isFullScreen = NO;
        [self hideFullScreenUI];
        return;
    }
    const pid_t pid = front.processIdentifier;
    NSString *bundleID = front.bundleIdentifier ?: @"";
    NSScreen *builtin = pianoBuiltinScreen();
    if (!builtin) return;
    // A window being moved or resized tells so at every step: one look at a time, and one more after the last.
    if (_fsRefreshRunning) {
        _fsRefreshAgain = YES;
        return;
    }
    _fsRefreshRunning = YES;
    const NSRect screenFrame = builtin.frame;
    const NSRect visibleFrame = builtin.visibleFrame;
    const CGFloat primaryMaxY = pianoPrimaryScreenMaxY();
    __weak typeof(self) weakSelf = self;

    dispatch_async(_axQueue, ^{
        BOOL isFS = NO;
        BOOL nativeFS = NO;
        AXUIElementRef app = AXUIElementCreateApplication(pid);
        AXUIElementSetMessagingTimeout(app, 0.18f);
        AXUIElementRef win = [weakSelf copyPrimaryWindowOfApp:app];
        if (win) {
            CFTypeRef fsRef = NULL;
            if (AXUIElementCopyAttributeValue(win, CFSTR("AXFullScreen"), &fsRef) == kAXErrorSuccess && fsRef) {
                if (CFGetTypeID(fsRef) == CFBooleanGetTypeID() && CFBooleanGetValue((CFBooleanRef)fsRef)) {
                    isFS = YES;
                    nativeFS = YES;
                }
                CFRelease(fsRef);
            }
            if (!isFS && ![bundleID isEqualToString:@"com.apple.finder"]) {
                CFTypeRef posRef = NULL, szRef = NULL;
                CGPoint pos = CGPointZero;
                CGSize sz = CGSizeZero;
                if (AXUIElementCopyAttributeValue(win, kAXPositionAttribute, &posRef) == kAXErrorSuccess && posRef &&
                    AXUIElementCopyAttributeValue(win, kAXSizeAttribute, &szRef) == kAXErrorSuccess && szRef) {
                    if (CFGetTypeID(posRef) == AXValueGetTypeID() && CFGetTypeID(szRef) == AXValueGetTypeID() &&
                        AXValueGetValue((AXValueRef)posRef, kAXValueTypeCGPoint, &pos) &&
                        AXValueGetValue((AXValueRef)szRef, kAXValueTypeCGSize, &sz)) {
                        const CGFloat qTop = primaryMaxY - NSMaxY(screenFrame);
                        if (fabs(pos.x - screenFrame.origin.x) <= 2.0 &&
                            fabs(pos.y - qTop) <= 2.0 &&
                            sz.width >= screenFrame.size.width - 2.0 &&
                            sz.height >= screenFrame.size.height - 2.0) {
                            CFTypeRef minBtn = NULL, zoomBtn = NULL;
                            const BOOL hasMin = AXUIElementCopyAttributeValue(win, kAXMinimizeButtonAttribute, &minBtn) == kAXErrorSuccess && minBtn;
                            const BOOL hasZoom = AXUIElementCopyAttributeValue(win, kAXZoomButtonAttribute, &zoomBtn) == kAXErrorSuccess && zoomBtn;
                            if (minBtn) CFRelease(minBtn);
                            if (zoomBtn) CFRelease(zoomBtn);
                            if (!(hasMin && hasZoom)) isFS = YES;
                        }
                    }
                }
                if (posRef) CFRelease(posRef);
                if (szRef) CFRelease(szRef);
            }
            CFRelease(win);
        }
        CFRelease(app);

        dispatch_async(dispatch_get_main_queue(), ^{
            PianoTouchAssist *s = weakSelf;
            if (!s) return;
            s->_fsRefreshRunning = NO;
            if (s->_fsRefreshAgain) {
                s->_fsRefreshAgain = NO;
                [s refreshFullScreenStateAsync];
            }
            if (s->_usingMockFullScreen) return;
            if (NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier != pid) return;
            s->_isFullScreen = isFS;
            s->_isNativeAXFullScreen = nativeFS;
            s->_fullScreenPid = pid;
            s->_fullScreenFrame = screenFrame;
            s->_fullScreenVisibleFrame = visibleFrame;
            if (!isFS) [s hideFullScreenUI];
        });
    });
}

@end
