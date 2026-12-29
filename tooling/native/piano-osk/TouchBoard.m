// SPDX-License-Identifier: BSD-2-Clause-Patent
// The keyboard in the manner of an iPad's. Two layers for each key, the cap and its legend, both pictures drawn once for a size and
// an appearance: a key that goes down changes the picture of its cap, and nothing is drawn. How the fingers reach it is from
// onepluspad-2pro-macos 99d7077f, userland/osk/TouchKeyboard.m (NOTICE).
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
    CGContextRef c = CGBitmapContextCreate(NULL, (size_t)ceil(size.width * scale), (size_t)ceil(size.height * scale), 8, 0, space,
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
    NSEvent *seen;

    CALayer *tint, *caps, *legends, *forms;
    CALayer *cap[kTouchKeyCount], *legend[kTouchKeyCount], *upper[kTouchKeyCount];
    NSArray<NSString *> *texts, *upperTexts, *formTexts;
    TouchHands shown;
    BOOL capsLit, dark;
    CGFloat scale;
    NSSize arranged;
    TouchPart arrangedPart;
    Cap look[kTouchKeyCount];
    id capPictures[CapCount];
    NSMutableDictionary<NSString *, id> *legendPictures;
}

- (instancetype)initWithFrame:(NSRect)frame {
    self = [super initWithFrame:frame];
    arrangedPart = (TouchPart)-1;
    fingers = [NSMutableDictionary new];
    texts = upperTexts = @[];
    self.wantsLayer = YES;
    self.layerContentsRedrawPolicy = NSViewLayerContentsRedrawNever;
    self.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    CALayer *root = self.layer;
    [root addSublayer:tint = [CALayer layer]];
    [root addSublayer:caps = [CALayer layer]];
    [root addSublayer:legends = [CALayer layer]];
    [root addSublayer:forms = [CALayer layer]];
    for (unsigned key = 0; key < kTouchKeyCount; ++key) {
        [caps addSublayer:cap[key] = [CALayer layer]];
        [legends addSublayer:legend[key] = [CALayer layer]];
        [legends addSublayer:upper[key] = [CALayer layer]];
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

// Points from the bottom left corner, on whole pixels.
- (NSRect)place:(TouchRect)r {
    const CGFloat left = round(r.x * scale) / scale, right = round((r.x + r.w) * scale) / scale;
    const CGFloat top = round(r.y * scale) / scale, bottom = round((r.y + r.h) * scale) / scale;
    return NSMakeRect(left, NSHeight(self.bounds) - bottom, right - left, bottom - top);
}

- (CGFloat)row {
    return NSHeight(self.bounds) / kTouchRows;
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
    const TouchRect r = touch_rect(key, _part, (float)NSWidth(self.bounds), (float)NSHeight(self.bounds));
    if (!r.w) return NSZeroRect;
    const NSRect cell = [self place:r];
    const CGFloat gap = round(self.row * (grown ? 0.015 : 0.05) * scale) / scale;
    return NSInsetRect(cell, gap, gap);
}

- (Cap)lookOf:(unsigned)key {
    const uint8_t usage = kTouchKeys[key].usage;
    const BOOL on = touch_is_on(&shown, key), word = kTouchKeys[key].name && usage != kTouchSpace;
    if ((on && touch_modifier(key)) || (capsLit && usage == kTouchCapsLock)) return CapHeld;
    return word ? (on ? CapWordDown : CapWord) : (on ? CapLetterDown : CapLetter);
}

- (void)putCap:(unsigned)key {
    look[key] = [self lookOf:key];
    const BOOL letterDown = look[key] == CapLetterDown;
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
        return;
    }
    const Paint paint = ink(look[key], dark);
    const CGFloat row = self.row;
    NSString *text = key < texts.count && kTouchKeys[key].usage != kTouchSpace ? texts[key] : @"";
    NSString *above = key < upperTexts.count ? upperTexts[key] : @"";
    if (touch_is_symbol(key)) {
        [self write:[self pictureOf:text symbol:YES size:row * 0.24 ink:paint] in:legend[key] over:place across:0.5 up:0.5];
    } else if (kTouchKeys[key].name) {
        const TouchRect whole = touch_rect(key, kTouchWhole, 1, 1);
        [self write:[self pictureOf:text symbol:NO size:row * 0.2 ink:paint] in:legend[key]
               over:NSInsetRect(place, row * 0.12, row * 0.07) across:whole.x + whole.w / 2 < 0.5f ? 0 : 1 up:0];
    } else {
        const BOOL both = above.length > 0;
        Paint faint = paint;
        faint.a = 0.6;
        [self write:[self pictureOf:text symbol:NO size:row * (both ? 0.27 : 0.33) ink:paint] in:legend[key] over:place across:0.5
                 up:both ? 0.14 : 0.5];
        [self write:both ? [self pictureOf:above symbol:NO size:row * 0.21 ink:faint] : nil in:upper[key] over:place across:0.5 up:0.88];
    }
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
    if (legendPictures && nowScale == scale && nowDark == dark && NSEqualSizes(arranged, self.bounds.size) && arrangedPart == _part) return;
    scale = nowScale, dark = nowDark, arranged = self.bounds.size, arrangedPart = _part;
    legendPictures = [NSMutableDictionary new];
    for (unsigned i = 0; i < CapCount; ++i) capPictures[i] = nil;
    if (NSIsEmptyRect(self.bounds)) return;
    [self change:^{
        self->tint.backgroundColor = color(kTint[self->dark]).CGColor;
        for (CALayer *all in @[self->tint, self->caps, self->legends, self->forms]) all.frame = self.bounds;
        for (unsigned key = 0; key < kTouchKeyCount; ++key) [self putCap:key], [self writeLegend:key];
        [self putForms];
    }];
}

- (void)setPart:(TouchPart)part {
    if (_part == part) return;
    _part = part;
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
            if (key >= before.count || ![before[key] isEqual:now[key]] || ![beforeUpper[key] isEqual:nowUpper[key]]) [self writeLegend:key];
    }];
}

- (void)showHands:(const TouchHands *)hands capsLock:(BOOL)capsLock {
    shown = *hands, capsLit = capsLock;
    if (!arranged.width) return;
    [self change:^{
        for (unsigned key = 0; key < kTouchKeyCount; ++key) {
            const Paint before = ink(self->look[key], self->dark);
            if ([self lookOf:key] == self->look[key]) continue;
            [self putCap:key];
            if (ink(self->look[key], self->dark).r != before.r) [self writeLegend:key];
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
    const float width = (float)NSWidth(self.bounds), height = (float)NSHeight(self.bounds);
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
}

// From the top left corner.
- (NSPoint)pointOf:(NSPoint)p {
    return NSMakePoint(p.x, NSHeight(self.bounds) - p.y);
}

- (void)lift:(id<NSCopying>)finger at:(NSTimeInterval)time {
    NSNumber *key = fingers[finger];
    if (!key) return;
    [fingers removeObjectForKey:finger];
    [self.hands lift:key.unsignedIntValue at:time];
}

- (void)press:(id<NSCopying>)finger point:(NSPoint)p at:(NSTimeInterval)time {
    if (self.deaf) return;
    const NSSize size = self.bounds.size;
    const unsigned key = touch_hit((float)p.x, (float)p.y, _part, (float)size.width, (float)size.height);
    [self lift:finger at:time];
    if (key == kTouchKeyCount) return;
    fingers[finger] = @(key);
    [self.hands press:key on:self point:p at:time];
}

- (void)move:(id<NSCopying>)finger point:(NSPoint)p {
    NSNumber *key = fingers[finger];
    if (key && shown.kind != TOUCH_NO_HOLD && key.unsignedIntValue == shown.key) [self.hands move:shown.key on:self point:p];
}

// One event can carry a finger that lifts and one that lands, and then comes twice.
- (void)touches:(NSEvent *)event {
    if (event == seen) return;
    seen = event;
    for (NSTouch *t in [event touchesMatchingPhase:NSTouchPhaseMoved inView:self])
        [self move:(id<NSCopying>)t.identity point:[self pointOf:[t locationInView:self]]];
    for (NSTouch *t in [event touchesMatchingPhase:NSTouchPhaseEnded | NSTouchPhaseCancelled inView:self])
        [self lift:(id<NSCopying>)t.identity at:event.timestamp];
    for (NSTouch *t in [event touchesMatchingPhase:NSTouchPhaseBegan inView:self])
        [self press:(id<NSCopying>)t.identity point:[self pointOf:[t locationInView:self]] at:event.timestamp];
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
    [self lift:@"mouse" at:event.timestamp];
}
@end

NSPanel *touchPanel(TouchBoard *board) {
    // Borderless and without activation: it can never be the key window, the text keeps the focus.
    NSPanel *panel = [[NSPanel alloc] initWithContentRect:NSZeroRect
                                                styleMask:NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel
                                                  backing:NSBackingStoreBuffered defer:NO];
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
    backdrop.material = NSVisualEffectMaterialHUDWindow;
    backdrop.blendingMode = NSVisualEffectBlendingModeBehindWindow;
    backdrop.state = NSVisualEffectStateActive;  // this application never is
    backdrop.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    board.frame = backdrop.bounds;
    [backdrop addSubview:board];
    [panel.contentView addSubview:backdrop];
    return panel;
}
