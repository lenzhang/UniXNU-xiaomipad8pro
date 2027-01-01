// SPDX-License-Identifier: BSD-2-Clause-Patent
// The keyboard in the manner of an iPad's. Two layers for each key, the cap and its legend, both pictures drawn once for a size and
// an appearance: a key that goes down changes the picture of its cap, and nothing is drawn. How the fingers reach it is from
// onepluspad-2pro-macos 99d7077f, userland/osk/TouchKeyboard.m (NOTICE).
// Floating mini drag bar, two-finger pinch and top-corner key flick legends adapted from
// GuangYiDing/OPPO-Pad-Mini-macOS-Release c35cf89582a94cb484649b448839ea98672d941d (NOTICE).
#import "TouchBoard.h"
#import <QuartzCore/QuartzCore.h>

typedef struct { CGFloat r, g, b, a; } Paint;
typedef enum { CapLetter, CapWord, CapLetterDown, CapWordDown, CapHeld, CapForms, CapChosen, CapCount } Cap;
// Held: a modifier that is down or tapped, and caps lock.
static const Paint kCaps[2][CapCount] = {
    {{1, 1, 1, 1}, {0.70, 0.72, 0.76, 1}, {0.76, 0.78, 0.82, 1}, {0.96, 0.96, 0.98, 1}, {1, 1, 1, 1}, {1, 1, 1, 1}, {0.04, 0.48, 1, 1}},
    {{0.42, 0.42, 0.44, 1}, {0.27, 0.27, 0.29, 1}, {0.60, 0.60, 0.63, 1}, {0.47, 0.47, 0.50, 1}, {0.95, 0.95, 0.97, 1},
     {0.36, 0.36, 0.38, 1}, {0.04, 0.52, 1, 1}},
};
// Over the blurred picture of what is behind the window.
static const Paint kTint[2] = {{0.81, 0.82, 0.85, 0.62}, {0.12, 0.12, 0.13, 0.58}};
static const Paint kBlack = {0, 0, 0, 1}, kWhite = {1, 1, 1, 1};
static const CGFloat kShadow = 4;  // around a cap, in points

static NSColor *color(Paint p) { return [NSColor colorWithSRGBRed:p.r green:p.g blue:p.b alpha:p.a]; }

static CGImageRef draw(NSSize size, CGFloat scale, void (^drawing)(void)) CF_RETURNS_RETAINED;
static CGImageRef draw(NSSize size, CGFloat scale, void (^drawing)(void)) {
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef c = CGBitmapContextCreate(NULL, (size_t)MAX(1, ceil(size.width * scale)), (size_t)MAX(1, ceil(size.height * scale)), 8, 0, space,
                                           (uint32_t)kCGImageAlphaPremultipliedFirst | (uint32_t)kCGBitmapByteOrder32Host);
    CGContextScaleCTM(c, scale, scale);
    [NSGraphicsContext saveGraphicsState];
    NSGraphicsContext.currentContext = [NSGraphicsContext graphicsContextWithCGContext:c flipped:NO];
    drawing();
    [NSGraphicsContext restoreGraphicsState];
    CGImageRef image = CGBitmapContextCreateImage(c);
    CGContextRelease(c);
    CGColorSpaceRelease(space);
    return image;
}

@interface KeyTouches : NSGestureRecognizer
@end

@interface TouchBoard ()
- (void)touches:(NSEvent *)event;
@end

// AppKit gives a finger to gesture recognizers only, and to a view without one the clicks it makes of it.
@implementation KeyTouches
- (void)touchesBeganWithEvent:(NSEvent *)event {
    [(TouchBoard *)self.view touches:event];
    if (self.state == NSGestureRecognizerStatePossible) self.state = NSGestureRecognizerStateBegan;
}

- (void)touchesMovedWithEvent:(NSEvent *)event {
    [(TouchBoard *)self.view touches:event];
}

- (void)touchesEndedWithEvent:(NSEvent *)event {
    [(TouchBoard *)self.view touches:event];
    if (![event touchesMatchingPhase:NSTouchPhaseTouching inView:self.view].count) self.state = NSGestureRecognizerStateEnded;
}

- (void)touchesCancelledWithEvent:(NSEvent *)event {
    [self touchesEndedWithEvent:event];
}
@end

@implementation TouchBoard {
    NSMutableDictionary<id<NSCopying>, NSNumber *> *fingers;  // the key under each
    NSMutableDictionary<id<NSCopying>, NSValue *> *contactPoints;
    NSMutableDictionary<id<NSCopying>, NSNumber *> *contactTimes;
    NSMutableDictionary<id<NSCopying>, NSValue *> *deferredDownPoints;
    id<NSCopying> pinchFirst, pinchSecond;
    TouchPinch pinch;
    BOOL pinchConsumedGesture;
    id<NSCopying> dragBarFinger, expandBarFinger;
    id<NSCopying> latest;  // the finger that came down last: it holds, flicks and moves the cursor
    NSPoint dragLastScreen;
    CGFloat magnifyAccum;
    BOOL magnifyCommitted;
    NSEvent *seen;

    CALayer *tint, *caps, *legends, *forms, *bar;
    CALayer *cap[kTouchKeyCount], *legend[kTouchKeyCount], *upper[kTouchKeyCount], *flick[kTouchKeyCount];
    NSArray<NSString *> *texts, *upperTexts, *flickTexts, *formTexts;
    TouchHands shown;
    BOOL capsLit, dark;
    CGFloat scale;
    NSSize arranged;
    TouchPart arrangedPart;
    BOOL arrangedFloating;
    Cap look[kTouchKeyCount];
    id capPictures[CapCount];
    NSMutableDictionary<NSString *, id> *legendPictures;
}

- (instancetype)initWithFrame:(NSRect)frame {
    self = [super initWithFrame:frame];
    arrangedPart = (TouchPart)-1;
    fingers = [NSMutableDictionary new];
    contactPoints = [NSMutableDictionary new];
    contactTimes = [NSMutableDictionary new];
    deferredDownPoints = [NSMutableDictionary new];
    texts = upperTexts = flickTexts = @[];
    self.wantsLayer = YES;
    self.layerContentsRedrawPolicy = NSViewLayerContentsRedrawNever;
    self.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    CALayer *root = self.layer;
    [root addSublayer:tint = [CALayer layer]];
    [root addSublayer:caps = [CALayer layer]];
    [root addSublayer:legends = [CALayer layer]];
    [root addSublayer:bar = [CALayer layer]];
    [root addSublayer:forms = [CALayer layer]];
    for (unsigned key = 0; key < kTouchKeyCount; ++key) {
        [caps addSublayer:cap[key] = [CALayer layer]];
        [legends addSublayer:legend[key] = [CALayer layer]];
        [legends addSublayer:upper[key] = [CALayer layer]];
        [legends addSublayer:flick[key] = [CALayer layer]];
    }
    KeyTouches *touches = [[KeyTouches alloc] initWithTarget:nil action:nil];
    touches.allowedTouchTypes = NSTouchTypeMaskDirect;
    [self addGestureRecognizer:touches];
    [self arrange];
    return self;
}

#pragma mark Look

static Paint ink(Cap look, BOOL dark) {
    return look == CapChosen || (dark && look != CapHeld) ? kWhite : kBlack;
}

- (float)keysHeight {
    const float h = (float)NSHeight(self.bounds);
    if (!_floating) return h;
    return h > kTouchMiniBarHeight + 20.0f ? (h - kTouchMiniBarHeight) : h;
}

// Points from the bottom left corner, on whole pixels.
- (NSRect)place:(TouchRect)r {
    const CGFloat left = round(r.x * scale) / scale, right = round((r.x + r.w) * scale) / scale;
    const CGFloat top = round(r.y * scale) / scale, bottom = round((r.y + r.h) * scale) / scale;
    return NSMakeRect(left, NSHeight(self.bounds) - bottom, right - left, bottom - top);
}

- (CGFloat)row {
    return [self keysHeight] / kTouchRows;
}

- (id)capPicture:(Cap)which {
    if (capPictures[which]) return capPictures[which];
    // A corner needs more than its radius where it is as smooth as this one; the middle is stretched.
    const CGFloat radius = round(self.row * 0.13), side = 2 * (kShadow + ceil(radius * 1.6)) + 2;
    const Paint paint = kCaps[dark][which];
    CGImageRef image = draw(NSMakeSize(side, side), scale, ^{
        NSShadow *shadow = [NSShadow new];
        shadow.shadowColor = color((Paint){0, 0, 0, self->dark ? 0.45 : 0.30});
        shadow.shadowOffset = NSMakeSize(0, -1 * self->scale);
        shadow.shadowBlurRadius = (which == CapForms ? 3 : 1.5) * self->scale;
        if (which != CapChosen) [shadow set];
        [color(paint) setFill];
        [[NSBezierPath bezierPathWithRoundedRect:NSMakeRect(kShadow, kShadow, side - 2 * kShadow, side - 2 * kShadow)
                                         xRadius:radius yRadius:radius] fill];
    });
    return capPictures[which] = CFBridgingRelease(image);
}

- (void)put:(Cap)which in:(CALayer *)layer over:(NSRect)place {
    layer.contents = [self capPicture:which];
    layer.contentsScale = scale;
    layer.contentsCenter = CGRectMake(0.5, 0.5, 0, 0);
    layer.frame = NSInsetRect(place, -kShadow, -kShadow);
}

- (id)pictureOf:(NSString *)text symbol:(BOOL)symbol size:(CGFloat)size ink:(Paint)paint {
    NSString *name = [NSString stringWithFormat:@"%@ %d %g %g %g", text, symbol, size, paint.r, paint.a];
    id picture = legendPictures[name];
    if (picture || !text.length) return picture;
    CGImageRef image = NULL;
    if (symbol) {
        NSImageSymbolConfiguration *how = [[NSImageSymbolConfiguration configurationWithPointSize:size weight:NSFontWeightRegular]
            configurationByApplyingConfiguration:[NSImageSymbolConfiguration configurationWithHierarchicalColor:color(paint)]];
        NSImage *shape = [[NSImage imageWithSystemSymbolName:text accessibilityDescription:nil] imageWithSymbolConfiguration:how];
        if (shape) image = draw(shape.size, scale, ^{ [shape drawInRect:(NSRect){NSZeroPoint, shape.size}]; });
    } else {
        NSDictionary *how = @{NSFontAttributeName: [NSFont systemFontOfSize:size], NSForegroundColorAttributeName: color(paint)};
        const NSSize extent = [text sizeWithAttributes:how];
        image = draw(NSMakeSize(ceil(extent.width), ceil(extent.height)), scale, ^{ [text drawAtPoint:NSZeroPoint withAttributes:how]; });
    }
    if (!image) return nil;
    return legendPictures[name] = CFBridgingRelease(image);
}

// ACROSS and UP: where the picture is in PLACE, 0 left or bottom, 1 right or top.
- (void)write:(id)picture in:(CALayer *)layer over:(NSRect)place across:(CGFloat)across up:(CGFloat)up {
    layer.contents = picture;
    if (!picture) return;
    CGImageRef image = (__bridge CGImageRef)picture;
    const CGFloat w = CGImageGetWidth(image) / scale, h = CGImageGetHeight(image) / scale;
    layer.contentsScale = scale;
    layer.frame = NSMakeRect(round((NSMinX(place) + (NSWidth(place) - w) * across) * scale) / scale,
                             round((NSMinY(place) + (NSHeight(place) - h) * up) * scale) / scale, w, h);
}

- (NSRect)capOf:(unsigned)key grown:(BOOL)grown {
    const TouchRect r = touch_rect(key, _part, (float)NSWidth(self.bounds), [self keysHeight]);
    if (!r.w) return NSZeroRect;
    const NSRect cell = [self place:r];
    const CGFloat gap = round(self.row * (grown ? 0.015 : 0.05) * scale) / scale;
    return NSInsetRect(cell, gap, gap);
}

- (Cap)lookOf:(unsigned)key {
    if (shown.kind == TOUCH_FLICK && key == shown.key) return CapChosen;
    const uint8_t usage = kTouchKeys[key].usage;
    const BOOL on = touch_is_on(&shown, key), word = kTouchKeys[key].name && usage != kTouchSpace;
    if ((on && touch_modifier(key)) || (capsLit && usage == kTouchCapsLock)) return CapHeld;
    return word ? (on ? CapWordDown : CapWord) : (on ? CapLetterDown : CapLetter);
}

- (void)putCap:(unsigned)key {
    look[key] = [self lookOf:key];
    const BOOL letterDown = look[key] == CapLetterDown || look[key] == CapChosen;
    const NSRect place = [self capOf:key grown:letterDown];
    if (NSIsEmptyRect(place)) {
        cap[key].contents = nil;
        return;
    }
    [self put:look[key] in:cap[key] over:place];
}

- (void)writeLegend:(unsigned)key {
    const NSRect place = [self capOf:key grown:NO];
    if (NSIsEmptyRect(place)) {
        legend[key].contents = nil;
        upper[key].contents = nil;
        flick[key].contents = nil;
        return;
    }
    const Paint paint = ink(look[key], dark);
    const CGFloat row = self.row;
    NSString *text = key < texts.count && kTouchKeys[key].usage != kTouchSpace ? texts[key] : @"";
    NSString *above = key < upperTexts.count ? upperTexts[key] : @"";
    NSString *corner = key < flickTexts.count ? flickTexts[key] : @"";
    if (shown.kind == TOUCH_FLICK && key == shown.key && corner.length) {
        [self write:[self pictureOf:corner symbol:NO size:row * 0.36 ink:paint] in:legend[key] over:place across:0.5 up:0.5];
        upper[key].contents = nil;
        flick[key].contents = nil;
        return;
    }
    if (touch_is_symbol(key)) {
        [self write:[self pictureOf:text symbol:YES size:row * 0.24 ink:paint] in:legend[key] over:place across:0.5 up:0.5];
        upper[key].contents = nil;
        flick[key].contents = nil;
    } else if (kTouchKeys[key].name) {
        const TouchRect whole = touch_rect(key, kTouchWhole, 1, 1);
        [self write:[self pictureOf:text symbol:NO size:row * (_floating ? 0.18 : 0.2) ink:paint] in:legend[key]
               over:NSInsetRect(place, row * 0.12, row * 0.07) across:whole.x + whole.w / 2 < 0.5f ? 0 : 1 up:0];
        upper[key].contents = nil;
        flick[key].contents = nil;
    } else {
        const BOOL both = above.length > 0;
        Paint faint = paint;
        faint.a = 0.6;
        [self write:[self pictureOf:text symbol:NO size:row * (both ? 0.27 : 0.33) ink:paint] in:legend[key] over:place across:0.5
                 up:both ? 0.14 : (corner.length ? 0.44 : 0.5)];
        [self write:both ? [self pictureOf:above symbol:NO size:row * 0.21 ink:faint] : nil in:upper[key] over:place across:0.5 up:0.88];
        if (!both && corner.length) {
            Paint subtle = paint;
            subtle.a = dark ? 0.46 : 0.40;
            const NSRect inset = NSInsetRect(place, MAX(2.0, row * 0.06), MAX(1.5, row * 0.04));
            [self write:[self pictureOf:corner symbol:NO size:MAX(7.5, row * 0.165) ink:subtle] in:flick[key] over:inset across:0.92 up:0.90];
        } else {
            flick[key].contents = nil;
        }
    }
}

- (void)putFloatingBar {
    if (!_floating || NSWidth(self.bounds) < 40.0 || NSHeight(self.bounds) <= kTouchMiniBarHeight) {
        bar.contents = nil;
        bar.frame = CGRectZero;
        return;
    }
    const NSSize barSize = NSMakeSize(NSWidth(self.bounds), kTouchMiniBarHeight);
    const BOOL isDark = dark;
    CGImageRef img = draw(barSize, scale, ^{
        NSColor *pillColor = isDark ? [NSColor colorWithWhite:1.0 alpha:0.38] : [NSColor colorWithWhite:0.15 alpha:0.32];
        [pillColor setFill];
        const CGFloat pillW = 42.0, pillH = 5.0;
        NSRect pillRect = NSMakeRect(round((barSize.width - pillW) * 0.5), round((barSize.height - pillH) * 0.5), pillW, pillH);
        [[NSBezierPath bezierPathWithRoundedRect:pillRect xRadius:pillH * 0.5 yRadius:pillH * 0.5] fill];

        NSColor *iconColor = isDark ? [NSColor colorWithWhite:0.95 alpha:0.78] : [NSColor colorWithWhite:0.12 alpha:0.72];
        NSImageSymbolConfiguration *cfg = [[NSImageSymbolConfiguration configurationWithPointSize:11.5 weight:NSFontWeightSemibold]
            configurationByApplyingConfiguration:[NSImageSymbolConfiguration configurationWithHierarchicalColor:iconColor]];
        NSImage *expand = [[NSImage imageWithSystemSymbolName:@"arrow.up.left.and.arrow.down.right"
                                     accessibilityDescription:@"Expand Keyboard"] imageWithSymbolConfiguration:cfg];
        if (expand) {
            const CGFloat ex = barSize.width - kTouchMiniExpandWidth * 0.5 - expand.size.width * 0.5;
            const CGFloat ey = round((barSize.height - expand.size.height) * 0.5);
            [expand drawInRect:NSMakeRect(ex, ey, expand.size.width, expand.size.height)];
        }
    });
    bar.contents = CFBridgingRelease(img);
    bar.contentsScale = scale;
    bar.frame = NSMakeRect(0, 0, barSize.width, barSize.height);
}

- (void)change:(void (^)(void))changes {
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    changes();
    [CATransaction commit];
}

// For a new size, scale or appearance: the pictures are drawn again.
- (void)arrange {
    if (!forms) return;  // AppKit sizes the view before there is anything in it
    const CGFloat nowScale = self.window ? self.window.backingScaleFactor : 2;
    const BOOL nowDark = [[self.effectiveAppearance bestMatchFromAppearancesWithNames:@[NSAppearanceNameAqua, NSAppearanceNameDarkAqua]]
        isEqual:NSAppearanceNameDarkAqua];
    if (legendPictures && nowScale == scale && nowDark == dark && NSEqualSizes(arranged, self.bounds.size) &&
        arrangedPart == _part && arrangedFloating == _floating)
        return;
    scale = nowScale, dark = nowDark, arranged = self.bounds.size, arrangedPart = _part, arrangedFloating = _floating;
    legendPictures = [NSMutableDictionary new];
    for (unsigned i = 0; i < CapCount; ++i) capPictures[i] = nil;
    if (self.superview && self.superview.wantsLayer) {
        self.superview.layer.cornerRadius = _floating ? kTouchMiniCornerRadius : 0.0;
        self.superview.layer.masksToBounds = _floating;
    }
    if (NSIsEmptyRect(self.bounds)) return;
    [self change:^{
        self->tint.backgroundColor = color(kTint[self->dark]).CGColor;
        for (CALayer *all in @[self->tint, self->caps, self->legends, self->forms]) all.frame = self.bounds;
        for (unsigned key = 0; key < kTouchKeyCount; ++key) [self putCap:key], [self writeLegend:key];
        [self putFloatingBar];
        [self putForms];
    }];
}

- (void)setPart:(TouchPart)part {
    if (_part == part) return;
    _part = part;
    [self arrange];
}

- (void)setFloating:(BOOL)floating {
    if (_floating == floating) return;
    _floating = floating;
    [self arrange];
}

- (void)setFrameSize:(NSSize)size {
    [super setFrameSize:size];
    [self arrange];
}

- (void)viewDidMoveToWindow {
    [self arrange];
}

- (void)viewDidChangeBackingProperties {
    [self arrange];
}

- (void)viewDidChangeEffectiveAppearance {
    [self arrange];
}

- (void)showLegends:(NSArray<NSString *> *)now upper:(NSArray<NSString *> *)nowUpper {
    NSArray *before = texts, *beforeUpper = upperTexts;
    texts = now, upperTexts = nowUpper;
    if (!arranged.width) return;
    [self change:^{
        for (unsigned key = 0; key < kTouchKeyCount; ++key)
            if (key >= before.count || ![before[key] isEqual:now[key]] ||
                key >= beforeUpper.count || ![beforeUpper[key] isEqual:nowUpper[key]])
                [self writeLegend:key];
    }];
}

- (void)showFlickLegends:(NSArray<NSString *> *)nowFlicks {
    NSArray *before = flickTexts;
    flickTexts = nowFlicks ?: @[];
    if (!arranged.width) return;
    [self change:^{
        for (unsigned key = 0; key < kTouchKeyCount; ++key) {
            NSString *oldStr = key < before.count ? before[key] : @"";
            NSString *newStr = key < self->flickTexts.count ? self->flickTexts[key] : @"";
            if (![oldStr isEqual:newStr]) [self writeLegend:key];
        }
    }];
}

- (void)showHands:(const TouchHands *)hands capsLock:(BOOL)capsLock {
    const enum TouchHoldKind beforeKind = shown.kind;
    const unsigned beforeKey = shown.key;
    shown = *hands, capsLit = capsLock;
    if (!arranged.width) return;
    [self change:^{
        for (unsigned key = 0; key < kTouchKeyCount; ++key) {
            const Cap oldLook = self->look[key];
            const Paint before = ink(oldLook, self->dark);
            const Cap nextLook = [self lookOf:key];
            const BOOL flickChanged = (beforeKind == TOUCH_FLICK && key == beforeKey) ||
                                      (self->shown.kind == TOUCH_FLICK && key == self->shown.key);
            if (nextLook == oldLook && !flickChanged) continue;
            [self putCap:key];
            if (ink(self->look[key], self->dark).r != before.r || oldLook == CapChosen || self->look[key] == CapChosen || flickChanged)
                [self writeLegend:key];
        }
        // A trackpad has no legends.
        self->legends.opacity = self->shown.kind == TOUCH_CURSOR ? 0.15 : 1;
        if (self->formTexts) [self putForms];
    }];
}

- (void)showForms:(NSArray<NSString *> *)now {
    formTexts = now;
    [self change:^{ [self putForms]; }];
}

// The letter's forms, over the row above it, in the keyboard's own window.
- (void)putForms {
    forms.sublayers = nil;
    if (!formTexts || !arranged.width) return;
    const float width = (float)NSWidth(self.bounds), height = [self keysHeight];
    if (!touch_rect(shown.key, _part, width, height).w) return;
    const unsigned count = (unsigned)formTexts.count;
    NSRect all = NSZeroRect;
    for (unsigned i = 0; i < count; ++i) all = NSUnionRect(all, [self place:touch_form_rect(shown.key, i, count, _part, width, height)]);
    CALayer *bubble = [CALayer layer];
    [self put:CapForms in:bubble over:all];
    [forms addSublayer:bubble];
    for (unsigned i = 0; i < count; ++i) {
        const NSRect place = [self place:touch_form_rect(shown.key, i, count, _part, width, height)];
        const Cap which = i == shown.chosen ? CapChosen : CapForms;
        if (which == CapChosen) {
            CALayer *under = [CALayer layer];
            [self put:which in:under over:NSInsetRect(place, 4, 4)];
            [forms addSublayer:under];
        }
        CALayer *text = [CALayer layer];
        [self write:[self pictureOf:formTexts[i] symbol:NO size:self.row * 0.33 ink:ink(which, dark)] in:text over:place across:0.5 up:0.5];
        [forms addSublayer:text];
    }
}

#pragma mark Fingers

- (void)forgetFingers {
    [fingers removeAllObjects];
    [contactPoints removeAllObjects];
    [contactTimes removeAllObjects];
    [deferredDownPoints removeAllObjects];
    pinchFirst = pinchSecond = nil;
    touch_pinch_reset(&pinch);
    pinchConsumedGesture = NO;
    dragBarFinger = expandBarFinger = nil;
    latest = nil;
}

// From the top left corner.
- (NSPoint)pointOf:(NSPoint)p {
    return NSMakePoint(p.x, NSHeight(self.bounds) - p.y);
}

// Converts top-left local board point to AppKit screen coordinates.
- (NSPoint)screenPointOfTopLeft:(NSPoint)p {
    const NSPoint viewPt = NSMakePoint(p.x, NSHeight(self.bounds) - p.y);
    if (!self.window) return viewPt;
    return [self.window convertPointToScreen:[self convertPoint:viewPt toView:nil]];
}

- (NSPoint)point:(NSPoint)p on:(TouchBoard *)half {
    return [half pointOf:[half convertPoint:[half.window convertPointFromScreen:[self screenPointOfTopLeft:p]] fromView:nil]];
}

// While a finger is down on one half, WindowServer gives that half's window every finger that follows, wherever it lands. A finger
// belongs to the half it came down on until it lifts; what two fingers do together is measured here, where both arrive.
- (TouchBoard *)halfAt:(NSPoint)p {
    TouchBoard *half = self.other;
    if (NSPointInRect(p, self.bounds)) return self;
    return half && _part != kTouchWhole && half.part != kTouchWhole && NSPointInRect([self point:p on:half], half.bounds) ? half : nil;
}

// The other half, when it has the finger.
- (TouchBoard *)halfWith:(id<NSCopying>)finger {
    TouchBoard *half = self.other;
    return half && !fingers[finger] && half->fingers[finger] ? half : nil;
}

- (void)flushDeferredKeysAt:(NSTimeInterval)time {
    if (!deferredDownPoints.count) return;
    NSArray *keys = [deferredDownPoints.allKeys copy];
    for (id<NSCopying> f in keys) {
        NSValue *val = deferredDownPoints[f];
        [deferredDownPoints removeObjectForKey:f];
        if (val) [self press:f point:val.pointValue at:time];
    }
}

- (void)lift:(id<NSCopying>)finger at:(NSTimeInterval)time {
    TouchBoard *half = [self halfWith:finger];
    if (half) return [half lift:finger at:time];
    NSNumber *key = fingers[finger];
    if (!key) return;
    [fingers removeObjectForKey:finger];
    [self.hands lift:key.unsignedIntValue at:time];
}

- (void)press:(id<NSCopying>)finger point:(NSPoint)p at:(NSTimeInterval)time {
    if (self.deaf) return;
    TouchBoard *half = [self halfAt:p];
    if (half && half != self) return [half press:finger point:[self point:p on:half] at:time];
    const float w = (float)NSWidth(self.bounds), h = (float)NSHeight(self.bounds);
    if (_floating && touch_mini_in_bottom_bar((float)p.x, (float)p.y, w, h)) {
        if (touch_mini_in_expand_button((float)p.x, (float)p.y, w, h)) {
            expandBarFinger = finger;
        } else {
            dragBarFinger = finger;
            dragLastScreen = [self screenPointOfTopLeft:p];
        }
        return;
    }
    const unsigned key = touch_hit((float)p.x, (float)p.y, _part, w, [self keysHeight]);
    [self lift:finger at:time];
    if (key == kTouchKeyCount) return;
    fingers[finger] = @(key);
    if (shown.kind != TOUCH_CURSOR) {  // a hand that rests on the keys does not take the cursor over
        half = self.other;
        if (half) half->latest = nil;
        latest = finger;
    }
    [self.hands press:key on:self point:p at:time];
}

- (void)move:(id<NSCopying>)finger point:(NSPoint)p {
    TouchBoard *half = [self halfWith:finger];
    if (half) return [half move:finger point:[self point:p on:half]];
    if (dragBarFinger && [(NSObject *)dragBarFinger isEqual:finger]) {
        const NSPoint nowScreen = [self screenPointOfTopLeft:p];
        const NSPoint delta = NSMakePoint(nowScreen.x - dragLastScreen.x, nowScreen.y - dragLastScreen.y);
        dragLastScreen = nowScreen;
        if ([self.hands respondsToSelector:@selector(dragFloatingBy:ended:)]) {
            [self.hands dragFloatingBy:delta ended:NO];
        }
        return;
    }
    NSNumber *key = fingers[finger];
    // Two fingers can be on one key. The way is measured from where the later one came down, so only that one's moves count: the
    // first one's place, lower on the key, would look like a pull downward.
    if (!key || ![(NSObject *)finger isEqual:latest]) return;
    if (shown.kind != TOUCH_NO_HOLD && key.unsignedIntValue == shown.key) [self.hands move:shown.key on:self point:p];
}

- (void)beginTouch:(id<NSCopying>)finger point:(NSPoint)p at:(NSTimeInterval)time {
    if (self.deaf) return;
    contactPoints[finger] = [NSValue valueWithPoint:p];
    contactTimes[finger] = @(time);
    if (pinchConsumedGesture) return;

    if (contactPoints.count == 2 && !dragBarFinger && !expandBarFinger && shown.kind != TOUCH_CURSOR) {
        id<NSCopying> other = nil;
        for (id<NSCopying> k in contactPoints) {
            if (![(NSObject *)k isEqual:finger]) { other = k; break; }
        }
        if (other) {
            const NSPoint p1 = contactPoints[other].pointValue;
            const double t1 = contactTimes[other].doubleValue;
            if (touch_pinch_begin(&pinch, (float)p1.x, (float)p1.y, t1, (float)p.x, (float)p.y, time)) {
                pinchFirst = other;
                pinchSecond = finger;
                deferredDownPoints[finger] = [NSValue valueWithPoint:p];
                return;
            }
        }
    }
    [self press:finger point:p at:time];
}

- (void)moveTouch:(id<NSCopying>)finger point:(NSPoint)p {
    contactPoints[finger] = [NSValue valueWithPoint:p];
    if (pinchConsumedGesture) return;

    if (pinch.active && pinchFirst && pinchSecond &&
        ([(NSObject *)finger isEqual:pinchFirst] || [(NSObject *)finger isEqual:pinchSecond])) {
        NSValue *v1 = contactPoints[pinchFirst], *v2 = contactPoints[pinchSecond];
        if (v1 && v2) {
            float cx = 0, cy = 0;
            const TouchPinchAction act = touch_pinch_update(&pinch,
                                                            (float)v1.pointValue.x, (float)v1.pointValue.y,
                                                            (float)v2.pointValue.x, (float)v2.pointValue.y,
                                                            _floating, &cx, &cy);
            if (act != TOUCH_PINCH_NONE) {
                pinchConsumedGesture = YES;
                [deferredDownPoints removeAllObjects];
                pinchFirst = pinchSecond = nil;
                touch_pinch_reset(&pinch);
                if ([self.hands respondsToSelector:@selector(pinch:on:center:)]) {
                    [self.hands pinch:(act == TOUCH_PINCH_IN) on:self center:[self screenPointOfTopLeft:NSMakePoint(cx, cy)]];
                }
                return;
            }
            if (!pinch.active) {
                // Parallel pan cancelled pinch candidacy: commit deferred key immediately.
                const double t = contactTimes[pinchSecond] ? contactTimes[pinchSecond].doubleValue : 0;
                pinchFirst = pinchSecond = nil;
                [self flushDeferredKeysAt:t];
            } else {
                return;
            }
        }
    }
    [self move:finger point:p];
}

- (void)endTouch:(id<NSCopying>)finger point:(NSPoint)p at:(NSTimeInterval)time {
    [contactPoints removeObjectForKey:finger];
    [contactTimes removeObjectForKey:finger];

    if (dragBarFinger && [(NSObject *)dragBarFinger isEqual:finger]) {
        dragBarFinger = nil;
        if ([self.hands respondsToSelector:@selector(dragFloatingBy:ended:)]) {
            [self.hands dragFloatingBy:NSZeroPoint ended:YES];
        }
        return;
    }
    if (expandBarFinger && [(NSObject *)expandBarFinger isEqual:finger]) {
        expandBarFinger = nil;
        const float w = (float)NSWidth(self.bounds), h = (float)NSHeight(self.bounds);
        if (_floating && touch_mini_in_expand_button((float)p.x, (float)p.y, w, h) &&
            [self.hands respondsToSelector:@selector(expandFromFloating)]) {
            [self.hands expandFromFloating];
        }
        return;
    }

    if (pinchConsumedGesture) {
        if (!contactPoints.count) pinchConsumedGesture = NO;
        [deferredDownPoints removeObjectForKey:finger];
        [self lift:finger at:time];
        return;
    }

    if (pinch.active && pinchFirst && pinchSecond &&
        ([(NSObject *)finger isEqual:pinchFirst] || [(NSObject *)finger isEqual:pinchSecond])) {
        touch_pinch_reset(&pinch);
        pinchFirst = pinchSecond = nil;
        [self flushDeferredKeysAt:time];
    }

    [self lift:finger at:time];
}

// One event can carry a finger that lifts and one that lands, and then comes twice.
- (void)touches:(NSEvent *)event {
    if (event == seen) return;
    seen = event;
    NSSet<NSTouch *> *began = [event touchesMatchingPhase:NSTouchPhaseBegan inView:self];
    NSSet<NSTouch *> *moved = [event touchesMatchingPhase:NSTouchPhaseMoved inView:self];
    NSSet<NSTouch *> *ended = [event touchesMatchingPhase:NSTouchPhaseEnded | NSTouchPhaseCancelled inView:self];

    for (NSTouch *t in moved)
        [self moveTouch:(id<NSCopying>)t.identity point:[self pointOf:[t locationInView:self]]];
    for (NSTouch *t in ended)
        [self endTouch:(id<NSCopying>)t.identity point:[self pointOf:[t locationInView:self]] at:event.timestamp];

    // If two fingers arrive in the very same event with pinch spacing, defer both until pinch vs tap resolves.
    if (began.count == 2 && contactPoints.count == 0 && !self.deaf && !dragBarFinger && !expandBarFinger && shown.kind != TOUCH_CURSOR) {
        NSArray<NSTouch *> *pair = began.allObjects;
        const NSPoint p1 = [self pointOf:[pair[0] locationInView:self]];
        const NSPoint p2 = [self pointOf:[pair[1] locationInView:self]];
        if (touch_pinch_begin(&pinch, (float)p1.x, (float)p1.y, event.timestamp, (float)p2.x, (float)p2.y, event.timestamp)) {
            id<NSCopying> f1 = (id<NSCopying>)pair[0].identity, f2 = (id<NSCopying>)pair[1].identity;
            contactPoints[f1] = [NSValue valueWithPoint:p1];
            contactPoints[f2] = [NSValue valueWithPoint:p2];
            contactTimes[f1] = @(event.timestamp);
            contactTimes[f2] = @(event.timestamp);
            deferredDownPoints[f1] = [NSValue valueWithPoint:p1];
            deferredDownPoints[f2] = [NSValue valueWithPoint:p2];
            pinchFirst = f1;
            pinchSecond = f2;
            return;
        }
    }

    for (NSTouch *t in began)
        [self beginTouch:(id<NSCopying>)t.identity point:[self pointOf:[t locationInView:self]] at:event.timestamp];
}

- (void)magnifyWithEvent:(NSEvent *)event {
    if (self.deaf) return;
    if (event.phase == NSEventPhaseBegan) {
        magnifyAccum = 0.0;
        magnifyCommitted = NO;
    }
    magnifyAccum += event.magnification;
    if (!magnifyCommitted) {
        const TouchPinchAction act = touch_pinch_magnify((float)magnifyAccum, _floating);
        if (act != TOUCH_PINCH_NONE) {
            magnifyCommitted = YES;
            const NSPoint localTopLeft = [self pointOf:[self convertPoint:event.locationInWindow fromView:nil]];
            if ([self.hands respondsToSelector:@selector(pinch:on:center:)]) {
                [self.hands pinch:(act == TOUCH_PINCH_IN) on:self center:[self screenPointOfTopLeft:localTopLeft]];
            }
        }
    }
    if (event.phase == NSEventPhaseEnded || event.phase == NSEventPhaseCancelled) {
        magnifyAccum = 0.0;
        magnifyCommitted = NO;
    }
}

- (BOOL)acceptsFirstMouse:(NSEvent *)event {
    (void)event;
    return YES;
}

// A pen comes as a mouse, and a mouse may type as well.
- (void)mouseDown:(NSEvent *)event {
    [self press:@"mouse" point:[self pointOf:[self convertPoint:event.locationInWindow fromView:nil]] at:event.timestamp];
}

- (void)mouseDragged:(NSEvent *)event {
    [self move:@"mouse" point:[self pointOf:[self convertPoint:event.locationInWindow fromView:nil]]];
}

- (void)mouseUp:(NSEvent *)event {
    const NSPoint pt = [self pointOf:[self convertPoint:event.locationInWindow fromView:nil]];
    if (dragBarFinger || expandBarFinger) {
        [self endTouch:@"mouse" point:pt at:event.timestamp];
        return;
    }
    [self lift:@"mouse" at:event.timestamp];
}
@end

// What AppKit asks a window for when a finger comes down, and what it asks with (macOS 27.2.1, _touchTargetViewForPosition).
@protocol TouchPlace
- (NSPoint)point;  // in the window
@end
@interface NSWindow (TouchPlace)
- (NSView *)hitTestForContext:(id<TouchPlace>)context;
@end

@implementation TouchPanel
// A finger without a view reaches no gesture recognizer. One on the other half is outside this window, which has no view there.
- (NSView *)hitTestForContext:(id<TouchPlace>)context {
    TouchBoard *board = self.board;
    return [super hitTestForContext:context] ?: [board halfAt:[board pointOf:[board convertPoint:context.point fromView:nil]]] ? board : nil;
}
@end

TouchPanel *touchPanel(TouchBoard *board) {
    // Borderless and without activation: it can never be the key window, the text keeps the focus.
    TouchPanel *panel = [[TouchPanel alloc] initWithContentRect:NSZeroRect
                                                      styleMask:NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel
                                                        backing:NSBackingStoreBuffered defer:NO];
    panel.board = board;
    panel.level = kCGAssistiveTechHighWindowLevel;
    panel.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorFullScreenAuxiliary |
                               NSWindowCollectionBehaviorStationary | NSWindowCollectionBehaviorIgnoresCycle;
    panel.hidesOnDeactivate = NO;
    panel.canBecomeVisibleWithoutLogin = YES;
    panel.animationBehavior = NSWindowAnimationBehaviorNone;
    panel.opaque = NO;
    panel.hasShadow = NO;
    panel.backgroundColor = NSColor.clearColor;
    panel.contentView.wantsLayer = YES;
    // The one blur there is.
    NSVisualEffectView *backdrop = [[NSVisualEffectView alloc] initWithFrame:panel.contentView.bounds];
    backdrop.wantsLayer = YES;
    backdrop.material = NSVisualEffectMaterialHUDWindow;
    backdrop.blendingMode = NSVisualEffectBlendingModeBehindWindow;
    backdrop.state = NSVisualEffectStateActive;  // this application never is
    backdrop.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    board.frame = backdrop.bounds;
    [backdrop addSubview:board];
    [panel.contentView addSubview:backdrop];
    return panel;
}
