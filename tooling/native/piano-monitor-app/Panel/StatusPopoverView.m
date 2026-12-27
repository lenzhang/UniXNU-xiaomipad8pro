// SPDX-License-Identifier: BSD-2-Clause-Patent
// Apple Control Center–style Bento popover implementation for ErhaiStatus.
#import "StatusPopoverView.h"
#import "StatusFormat.h"
#include <math.h>
#include <string.h>

#pragma mark - Style

#import "PanelLayout.h"
static const CGFloat kCardRadius = 12.0;
static const CGFloat kButtonRadius = 8.0;
static const CGFloat kPillRadius = 6.0;
static const CGFloat kIconRadius = 9.0;
static const CGFloat kTrackRadius = 4.5;

static NSFont *textFont(CGFloat size, NSFontWeight weight) {
    return [NSFont systemFontOfSize:size weight:weight];
}

static NSFont *digitFont(CGFloat size, NSFontWeight weight) {
    return [NSFont monospacedDigitSystemFontOfSize:size weight:weight];
}

static NSFont *titleFont(void) { return textFont(11.5, NSFontWeightMedium); }
static NSFont *sectionFont(void) { return textFont(11.5, NSFontWeightSemibold); }
static NSFont *bodyFont(void) { return textFont(11.5, NSFontWeightRegular); }
static NSFont *pillFont(void) { return textFont(10.5, NSFontWeightMedium); }
static NSFont *captionFont(void) { return textFont(10.0, NSFontWeightRegular); }
static NSFont *footerFont(void) { return digitFont(10.5, NSFontWeightRegular); }

static NSColor *dynamicColor(NSColor *light, NSColor *dark) {
    return [NSColor colorWithName:nil dynamicProvider:^NSColor *(NSAppearance *appearance) {
        NSAppearanceName match = [appearance bestMatchFromAppearancesWithNames:@[NSAppearanceNameAqua,
                                                                                  NSAppearanceNameDarkAqua]];
        return [match isEqualToString:NSAppearanceNameDarkAqua] ? dark : light;
    }];
}

static NSColor *cardFill(BOOL hovered) {
    static NSColor *normal, *hover;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        normal = dynamicColor([NSColor colorWithWhite:1.0 alpha:0.62], [NSColor colorWithWhite:1.0 alpha:0.065]);
        hover = dynamicColor([NSColor colorWithWhite:1.0 alpha:0.76], [NSColor colorWithWhite:1.0 alpha:0.095]);
    });
    return hovered ? hover : normal;
}

static NSColor *trackColor(void) {
    static NSColor *color;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        color = dynamicColor([NSColor colorWithWhite:0.0 alpha:0.075], [NSColor colorWithWhite:1.0 alpha:0.09]);
    });
    return color;
}

static NSColor *fastChargeColor(void) {
    static NSColor *color;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ color = dynamicColor([NSColor systemTealColor], [NSColor systemMintColor]); });
    return color;
}

static NSColor *hairlineColor(void) {
    return [[NSColor separatorColor] colorWithAlphaComponent:0.45];
}

static NSColor *levelColor(int level) {
    if (level >= 4) return [NSColor systemRedColor];
    if (level >= 2) return [NSColor systemOrangeColor];
    if (level >= 1) return [NSColor systemYellowColor];
    return [NSColor systemGreenColor];
}

static int thermalLevel(NSProcessInfoThermalState state) {
    switch (state) {
        case NSProcessInfoThermalStateNominal: return 0;
        case NSProcessInfoThermalStateFair: return 1;
        case NSProcessInfoThermalStateSerious: return 2;
        case NSProcessInfoThermalStateCritical: return 4;
    }
    return 0;
}

static NSString *thermalText(NSProcessInfoThermalState state) {
    switch (state) {
        case NSProcessInfoThermalStateNominal: return L(@"thermal.nominal");
        case NSProcessInfoThermalStateFair: return L(@"thermal.fair");
        case NSProcessInfoThermalStateSerious: return L(@"thermal.serious");
        case NSProcessInfoThermalStateCritical: return L(@"thermal.critical");
    }
    return L(@"thermal.nominal");
}

// kern.memorystatus_vm_pressure_level: 1 normal, 2 warn, 4 critical.
static int pressureLevel(int level) {
    return level >= 4 ? 4 : (level >= 2 ? 2 : 0);
}

static NSString *pressureText(int level) {
    if (level >= 4) return L(@"mem.pressure.critical");
    if (level >= 2) return L(@"mem.pressure.warn");
    return L(@"mem.pressure.normal");
}

#pragma mark - Helpers

static NSTextField *makeLabel(NSFont *font, NSColor *color, NSTextAlignment align) {
    NSTextField *lbl = [NSTextField labelWithString:@""];
    lbl.font = font;
    lbl.textColor = color;
    lbl.alignment = align;
    lbl.lineBreakMode = NSLineBreakByTruncatingTail;
    return lbl;
}

// Sets the text only when it changed; returns whether it did.
static BOOL setText(NSTextField *label, NSString *text) {
    if ([label.stringValue isEqualToString:text]) return NO;
    label.stringValue = text;
    return YES;
}

// The width a label needs to show text untruncated (the cell insets its text by 2 points on each side).
static CGFloat labelWidth(NSTextField *label, NSString *text) {
    return ceil([text sizeWithAttributes:@{ NSFontAttributeName: label.font }].width) + 4.0;
}

static NSImage *symbolImage(NSString *name, CGFloat ptSize, NSFontWeight weight) {
    NSImageSymbolConfiguration *cfg = [NSImageSymbolConfiguration configurationWithPointSize:ptSize weight:weight];
    NSImage *img = [[NSImage imageWithSystemSymbolName:name accessibilityDescription:nil] imageWithSymbolConfiguration:cfg];
    img.template = YES;
    return img;
}

// The image view remembers its symbol in its identifier, so an unchanged symbol is not rebuilt every tick.
static void setSymbol(NSImageView *view, NSString *name, CGFloat ptSize) {
    if ([view.identifier isEqualToString:name]) return;
    view.identifier = name;
    view.image = symbolImage(name, ptSize, NSFontWeightMedium);
}

static NSImageView *makeSymbolView(NSString *name, CGFloat ptSize, NSColor *tint) {
    NSImageView *iv = [[NSImageView alloc] initWithFrame:NSZeroRect];
    iv.imageScaling = NSImageScaleProportionallyDown;
    iv.contentTintColor = tint;
    setSymbol(iv, name, ptSize);
    return iv;
}

static void drawTinted(NSImage *image, NSRect rect, NSColor *color) {
    CGContextRef ctx = NSGraphicsContext.currentContext.CGContext;
    CGContextSaveGState(ctx);
    CGContextBeginTransparencyLayerWithRect(ctx, rect, NULL);
    [image drawInRect:rect fromRect:NSZeroRect operation:NSCompositingOperationSourceOver fraction:1.0
       respectFlipped:YES hints:nil];
    [color setFill];
    NSRectFillUsingOperation(rect, NSCompositingOperationSourceAtop);
    CGContextEndTransparencyLayer(ctx);
    CGContextRestoreGState(ctx);
}

#pragma mark - Views

@interface ErhaiFlippedView : NSView
@end

@implementation ErhaiFlippedView
- (BOOL)isFlipped { return YES; }
@end

@interface ErhaiSquircleIconView : NSView
@end

@implementation ErhaiSquircleIconView

- (instancetype)initWithFrame:(NSRect)frameRect symbolName:(NSString *)symbolName {
    self = [super initWithFrame:frameRect];
    if (!self) return nil;
    NSImageView *symbol = makeSymbolView(symbolName, 15.5, [NSColor controlAccentColor]);
    symbol.frame = NSInsetRect(self.bounds, 5.0, 5.0);
    [self addSubview:symbol];
    return self;
}

- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSBezierPath *p = [NSBezierPath bezierPathWithRoundedRect:NSInsetRect(self.bounds, 0.5, 0.5) xRadius:kIconRadius
                                                      yRadius:kIconRadius];
    [[[NSColor controlAccentColor] colorWithAlphaComponent:0.16] setFill];
    [p fill];
    p.lineWidth = 0.5;
    [[[NSColor controlAccentColor] colorWithAlphaComponent:0.28] setStroke];
    [p stroke];
}

@end

@interface ErhaiHairlineView : NSView
@end

@implementation ErhaiHairlineView
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    [hairlineColor() setFill];
    NSRectFillUsingOperation(NSMakeRect(0, 0, self.bounds.size.width, 0.5), NSCompositingOperationSourceOver);
}
@end

@interface ErhaiDotView : NSView
@property (nonatomic, strong) NSColor *dotColor;
@end

@implementation ErhaiDotView
- (void)setDotColor:(NSColor *)dotColor {
    if ([_dotColor isEqual:dotColor]) return;
    _dotColor = dotColor;
    [self setNeedsDisplay:YES];
}
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    [_dotColor setFill];
    [[NSBezierPath bezierPathWithOvalInRect:NSInsetRect(self.bounds, 0.5, 0.5)] fill];
}
@end

@interface ErhaiBentoCardView : NSView
@property (nonatomic, copy, nullable) void (^onClick)(void);
@end

@implementation ErhaiBentoCardView {
    NSTrackingArea *_trackingArea;
    BOOL _hovered;
    BOOL _pressed;
}

- (BOOL)isFlipped { return YES; }

- (NSView *)hitTest:(NSPoint)point {
    NSView *hit = [super hitTest:point];
    return hit && self.onClick ? self : hit;
}

- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    if (_trackingArea) [self removeTrackingArea:_trackingArea];
    if (!self.onClick) return;
    NSTrackingAreaOptions opts = NSTrackingMouseEnteredAndExited | NSTrackingActiveAlways | NSTrackingInVisibleRect;
    _trackingArea = [[NSTrackingArea alloc] initWithRect:NSZeroRect options:opts owner:self userInfo:nil];
    [self addTrackingArea:_trackingArea];
}

- (void)setOnClick:(void (^)(void))onClick {
    _onClick = [onClick copy];
    [self updateTrackingAreas];
}

- (void)mouseEntered:(NSEvent *)event { (void)event; _hovered = YES; [self setNeedsDisplay:YES]; }
- (void)mouseExited:(NSEvent *)event { (void)event; _hovered = NO; _pressed = NO; [self setNeedsDisplay:YES]; }

- (void)mouseDown:(NSEvent *)event {
    if (!self.onClick) {
        [super mouseDown:event];
        return;
    }
    _pressed = YES;
    [self setNeedsDisplay:YES];
}

- (void)mouseUp:(NSEvent *)event {
    if (!self.onClick) {
        [super mouseUp:event];
        return;
    }
    BOOL wasPressed = _pressed;
    _pressed = NO;
    _hovered = NSPointInRect([self convertPoint:event.locationInWindow fromView:nil], self.bounds);
    [self setNeedsDisplay:YES];
    if (wasPressed && _hovered) self.onClick();
}

- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSBezierPath *path = [NSBezierPath bezierPathWithRoundedRect:NSInsetRect(self.bounds, 0.5, 0.5) xRadius:kCardRadius
                                                         yRadius:kCardRadius];
    [cardFill(_hovered || _pressed) setFill];
    [path fill];
    path.lineWidth = 0.5;
    [hairlineColor() setStroke];
    [path stroke];
}

@end

@interface ErhaiCircleIconButton : NSView
// A small accent dot at the top right, for news behind the button.
@property (nonatomic, assign) BOOL badge;
@property (nonatomic, copy, nullable) void (^onAction)(NSView *sender);
@end

@implementation ErhaiCircleIconButton {
    NSTrackingArea *_tracking;
    BOOL _hovered;
    BOOL _pressed;
}

- (BOOL)isFlipped { return YES; }

- (instancetype)initWithFrame:(NSRect)frame symbolName:(NSString *)symbolName pointSize:(CGFloat)ptSize {
    self = [super initWithFrame:frame];
    if (!self) return nil;
    NSImageView *icon = makeSymbolView(symbolName, ptSize, [NSColor secondaryLabelColor]);
    icon.frame = NSInsetRect(self.bounds, 4.0, 4.0);
    [self addSubview:icon];
    return self;
}

- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    if (_tracking) [self removeTrackingArea:_tracking];
    NSTrackingAreaOptions opts = NSTrackingMouseEnteredAndExited | NSTrackingActiveAlways | NSTrackingInVisibleRect;
    _tracking = [[NSTrackingArea alloc] initWithRect:NSZeroRect options:opts owner:self userInfo:nil];
    [self addTrackingArea:_tracking];
}

- (void)mouseEntered:(NSEvent *)e { (void)e; _hovered = YES; [self setNeedsDisplay:YES]; }
- (void)mouseExited:(NSEvent *)e { (void)e; _hovered = NO; _pressed = NO; [self setNeedsDisplay:YES]; }
- (void)mouseDown:(NSEvent *)e { (void)e; _pressed = YES; [self setNeedsDisplay:YES]; }

- (void)mouseUp:(NSEvent *)e {
    BOOL wasPressed = _pressed;
    _pressed = NO;
    _hovered = NSPointInRect([self convertPoint:e.locationInWindow fromView:nil], self.bounds);
    [self setNeedsDisplay:YES];
    if (wasPressed && _hovered && self.onAction) self.onAction(self);
}

- (void)setBadge:(BOOL)badge {
    if (_badge == badge) return;
    _badge = badge;
    [self setNeedsDisplay:YES];
}

- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    if (_badge) {
        [[NSColor controlAccentColor] setFill];
        [[NSBezierPath bezierPathWithOvalInRect:NSMakeRect(self.bounds.size.width - 7.0, 1.0, 6.0, 6.0)] fill];
    }
    if (!_hovered && !_pressed) return;
    [[[NSColor labelColor] colorWithAlphaComponent:(_pressed ? 0.14 : 0.08)] setFill];
    [[NSBezierPath bezierPathWithOvalInRect:NSInsetRect(self.bounds, 0.5, 0.5)] fill];
}

@end

#pragma mark - Pills

// Small pills label; buttons act.
typedef NS_ENUM(NSInteger, ErhaiPillSize) {
    ErhaiPillSmall,
    ErhaiPillButton,
};

typedef NS_ENUM(NSInteger, ErhaiPillStyle) {
    ErhaiPillStyleNeutral,
    ErhaiPillStyleCard,
    ErhaiPillStyleAccentSubtle,
    ErhaiPillStyleAccentSolid,
    ErhaiPillStyleFastCharge,
    ErhaiPillStylePlain,
};

@interface ErhaiPillView : NSView
@property (nonatomic, copy) NSString *text;
@property (nonatomic, assign) ErhaiPillStyle style;
@property (nonatomic, copy, nullable) NSString *symbolName;
@property (nonatomic, copy, nullable) void (^onAction)(void);
// Plain style only: the accent color for the text.
@property (nonatomic, assign) BOOL accentText;
- (CGFloat)fittedWidth;
@end

@implementation ErhaiPillView {
    NSFont *_font;
    CGFloat _padding;
    CGFloat _radius;
    NSImage *_symbol;
    NSTrackingArea *_tracking;
    BOOL _hovered;
    BOOL _pressed;
}

- (instancetype)initWithSize:(ErhaiPillSize)size style:(ErhaiPillStyle)style {
    self = [super initWithFrame:NSZeroRect];
    if (!self) return nil;
    BOOL small = size == ErhaiPillSmall;
    _font = small ? pillFont() : textFont(11.5, style == ErhaiPillStyleAccentSolid ? NSFontWeightSemibold
                                                                                   : NSFontWeightMedium);
    _padding = small ? 6.0 : 7.0;
    _radius = small ? kPillRadius : kButtonRadius;
    _style = style;
    _text = @"";
    return self;
}

- (void)setText:(NSString *)text {
    if ([_text isEqualToString:text]) return;
    _text = [text copy];
    [self setNeedsDisplay:YES];
}

- (void)setStyle:(ErhaiPillStyle)style {
    if (_style == style) return;
    _style = style;
    [self setNeedsDisplay:YES];
}

- (void)setSymbolName:(NSString *)symbolName {
    if (_symbolName == symbolName || [_symbolName isEqualToString:symbolName]) return;
    _symbolName = [symbolName copy];
    _symbol = symbolName ? symbolImage(symbolName, _font.pointSize - 0.5, NSFontWeightSemibold) : nil;
    [self setNeedsDisplay:YES];
}

- (CGFloat)symbolWidth {
    return _symbol ? _symbol.size.width + 3.5 : 0.0;
}

- (CGFloat)fittedWidth {
    return ceil([_text sizeWithAttributes:@{ NSFontAttributeName: _font }].width + [self symbolWidth] + 2.0 * _padding + 2.0);
}

- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    if (_tracking) [self removeTrackingArea:_tracking];
    if (!self.onAction) return;
    NSTrackingAreaOptions opts = NSTrackingMouseEnteredAndExited | NSTrackingActiveAlways | NSTrackingInVisibleRect;
    _tracking = [[NSTrackingArea alloc] initWithRect:NSZeroRect options:opts owner:self userInfo:nil];
    [self addTrackingArea:_tracking];
}

- (void)setOnAction:(void (^)(void))onAction {
    _onAction = [onAction copy];
    [self updateTrackingAreas];
}

- (void)mouseEntered:(NSEvent *)e { (void)e; _hovered = YES; [self setNeedsDisplay:YES]; }
- (void)mouseExited:(NSEvent *)e { (void)e; _hovered = NO; _pressed = NO; [self setNeedsDisplay:YES]; }

- (void)mouseDown:(NSEvent *)e {
    if (!_onAction) {
        [super mouseDown:e];
        return;
    }
    _pressed = YES;
    [self setNeedsDisplay:YES];
}

- (void)mouseUp:(NSEvent *)e {
    if (!_onAction) {
        [super mouseUp:e];
        return;
    }
    BOOL wasPressed = _pressed;
    _pressed = NO;
    _hovered = NSPointInRect([self convertPoint:e.locationInWindow fromView:nil], self.bounds);
    [self setNeedsDisplay:YES];
    if (wasPressed && _hovered) _onAction();
}

- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSBezierPath *p = [NSBezierPath bezierPathWithRoundedRect:NSInsetRect(self.bounds, 0.5, 0.5) xRadius:_radius
                                                      yRadius:_radius];
    BOOL hi = _onAction && (_hovered || _pressed);
    NSColor *fill = nil, *stroke = nil, *fg = [NSColor labelColor];
    switch (_style) {
        case ErhaiPillStyleCard:
            fill = cardFill(hi);
            stroke = hairlineColor();
            break;
        case ErhaiPillStyleAccentSolid:
            fill = [[NSColor controlAccentColor] colorWithAlphaComponent:(_pressed ? 0.82 : (hi ? 0.92 : 1.0))];
            fg = [NSColor whiteColor];
            break;
        case ErhaiPillStyleAccentSubtle:
            fill = [[NSColor controlAccentColor] colorWithAlphaComponent:(_pressed ? 0.26 : (hi ? 0.20 : 0.13))];
            stroke = [[NSColor controlAccentColor] colorWithAlphaComponent:0.25];
            fg = [NSColor controlAccentColor];
            break;
        case ErhaiPillStyleFastCharge:
            fill = [fastChargeColor() colorWithAlphaComponent:0.16];
            stroke = [fastChargeColor() colorWithAlphaComponent:0.34];
            fg = fastChargeColor();
            break;
        case ErhaiPillStylePlain:
            fill = [[NSColor labelColor] colorWithAlphaComponent:(_pressed ? 0.14 : (hi ? 0.11 : 0.08))];
            if (_accentText) fg = [NSColor controlAccentColor];
            break;
        case ErhaiPillStyleNeutral:
            fill = [[NSColor labelColor] colorWithAlphaComponent:(_pressed ? 0.14 : (hi ? 0.10 : 0.065))];
            stroke = [[NSColor separatorColor] colorWithAlphaComponent:0.35];
            break;
    }
    [fill setFill];
    [p fill];
    if (stroke) {
        p.lineWidth = 0.5;
        [stroke setStroke];
        [p stroke];
    }

    static NSParagraphStyle *truncating;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSMutableParagraphStyle *ps = [[NSMutableParagraphStyle alloc] init];
        ps.lineBreakMode = NSLineBreakByTruncatingTail;
        truncating = ps;
    });
    NSDictionary *attrs = @{ NSFontAttributeName: _font, NSForegroundColorAttributeName: fg,
                             NSParagraphStyleAttributeName: truncating };
    NSSize textSz = [_text sizeWithAttributes:attrs];
    CGFloat symW = [self symbolWidth];
    CGFloat availW = MAX(4.0, self.bounds.size.width - 2.0 * _padding);
    CGFloat textW = MIN(ceil(textSz.width), MAX(2.0, availW - symW));
    CGFloat x = _padding + (availW - symW - textW) * 0.5;
    if (_symbol) {
        NSSize isz = _symbol.size;
        drawTinted(_symbol, NSMakeRect(x, (self.bounds.size.height - isz.height) * 0.5, isz.width, isz.height), fg);
        x += symW;
    }
    [_text drawInRect:NSMakeRect(x, (self.bounds.size.height - textSz.height) * 0.5, textW, ceil(textSz.height))
       withAttributes:attrs];
}

@end

#pragma mark - Sparkline

@interface ErhaiSparklineView : NSView
@property (nonatomic, strong) NSColor *primaryColor;
@property (nonatomic, strong, nullable) NSColor *secondaryColor;
- (void)setPrimary:(const double *)primary secondary:(nullable const double *)secondary count:(unsigned)count
          maxScale:(double)maxScale;
@end

@implementation ErhaiSparklineView {
    double _primary[kErhaiSparklineCap];
    double _secondary[kErhaiSparklineCap];
    unsigned _count;
    BOOL _hasSecondary;
    double _maxScale;
}

- (void)setPrimary:(const double *)primary secondary:(const double *)secondary count:(unsigned)count
          maxScale:(double)maxScale {
    _count = MIN(count, (unsigned)kErhaiSparklineCap);
    _hasSecondary = secondary != NULL;
    memcpy(_primary, primary, (size_t)_count * sizeof(double));
    if (secondary) memcpy(_secondary, secondary, (size_t)_count * sizeof(double));
    _maxScale = maxScale;
    [self setNeedsDisplay:YES];
}

static void buildNormalizedPoints(const double *src, unsigned count, double maxScale, NSRect plotRect,
                                  CGPoint outPts[kErhaiSparklineCap]) {
    double lead = count > 0 ? src[0] : 0.0;
    unsigned padCount = kErhaiSparklineCap - count;
    for (unsigned i = 0; i < kErhaiSparklineCap; ++i) {
        double v = i < padCount ? lead : src[i - padCount];
        double norm = maxScale > 0.0 && isfinite(v) ? MAX(0.0, MIN(1.0, v / maxScale)) : 0.0;
        CGFloat x = plotRect.origin.x + ((CGFloat)i / (CGFloat)(kErhaiSparklineCap - 1)) * plotRect.size.width;
        outPts[i] = CGPointMake(x, plotRect.origin.y + (CGFloat)norm * plotRect.size.height);
    }
}

static void appendSmoothCurve(CGContextRef ctx, const CGPoint pts[kErhaiSparklineCap]) {
    CGContextMoveToPoint(ctx, pts[0].x, pts[0].y);
    for (unsigned i = 1; i + 1 < kErhaiSparklineCap; ++i) {
        CGContextAddQuadCurveToPoint(ctx, pts[i].x, pts[i].y, (pts[i].x + pts[i + 1].x) * 0.5,
                                     (pts[i].y + pts[i + 1].y) * 0.5);
    }
    CGPoint prev = pts[kErhaiSparklineCap - 2];
    CGPoint last = pts[kErhaiSparklineCap - 1];
    CGContextAddQuadCurveToPoint(ctx, prev.x, prev.y, last.x, last.y);
}

- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSRect b = self.bounds;
    NSBezierPath *track = [NSBezierPath bezierPathWithRoundedRect:b xRadius:kTrackRadius yRadius:kTrackRadius];
    [[[NSColor labelColor] colorWithAlphaComponent:0.038] setFill];
    [track fill];

    CGContextRef ctx = NSGraphicsContext.currentContext.CGContext;
    CGContextSaveGState(ctx);
    [track addClip];

    [[[NSColor separatorColor] colorWithAlphaComponent:0.20] setStroke];
    NSBezierPath *midLine = [NSBezierPath bezierPath];
    CGFloat midY = floor(b.size.height * 0.5) + 0.5;
    [midLine moveToPoint:NSMakePoint(2.0, midY)];
    [midLine lineToPoint:NSMakePoint(b.size.width - 2.0, midY)];
    midLine.lineWidth = 0.5;
    [midLine stroke];

    NSRect plot = NSMakeRect(2.5, 2.5, b.size.width - 5.5, b.size.height - 5.5);
    if (_hasSecondary) {
        CGPoint secPts[kErhaiSparklineCap];
        buildNormalizedPoints(_secondary, _count, _maxScale, plot, secPts);
        CGContextSaveGState(ctx);
        CGContextBeginPath(ctx);
        appendSmoothCurve(ctx, secPts);
        CGContextSetStrokeColorWithColor(ctx, [_secondaryColor colorWithAlphaComponent:0.78].CGColor);
        CGContextSetLineWidth(ctx, 1.25);
        CGContextSetLineCap(ctx, kCGLineCapRound);
        CGContextSetLineJoin(ctx, kCGLineJoinRound);
        CGContextStrokePath(ctx);
        CGContextRestoreGState(ctx);
    }

    CGPoint pts[kErhaiSparklineCap];
    buildNormalizedPoints(_primary, _count, _maxScale, plot, pts);

    // The area under the primary curve, fading downwards.
    CGContextSaveGState(ctx);
    CGContextBeginPath(ctx);
    appendSmoothCurve(ctx, pts);
    CGContextAddLineToPoint(ctx, pts[kErhaiSparklineCap - 1].x, 0.0);
    CGContextAddLineToPoint(ctx, pts[0].x, 0.0);
    CGContextClosePath(ctx);
    CGContextClip(ctx);
    NSGradient *fade = [[NSGradient alloc] initWithStartingColor:[_primaryColor colorWithAlphaComponent:0.25]
                                                     endingColor:[_primaryColor colorWithAlphaComponent:0.02]];
    [fade drawFromPoint:NSMakePoint(0, b.size.height) toPoint:NSZeroPoint options:0];
    CGContextRestoreGState(ctx);

    CGContextBeginPath(ctx);
    appendSmoothCurve(ctx, pts);
    CGContextSetStrokeColorWithColor(ctx, _primaryColor.CGColor);
    CGContextSetLineWidth(ctx, 1.5);
    CGContextSetLineCap(ctx, kCGLineCapRound);
    CGContextSetLineJoin(ctx, kCGLineJoinRound);
    CGContextStrokePath(ctx);
    CGPoint last = pts[kErhaiSparklineCap - 1];
    CGContextSetFillColorWithColor(ctx, _primaryColor.CGColor);
    CGContextFillEllipseInRect(ctx, CGRectMake(last.x - 2.0, last.y - 2.0, 4.0, 4.0));

    CGContextRestoreGState(ctx);
}

@end

#pragma mark - Capsule bar

// A filled share and, lighter after it, a second one.
@interface ErhaiCapsuleBarView : NSView
@property (nonatomic, strong) NSColor *barColor;
- (void)setPrimary:(double)primary secondary:(double)secondary;
@end

@implementation ErhaiCapsuleBarView {
    double _primary;
    double _secondary;
}

- (void)setBarColor:(NSColor *)barColor {
    if ([_barColor isEqual:barColor]) return;
    _barColor = barColor;
    [self setNeedsDisplay:YES];
}

- (void)setPrimary:(double)primary secondary:(double)secondary {
    primary = isfinite(primary) ? MAX(0.0, MIN(1.0, primary)) : 0.0;
    secondary = isfinite(secondary) ? MAX(0.0, MIN(1.0 - primary, secondary)) : 0.0;
    if (primary == _primary && secondary == _secondary) return;
    _primary = primary;
    _secondary = secondary;
    [self setNeedsDisplay:YES];
}

- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSRect b = self.bounds;
    CGFloat r = b.size.height * 0.5;
    NSBezierPath *capsule = [NSBezierPath bezierPathWithRoundedRect:b xRadius:r yRadius:r];
    [trackColor() setFill];
    [capsule fill];
    if (_primary <= 0.0 && _secondary <= 0.0) return;

    [NSGraphicsContext saveGraphicsState];
    [capsule addClip];
    CGFloat totalW = MAX((CGFloat)(_primary + _secondary) * b.size.width, b.size.height);
    if (_secondary > 0.002) {
        [[_barColor colorWithAlphaComponent:0.45] setFill];
        NSRectFillUsingOperation(NSMakeRect(0, 0, totalW, b.size.height), NSCompositingOperationSourceOver);
    }
    if (_primary > 0.0) {
        [_barColor setFill];
        CGFloat w = _secondary > 0.002 ? (CGFloat)_primary * b.size.width : totalW;
        NSRectFillUsingOperation(NSMakeRect(0, 0, w, b.size.height), NSCompositingOperationSourceOver);
    }
    [NSGraphicsContext restoreGraphicsState];
}

@end

#pragma mark - Detail list

// Key and value rows below a hairline. A key takes the width its text needs and the value, right-aligned, the rest;
// a value that does not fit is truncated.
@interface ErhaiDetailList : ErhaiFlippedView
- (instancetype)initWithFontSize:(CGFloat)fontSize;
- (NSTextField *)addRow:(NSString *)key;
- (void)setKey:(NSString *)key ofRow:(NSTextField *)row;
// A nil value hides the row; returns whether the row's visibility changed.
- (BOOL)setValue:(nullable NSString *)value ofRow:(NSTextField *)row;
// Places the visible rows and returns the height, 0 when none is visible.
- (CGFloat)layoutWithWidth:(CGFloat)width;
@end

@implementation ErhaiDetailList {
    CGFloat _fontSize;
    CGFloat _width;
    ErhaiHairlineView *_line;
    NSMutableArray<NSTextField *> *_keys;
    NSMutableArray<NSTextField *> *_values;
}

- (instancetype)initWithFontSize:(CGFloat)fontSize {
    self = [super initWithFrame:NSZeroRect];
    if (!self) return nil;
    _fontSize = fontSize;
    _line = [[ErhaiHairlineView alloc] initWithFrame:NSZeroRect];
    [self addSubview:_line];
    _keys = [NSMutableArray array];
    _values = [NSMutableArray array];
    return self;
}

- (NSTextField *)addRow:(NSString *)key {
    NSTextField *k = makeLabel(textFont(_fontSize, NSFontWeightRegular), [NSColor tertiaryLabelColor],
                               NSTextAlignmentLeft);
    k.stringValue = key;
    NSTextField *v = makeLabel(digitFont(_fontSize, NSFontWeightMedium), [NSColor secondaryLabelColor],
                               NSTextAlignmentRight);
    k.hidden = v.hidden = YES;
    [self addSubview:k];
    [self addSubview:v];
    [_keys addObject:k];
    [_values addObject:v];
    return v;
}

- (void)setKey:(NSString *)key ofRow:(NSTextField *)row {
    if (setText(_keys[[_values indexOfObjectIdenticalTo:row]], key) && _width > 0) [self layoutWithWidth:_width];
}

- (BOOL)setValue:(NSString *)value ofRow:(NSTextField *)row {
    BOOL hidden = value == nil;
    if (value) setText(row, value);
    if (row.hidden == hidden) return NO;
    row.hidden = _keys[[_values indexOfObjectIdenticalTo:row]].hidden = hidden;
    return YES;
}

- (CGFloat)layoutWithWidth:(CGFloat)width {
    _width = width;
    CGFloat y = 6.0;
    for (NSUInteger i = 0; i < _values.count; ++i) {
        if (_values[i].hidden) continue;
        CGFloat keyW = labelWidth(_keys[i], _keys[i].stringValue);
        _keys[i].frame = NSMakeRect(kInset, y, keyW, 14.0);
        _values[i].frame = NSMakeRect(kInset + keyW + 2.0, y, width - 2.0 * kInset - keyW - 2.0, 14.0);
        y += kRowPitch;
    }
    _line.frame = NSMakeRect(kInset, 0, width - 2.0 * kInset, 1.0);
    return y == 6.0 ? 0.0 : y;
}

@end

#pragma mark - Quick control button

// A Control Center–style round button with a caption below: filled with the accent color while on.
@interface ErhaiControlButton : NSView
@property (nonatomic, strong) ErhaiControl *control;
- (void)refresh;
@end

@implementation ErhaiControlButton {
    ErhaiDotView *_circle;
    NSImageView *_icon;
    NSTextField *_caption;
    BOOL _pressed;
}

- (BOOL)isFlipped { return YES; }

- (instancetype)initWithControl:(ErhaiControl *)control {
    self = [super initWithFrame:NSZeroRect];
    if (!self) return nil;
    _control = control;
    _circle = [[ErhaiDotView alloc] initWithFrame:NSZeroRect];
    [self addSubview:_circle];
    _icon = [[NSImageView alloc] initWithFrame:NSZeroRect];
    _icon.imageScaling = NSImageScaleProportionallyDown;
    [self addSubview:_icon];
    _caption = makeLabel(captionFont(), [NSColor secondaryLabelColor], NSTextAlignmentCenter);
    _caption.stringValue = control.label;
    [self addSubview:_caption];
    self.toolTip = control.label;
    return self;
}

- (void)setFrame:(NSRect)frame {
    [super setFrame:frame];
    CGFloat cx = floor((frame.size.width - kControlDiameter) / 2.0);
    _circle.frame = NSMakeRect(cx, 0, kControlDiameter, kControlDiameter);
    _icon.frame = NSMakeRect(cx + 10.0, 10.0, kControlDiameter - 20.0, kControlDiameter - 20.0);
    _caption.frame = NSMakeRect(0, kControlDiameter + 4.0, frame.size.width, 14.0);
}

- (void)mouseDown:(NSEvent *)event {
    (void)event;
    _pressed = YES;
    [self refresh];
}

- (void)mouseUp:(NSEvent *)event {
    _pressed = NO;
    if (NSPointInRect([self convertPoint:event.locationInWindow fromView:nil], self.bounds)) [_control toggle];
    [self refresh];
}

// Off and not yet allowed look the same: a click asks for the permission.
- (void)refresh {
    BOOL on = _control.state == ErhaiControlOn;
    setSymbol(_icon, _control.symbol, 15.0);
    _icon.contentTintColor = on ? [NSColor whiteColor] : [NSColor labelColor];
    NSColor *fill = on ? [NSColor controlAccentColor] : [[NSColor labelColor] colorWithAlphaComponent:0.1];
    _circle.dotColor = _pressed ? [fill colorWithAlphaComponent:fill.alphaComponent * 0.7] : fill;
}

@end

#pragma mark - Panel model

@implementation ErhaiPanelModel

+ (instancetype)modelWithProfile:(ErhaiProfile *)profile
                         metrics:(ErhaiMetricsCollector *)metrics
                        controls:(NSArray<ErhaiControl *> *)controls {
    ErhaiPanelModel *m = [[ErhaiPanelModel alloc] init];
    ErhaiPowerSample power = [metrics readPowerFull:NO];
    m.deviceName = metrics.machineName;
    m.deviceSymbol = profile.deviceSymbol ?: (power.valid && power.batteryInstalled ? @"laptopcomputer"
                                                                                      : @"desktopcomputer");
    NSOperatingSystemVersion v = NSProcessInfo.processInfo.operatingSystemVersion;
    m.macOSLabel = v.patchVersion
        ? [NSString stringWithFormat:@"macOS %ld.%ld.%ld", (long)v.majorVersion, (long)v.minorVersion, (long)v.patchVersion]
        : [NSString stringWithFormat:@"macOS %ld.%ld", (long)v.majorVersion, (long)v.minorVersion];
    m.platformVersion = profile.platformVersion;
    m.platformCommit = profile.platformCommit;
    m.author = profile.platformAuthor ?: [NSBundle.mainBundle objectForInfoDictionaryKey:@"ErhaiStatusAuthor"];
    m.clusterNames = metrics.clusterNames;
    m.gpuName = metrics.gpuName;
    m.kernelRelease = metrics.kernelRelease;
    m.hasBootSwitch = profile.bootSwitch != nil;
    m.showsLaunchAtLogin = !profile.managesApp;
    m.controls = controls;
    return m;
}

@end

#pragma mark - Popover controller

typedef struct {
    ErhaiFlag flag;
    __unsafe_unretained NSString *label;
} ErhaiFlagBox;

static const ErhaiFlagBox kBarBoxes[] = {
    { ErhaiFlagBarCpu, @"cust.bar.cpu" },
    { PianoBarClock, @"cust.bar.clock" },
    { PianoBarGPU, @"cust.bar.gpu" },
    { PianoBarSkin, @"cust.bar.skin" },
    { ErhaiFlagBarMemory, @"cust.bar.memory" },
    { ErhaiFlagBarNetwork, @"cust.bar.network" },
    { ErhaiFlagBarPower, @"cust.bar.power" },
    { ErhaiFlagBarPowerOnBattery, @"cust.bar.powerBattery" },
};

static const ErhaiFlagBox kPanelBoxes[] = {
    { ErhaiFlagPanelCompute, @"cust.panel.compute" },
    { ErhaiFlagPanelNetwork, @"cust.panel.network" },
    { ErhaiFlagPanelPower, @"cust.panel.power" },
    { ErhaiFlagPanelBootSwitch, @"cust.panel.switch" },
    { ErhaiFlagExpandByDefault, @"cust.panel.expandDefault" },
};

@implementation ErhaiStatusPopoverController {
    ErhaiPanelModel *_model;
    ErhaiPrefStore *_store;

    NSArray<ErhaiBootTarget *> *_bootTargets;
    NSString *_pendingText;
    NSTextField *_bootInfo;
    ErhaiBentoCardView *_historyCard;
    ErhaiBentoCardView *_actionsCard;
    BOOL _lowPower;
    NSMutableDictionary<NSString *, ErhaiPillView *> *_bootButtons;
    ErhaiUpdateState _updateState;
    NSString *_latestVersion;
    BOOL _batteryInstalled;
    ErhaiAvailable _available;
    NSString *_thermalState;
    NSString *_batteryTemp;

    NSVisualEffectView *_effectView;
    ErhaiFlippedView *_container;
    NSScrollView *_scroll;
    ErhaiFlippedView *_document;
    CGFloat _availableHeight;

    ErhaiFlippedView *_headerRow;
    NSTextField *_titleLabel;
    ErhaiPillView *_versionPill;
    NSTextField *_macOSField;
    ErhaiPillView *_authorPill;
    ErhaiCircleIconButton *_moreBtn;

    ErhaiFlippedView *_dashboardGroup;
    ErhaiBentoCardView *_emptyHintCard;
    NSTextField *_emptyHintLabel;

    ErhaiFlippedView *_computeRow;
    ErhaiBentoCardView *_cpuCard;
    NSTextField *_cpuPctLabel;
    ErhaiSparklineView *_cpuSparkView;
    NSTextField *_cpuFreqLabel;
    ErhaiDetailList *_cpuDetail;
    NSTextField *_cpuLoadRow;
    NSTextField *_cpuSplitRow;
    NSTextField *_cpuClusterRow[kErhaiMaxClusters];

    ErhaiBentoCardView *_memCard;
    NSImageView *_memSymbolView;
    NSTextField *_memPctLabel;
    ErhaiCapsuleBarView *_memBarView;
    NSTextField *_memUsedLabel;
    ErhaiDotView *_memPressureDot;
    NSTextField *_memPressureLabel;
    ErhaiDetailList *_memDetail;
    NSTextField *_memAppRow;
    NSTextField *_memWiredRow;
    NSTextField *_memCompRow;
    NSTextField *_memSwapRow;

    ErhaiBentoCardView *_netCard;
    NSImageView *_netSymbolView;
    NSTextField *_netTitleLabel;
    NSTextField *_netSessionLabel;
    NSTextField *_netDownArrow;
    NSTextField *_netDownValueLabel;
    NSTextField *_netUpArrow;
    NSTextField *_netUpValueLabel;
    ErhaiSparklineView *_netSparkView;
    ErhaiDetailList *_netDetail;
    NSTextField *_netIfaceRow;
    NSTextField *_netPacketsRow;

    ErhaiBentoCardView *_powerCard;
    NSImageView *_powerSymbolView;
    NSTextField *_powerStateLabel;
    ErhaiPillView *_powerBadgePill;
    ErhaiCapsuleBarView *_powerBarView;
    NSTextField *_powerTimeLabel;
    ErhaiDotView *_thermalDot;
    NSTextField *_thermalLabel;
    ErhaiDetailList *_powerDetail;
    NSTextField *_powerInputRow;
    NSTextField *_powerWattsRow;
    NSTextField *_powerBatteryRow;
    NSTextField *_powerThermalRow;

    ErhaiBentoCardView *_hwCard;
    ErhaiDetailList *_hwDetail;
    NSTextField *_hwGpuRow;
    NSTextField *_hwDisplayRow;
    NSTextField *_hwStorageRow;
    NSTextField *_hwUptimeRow;
    NSTextField *_hwSystemRow;

    ErhaiPillView *_expandToggleBtn;

    ErhaiBentoCardView *_controlsCard;
    NSArray<ErhaiControlButton *> *_controlButtons;

    ErhaiBentoCardView *_switchCard;
    ErhaiFlippedView *_pendingBanner;
    NSTextField *_pendingLabel;
    ErhaiPillView *_pendingCancelPill;

    ErhaiFlippedView *_customizeGroup;
    ErhaiBentoCardView *_barPrefCard;
    ErhaiBentoCardView *_panelPrefCard;
    ErhaiBentoCardView *_controlsPrefCard;
    ErhaiBentoCardView *_refreshCard;
    NSMutableArray<NSButton *> *_flagBoxes;
    NSSegmentedControl *_segNetStyle;
    NSMutableArray<NSButton *> *_chkControlPanel;
    NSMutableArray<NSButton *> *_chkControlBar;
    NSSegmentedControl *_segRefresh;
    NSButton *_chkLaunchAtLogin;
    ErhaiPillView *_resetBtn;
    ErhaiPillView *_doneBtn;
}

- (instancetype)initWithModel:(ErhaiPanelModel *)model store:(ErhaiPrefStore *)store {
    self = [super initWithNibName:nil bundle:nil];
    if (!self) return nil;
    _model = model;
    _store = store;
    _expanded = store.prefs.flags[ErhaiFlagExpandByDefault];
    _batteryInstalled = YES;
    _bootButtons = [NSMutableDictionary dictionary];
    return self;
}

- (void)loadView {
    NSRect initRect = NSMakeRect(0, 0, kPopoverWidth, 430.0);
    _effectView = [[NSVisualEffectView alloc] initWithFrame:initRect];
    _effectView.material = NSVisualEffectMaterialPopover;
    _effectView.blendingMode = NSVisualEffectBlendingModeBehindWindow;
    _effectView.state = NSVisualEffectStateActive;

    _container = [[ErhaiFlippedView alloc] initWithFrame:initRect];
    _container.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    [_effectView addSubview:_container];

    _document = [[ErhaiFlippedView alloc] initWithFrame:NSZeroRect];
    _scroll = [[NSScrollView alloc] initWithFrame:NSZeroRect];
    _scroll.drawsBackground = NO;
    _scroll.hasVerticalScroller = YES;
    _scroll.scrollerStyle = NSScrollerStyleOverlay;
    _scroll.autohidesScrollers = YES;
    _scroll.automaticallyAdjustsContentInsets = NO;
    _scroll.documentView = _document;
    [_container addSubview:_scroll];

    [self buildHeader];
    [self buildDashboard];
    [self buildCustomize];
    [self syncCustomize];
    [self syncBootButtons];
    [self refreshVersionPill];
    [self updateControls];

    self.view = _effectView;
    [self relayout];
}

#pragma mark - Building

// A card's symbol and title; returns the symbol view.
static NSImageView *addCardHeader(NSView *card, NSString *symbol, NSString *title, CGFloat titleWidth,
                                  NSTextField *__strong *titleLabel) {
    NSImageView *sym = makeSymbolView(symbol, 12.0, [NSColor controlAccentColor]);
    sym.frame = NSMakeRect(kInset, 11.0, 15.0, 15.0);
    [card addSubview:sym];
    NSTextField *label = makeLabel(titleFont(), [NSColor secondaryLabelColor], NSTextAlignmentLeft);
    label.stringValue = title;
    label.frame = NSMakeRect(kTitleX, 10.0, titleWidth, 16.0);
    [card addSubview:label];
    if (titleLabel) *titleLabel = label;
    return sym;
}

static NSTextField *addLabel(NSView *parent, NSFont *font, NSColor *color, NSTextAlignment align, NSRect frame) {
    NSTextField *label = makeLabel(font, color, align);
    label.frame = frame;
    [parent addSubview:label];
    return label;
}

- (void)buildHeader {
    _headerRow = [[ErhaiFlippedView alloc] initWithFrame:NSMakeRect(kPadX, kHeaderTop, kInnerWidth, 38.0)];
    [_container addSubview:_headerRow];
    [_headerRow addSubview:[[ErhaiSquircleIconView alloc] initWithFrame:NSMakeRect(0, 2.0, 34.0, 34.0)
                                                             symbolName:_model.deviceSymbol]];

    _titleLabel = addLabel(_headerRow, textFont(13.5, NSFontWeightSemibold), [NSColor labelColor], NSTextAlignmentLeft,
                           NSZeroRect);
    _titleLabel.stringValue = _model.deviceName;

    __weak typeof(self) weakSelf = self;
    _versionPill = [[ErhaiPillView alloc] initWithSize:ErhaiPillSmall style:ErhaiPillStylePlain];
    _versionPill.onAction = ^{ [weakSelf.delegate popoverRequestShowChangelog]; };
    _versionPill.hidden = _model.platformVersion == nil;
    [_headerRow addSubview:_versionPill];

    _macOSField = addLabel(_headerRow, bodyFont(), [NSColor secondaryLabelColor], NSTextAlignmentLeft, NSZeroRect);
    _macOSField.stringValue = _model.author ? [_model.macOSLabel stringByAppendingString:@" ·"] : _model.macOSLabel;

    _authorPill = [[ErhaiPillView alloc] initWithSize:ErhaiPillSmall style:ErhaiPillStylePlain];
    _authorPill.text = [@"@" stringByAppendingString:_model.author ?: @""];
    _authorPill.accentText = YES;
    _authorPill.hidden = _model.author == nil;
    _authorPill.onAction = ^{ [weakSelf.delegate popoverRequestOpenProjectURL]; };
    [_headerRow addSubview:_authorPill];

    _moreBtn = [[ErhaiCircleIconButton alloc] initWithFrame:NSMakeRect(kInnerWidth - 26.0, 6.0, 26.0, 26.0)
                                                 symbolName:@"ellipsis.circle"
                                                  pointSize:13.5];
    _moreBtn.toolTip = L(@"header.more.tip");
    _moreBtn.onAction = ^(NSView *sender) { [weakSelf.delegate popoverRequestShowMoreMenuFromView:sender]; };
    [_headerRow addSubview:_moreBtn];
}

- (void)layoutHeader {
    CGFloat right = NSMinX(_moreBtn.frame) - kGap;
    CGFloat reserve = _versionPill.hidden ? 0 : _versionPill.fittedWidth + 6.0;
    CGFloat nameWidth = MIN(labelWidth(_titleLabel, _titleLabel.stringValue), MAX(0, right - 44.0 - reserve));
    _titleLabel.frame = NSMakeRect(44.0, 1.0, nameWidth, 18.0);
    CGFloat pillX = NSMaxX(_titleLabel.frame) + 6.0;
    _versionPill.frame = NSMakeRect(pillX, 2.0, MAX(0, MIN(_versionPill.fittedWidth, right - pillX)), 16.0);
    _macOSField.frame = NSMakeRect(44.0, 20.0, labelWidth(_macOSField, _macOSField.stringValue), 16.0);
    CGFloat authorX = NSMaxX(_macOSField.frame) + 4.0;
    _authorPill.frame = NSMakeRect(authorX, 20.0, MAX(0, MIN(_authorPill.fittedWidth, right - authorX)), 16.0);
}

- (void)buildDashboard {
    _dashboardGroup = [[ErhaiFlippedView alloc] initWithFrame:NSZeroRect];
    [_document addSubview:_dashboardGroup];
    __weak typeof(self) weakSelf = self;

    _emptyHintCard = [[ErhaiBentoCardView alloc] initWithFrame:NSZeroRect];
    _emptyHintLabel = addLabel(_emptyHintCard, bodyFont(), [NSColor secondaryLabelColor], NSTextAlignmentCenter,
                               NSZeroRect);
    _emptyHintLabel.stringValue = L(@"panel.empty.hint");
    _emptyHintCard.onClick = ^{ weakSelf.customizeMode = YES; };
    [_dashboardGroup addSubview:_emptyHintCard];

    [self buildComputeRow];
    [self buildNetCard];
    [self buildPowerCard];
    [self buildHardwareCard];
    _historyCard = [[ErhaiBentoCardView alloc] initWithFrame:NSZeroRect];
    if (_historyView) [_historyCard addSubview:_historyView];
    [_dashboardGroup addSubview:_historyCard];

    _expandToggleBtn = [[ErhaiPillView alloc] initWithSize:ErhaiPillButton style:ErhaiPillStyleCard];
    _expandToggleBtn.onAction = ^{
        ErhaiStatusPopoverController *s = weakSelf;
        s.expanded = !s.expanded;
    };
    [_dashboardGroup addSubview:_expandToggleBtn];

    _controlsCard = [[ErhaiBentoCardView alloc] initWithFrame:NSZeroRect];
    NSMutableArray *buttons = [NSMutableArray array];
    for (ErhaiControl *control in _model.controls) {
        ErhaiControlButton *button = [[ErhaiControlButton alloc] initWithControl:control];
        [_controlsCard addSubview:button];
        [buttons addObject:button];
    }
    _controlButtons = buttons;
    [_dashboardGroup addSubview:_controlsCard];

    _actionsCard = [[ErhaiBentoCardView alloc] initWithFrame:NSZeroRect];
    if (_actionsView) [_actionsCard addSubview:_actionsView];
    [_dashboardGroup addSubview:_actionsCard];

    _switchCard = [[ErhaiBentoCardView alloc] initWithFrame:NSZeroRect];
    _pendingBanner = [[ErhaiFlippedView alloc] initWithFrame:NSZeroRect];
    _pendingLabel = addLabel(_pendingBanner, titleFont(), [NSColor controlAccentColor], NSTextAlignmentLeft, NSZeroRect);
    _pendingCancelPill = [[ErhaiPillView alloc] initWithSize:ErhaiPillSmall style:ErhaiPillStyleAccentSubtle];
    _pendingCancelPill.text = L(@"panel.switch.cancel");
    _pendingCancelPill.onAction = ^{ [weakSelf.delegate popoverRequestCancelPendingBoot]; };
    [_pendingBanner addSubview:_pendingCancelPill];
    [_switchCard addSubview:_pendingBanner];
    _bootInfo = addLabel(_switchCard, captionFont(), [NSColor secondaryLabelColor], NSTextAlignmentLeft, NSZeroRect);
    _bootInfo.lineBreakMode = NSLineBreakByWordWrapping;
    _bootInfo.maximumNumberOfLines = 0;
    [(NSTextFieldCell *)_bootInfo.cell setWraps:YES];
    [_dashboardGroup addSubview:_switchCard];
}

- (void)buildComputeRow {
    _computeRow = [[ErhaiFlippedView alloc] initWithFrame:NSZeroRect];
    [_dashboardGroup addSubview:_computeRow];
    CGFloat contentW = kTileWidth - 2 * kInset;

    _cpuCard = [[ErhaiBentoCardView alloc] initWithFrame:NSZeroRect];
    [_computeRow addSubview:_cpuCard];
    addCardHeader(_cpuCard, @"cpu", L(@"panel.cpu.title"), 66.0, NULL);
    _cpuPctLabel = addLabel(_cpuCard, digitFont(16.5, NSFontWeightBold), [NSColor labelColor], NSTextAlignmentRight,
                            NSMakeRect(kTileWidth - kInset - 57.0, 7.0, 57.0, 21.0));
    _cpuSparkView = [[ErhaiSparklineView alloc] initWithFrame:NSMakeRect(kInset, 33.0, contentW, 26.0)];
    _cpuSparkView.primaryColor = [NSColor controlAccentColor];
    [_cpuCard addSubview:_cpuSparkView];
    _cpuFreqLabel = addLabel(_cpuCard, footerFont(), [NSColor secondaryLabelColor], NSTextAlignmentLeft,
                             NSMakeRect(kInset, 64.0, contentW, 15.0));
    _cpuDetail = [[ErhaiDetailList alloc] initWithFontSize:10.0];
    _cpuLoadRow = [_cpuDetail addRow:L(@"panel.cpu.kv.load")];
    _cpuSplitRow = [_cpuDetail addRow:L(@"panel.cpu.kv.split")];
    for (unsigned i = 0; i < kErhaiMaxClusters; ++i) _cpuClusterRow[i] = [_cpuDetail addRow:[self clusterName:i]];
    [_cpuCard addSubview:_cpuDetail];

    _memCard = [[ErhaiBentoCardView alloc] initWithFrame:NSZeroRect];
    [_computeRow addSubview:_memCard];
    _memSymbolView = addCardHeader(_memCard, @"square.stack.3d.up", L(@"panel.mem.title"), 66.0, NULL);
    _memPctLabel = addLabel(_memCard, digitFont(16.5, NSFontWeightBold), [NSColor labelColor], NSTextAlignmentRight,
                            NSMakeRect(kTileWidth - kInset - 57.0, 7.0, 57.0, 21.0));
    _memBarView = [[ErhaiCapsuleBarView alloc] initWithFrame:NSMakeRect(kInset, 42.5, contentW, 7.0)];
    [_memCard addSubview:_memBarView];
    _memUsedLabel = addLabel(_memCard, footerFont(), [NSColor secondaryLabelColor], NSTextAlignmentLeft, NSZeroRect);
    _memPressureDot = [[ErhaiDotView alloc] initWithFrame:NSZeroRect];
    [_memCard addSubview:_memPressureDot];
    _memPressureLabel = addLabel(_memCard, textFont(10.5, NSFontWeightRegular), [NSColor secondaryLabelColor],
                                 NSTextAlignmentRight, NSZeroRect);
    _memDetail = [[ErhaiDetailList alloc] initWithFontSize:10.0];
    _memAppRow = [_memDetail addRow:L(@"panel.mem.kv.app")];
    _memWiredRow = [_memDetail addRow:L(@"panel.mem.kv.wired")];
    _memCompRow = [_memDetail addRow:L(@"panel.mem.kv.comp")];
    _memSwapRow = [_memDetail addRow:L(@"panel.mem.kv.swap")];
    [_memCard addSubview:_memDetail];
}

- (void)buildNetCard {
    _netCard = [[ErhaiBentoCardView alloc] initWithFrame:NSZeroRect];
    [_dashboardGroup addSubview:_netCard];
    NSTextField *title = nil;
    _netSymbolView = addCardHeader(_netCard, @"network", L(@"panel.net.title"), 110.0, &title);
    _netTitleLabel = title;
    _netSessionLabel = addLabel(_netCard, digitFont(10.0, NSFontWeightRegular), [NSColor tertiaryLabelColor],
                                NSTextAlignmentRight, NSMakeRect(146.0, 11.0, kInnerWidth - kInset - 146.0, 14.0));
    NSFont *arrowFont = textFont(13.0, NSFontWeightBold), *rateFont = digitFont(14.5, NSFontWeightBold);
    _netDownArrow = addLabel(_netCard, arrowFont, [NSColor systemCyanColor], NSTextAlignmentLeft,
                             NSMakeRect(kInset, 41.0, 15.0, 18.0));
    _netDownArrow.stringValue = @"↓";
    _netDownValueLabel = addLabel(_netCard, rateFont, [NSColor labelColor], NSTextAlignmentLeft,
                                  NSMakeRect(26.0, 40.0, 96.0, 20.0));
    _netUpArrow = addLabel(_netCard, arrowFont, [NSColor systemGreenColor], NSTextAlignmentLeft,
                           NSMakeRect(124.0, 41.0, 15.0, 18.0));
    _netUpArrow.stringValue = @"↑";
    _netUpValueLabel = addLabel(_netCard, rateFont, [NSColor labelColor], NSTextAlignmentLeft,
                                NSMakeRect(138.0, 40.0, 92.0, 20.0));
    _netSparkView = [[ErhaiSparklineView alloc] initWithFrame:NSMakeRect(kInnerWidth - kInset - 90.0, 36.0, 90.0, 28.0)];
    _netSparkView.primaryColor = [NSColor systemCyanColor];
    _netSparkView.secondaryColor = [NSColor systemGreenColor];
    [_netCard addSubview:_netSparkView];
    _netDetail = [[ErhaiDetailList alloc] initWithFontSize:10.5];
    _netIfaceRow = [_netDetail addRow:L(@"panel.net.kv.iface")];
    _netPacketsRow = [_netDetail addRow:L(@"panel.net.kv.packets")];
    [_netCard addSubview:_netDetail];
}

- (void)buildPowerCard {
    _powerCard = [[ErhaiBentoCardView alloc] initWithFrame:NSZeroRect];
    [_dashboardGroup addSubview:_powerCard];
    _powerSymbolView = makeSymbolView(@"battery.100percent", 13.0, [NSColor systemGreenColor]);
    _powerSymbolView.frame = NSMakeRect(kInset, 10.0, 18.0, 18.0);
    [_powerCard addSubview:_powerSymbolView];
    _powerStateLabel = addLabel(_powerCard, digitFont(13.0, NSFontWeightSemibold), [NSColor labelColor],
                                NSTextAlignmentLeft, NSZeroRect);
    _powerBadgePill = [[ErhaiPillView alloc] initWithSize:ErhaiPillSmall style:ErhaiPillStylePlain];
    [_powerCard addSubview:_powerBadgePill];
    _powerBarView = [[ErhaiCapsuleBarView alloc] initWithFrame:NSMakeRect(kInset, 38.0, kInnerWidth - 2 * kInset, 6.0)];
    [_powerCard addSubview:_powerBarView];
    _powerTimeLabel = addLabel(_powerCard, digitFont(11.0, NSFontWeightRegular), [NSColor secondaryLabelColor],
                               NSTextAlignmentLeft, NSZeroRect);
    _thermalDot = [[ErhaiDotView alloc] initWithFrame:NSZeroRect];
    [_powerCard addSubview:_thermalDot];
    _thermalLabel = addLabel(_powerCard, digitFont(11.0, NSFontWeightRegular), [NSColor secondaryLabelColor],
                             NSTextAlignmentRight, NSZeroRect);
    _powerDetail = [[ErhaiDetailList alloc] initWithFontSize:10.5];
    _powerInputRow = [_powerDetail addRow:L(@"panel.power.kv.input")];
    _powerWattsRow = [_powerDetail addRow:L(@"panel.power.kv.power")];
    _powerBatteryRow = [_powerDetail addRow:L(@"panel.power.kv.battery")];
    _powerThermalRow = [_powerDetail addRow:L(@"panel.power.kv.thermal")];
    [_powerCard addSubview:_powerDetail];
}

- (void)buildHardwareCard {
    _hwCard = [[ErhaiBentoCardView alloc] initWithFrame:NSZeroRect];
    [_dashboardGroup addSubview:_hwCard];
    addCardHeader(_hwCard, @"desktopcomputer", L(@"panel.hw.title"), kInnerWidth - kTitleX - kInset, NULL);
    _hwDetail = [[ErhaiDetailList alloc] initWithFontSize:10.5];
    _hwGpuRow = [_hwDetail addRow:L(@"panel.hw.kv.gpu")];
    _hwDisplayRow = [_hwDetail addRow:L(@"panel.hw.kv.display")];
    _hwStorageRow = [_hwDetail addRow:L(@"panel.hw.kv.storage")];
    _hwUptimeRow = [_hwDetail addRow:L(@"panel.hw.kv.uptime")];
    _hwSystemRow = [_hwDetail addRow:L(@"panel.hw.kv.system")];
    NSMutableArray *system = [NSMutableArray array];
    if (_model.kernelRelease) [system addObject:[@"XNU " stringByAppendingString:_model.kernelRelease]];
    if (_model.platformCommit) [system addObject:[_model.platformCommit substringToIndex:MIN(7u, _model.platformCommit.length)]];
    [_hwDetail setValue:system.count ? ErhaiJoin(system) : nil ofRow:_hwSystemRow];
    [_hwCard addSubview:_hwDetail];
}

// A checkbox per flag, two to a row, the last across the card; returns the bottom.
- (CGFloat)addFlagBoxes:(const ErhaiFlagBox *)boxes count:(NSUInteger)count to:(NSView *)card {
    CGFloat columnW = (kInnerWidth - 2 * kInset - 6.0) / 2.0;
    for (NSUInteger i = 0; i < count; ++i) {
        BOOL last = i + 1 == count;
        NSButton *box = [NSButton checkboxWithTitle:L(boxes[i].label) target:self action:@selector(onFlagBox:)];
        box.font = bodyFont();
        box.tag = (NSInteger)boxes[i].flag;
        box.frame = NSMakeRect(kInset + (i % 2) * (columnW + 6.0), 30.0 + (i / 2) * 22.0,
                               last ? kInnerWidth - 2 * kInset : columnW, 18.0);
        [card addSubview:box];
        [_flagBoxes addObject:box];
    }
    return 30.0 + ((count + 1) / 2) * 22.0;
}

- (ErhaiBentoCardView *)addPrefCard:(NSString *)section {
    ErhaiBentoCardView *card = [[ErhaiBentoCardView alloc] initWithFrame:NSZeroRect];
    addLabel(card, sectionFont(), [NSColor secondaryLabelColor], NSTextAlignmentLeft,
             NSMakeRect(kInset, 9.0, 150.0, 16.0)).stringValue = L(section);
    [_customizeGroup addSubview:card];
    return card;
}

- (NSSegmentedControl *)addSegments:(NSArray<NSString *> *)labels to:(NSView *)card frame:(NSRect)frame
                             action:(SEL)action {
    NSSegmentedControl *seg = [NSSegmentedControl segmentedControlWithLabels:labels
                                                                trackingMode:NSSegmentSwitchTrackingSelectOne
                                                                      target:self
                                                                      action:action];
    seg.controlSize = NSControlSizeSmall;
    seg.font = textFont(11.0, NSFontWeightRegular);
    seg.frame = frame;
    for (NSUInteger i = 0; i < labels.count; ++i) [seg setWidth:floor((frame.size.width - 4.0) / labels.count) forSegment:i];
    [card addSubview:seg];
    return seg;
}

- (void)buildCustomize {
    _customizeGroup = [[ErhaiFlippedView alloc] initWithFrame:NSZeroRect];
    [_document addSubview:_customizeGroup];
    _flagBoxes = [NSMutableArray array];
    __weak typeof(self) weakSelf = self;

    _barPrefCard = [self addPrefCard:@"cust.bar.section"];
    CGFloat y = [self addFlagBoxes:kBarBoxes count:sizeof(kBarBoxes) / sizeof(kBarBoxes[0]) to:_barPrefCard];
    [_barPrefCard addSubview:[[ErhaiHairlineView alloc] initWithFrame:NSMakeRect(kInset, y + 2.0, kInnerWidth - 2 * kInset, 1.0)]];
    addLabel(_barPrefCard, bodyFont(), [NSColor secondaryLabelColor], NSTextAlignmentLeft,
             NSMakeRect(kInset, y + 11.0, 88.0, 17.0)).stringValue = L(@"cust.bar.netStyle");
    _segNetStyle = [self addSegments:@[L(@"cust.bar.netSingle"), L(@"cust.bar.netDual")] to:_barPrefCard
                               frame:NSMakeRect(106.0, y + 8.0, kInnerWidth - kInset - 106.0, 22.0)
                              action:@selector(onNetStyle:)];
    _barPrefCard.frame = NSMakeRect(0, 0, kInnerWidth, y + 38.0);

    _panelPrefCard = [self addPrefCard:@"cust.panel.section"];
    y = [self addFlagBoxes:kPanelBoxes count:sizeof(kPanelBoxes) / sizeof(kPanelBoxes[0]) to:_panelPrefCard];
    _panelPrefCard.frame = NSMakeRect(0, 0, kInnerWidth, y + 6.0);
    [_panelPrefCard viewWithTag:ErhaiFlagPanelBootSwitch].hidden = !_model.hasBootSwitch;

    // One row per quick control: shown in the panel, and as its own menu bar item.
    _controlsPrefCard = [self addPrefCard:@"cust.controls.section"];
    NSTextField *panelHead = addLabel(_controlsPrefCard, captionFont(), [NSColor tertiaryLabelColor],
                                      NSTextAlignmentCenter, NSMakeRect(kInnerWidth - 160.0, 10.0, 70.0, 14.0));
    panelHead.stringValue = L(@"cust.controls.panel");
    NSTextField *barHead = addLabel(_controlsPrefCard, captionFont(), [NSColor tertiaryLabelColor],
                                    NSTextAlignmentCenter, NSMakeRect(kInnerWidth - 84.0, 10.0, 70.0, 14.0));
    barHead.stringValue = L(@"cust.controls.bar");
    _chkControlPanel = [NSMutableArray array];
    _chkControlBar = [NSMutableArray array];
    y = 30.0;
    for (NSUInteger i = 0; i < _model.controls.count; ++i) {
        addLabel(_controlsPrefCard, bodyFont(), [NSColor labelColor], NSTextAlignmentLeft,
                 NSMakeRect(kInset, y, kInnerWidth - 176.0, 18.0)).stringValue = _model.controls[i].label;
        for (NSUInteger bar = 0; bar < 2; ++bar) {
            NSButton *box = [NSButton checkboxWithTitle:@"" target:self action:@selector(onPlaceControl:)];
            box.tag = (NSInteger)i;
            box.frame = NSMakeRect(bar ? kInnerWidth - 58.0 : kInnerWidth - 134.0, y, 18.0, 18.0);
            [_controlsPrefCard addSubview:box];
            [bar ? _chkControlBar : _chkControlPanel addObject:box];
        }
        y += 22.0;
    }
    _controlsPrefCard.frame = NSMakeRect(0, 0, kInnerWidth, y + 6.0);
    _controlsPrefCard.hidden = _model.controls.count == 0;

    _refreshCard = [self addPrefCard:@"cust.refresh.section"];
    NSMutableArray *choices = [NSMutableArray array];
    for (NSUInteger i = 0; i < kErhaiRefreshChoiceCount; ++i) {
        [choices addObject:[NSString stringWithFormat:L(@"cust.refresh.seconds"), kErhaiRefreshChoices[i]]];
    }
    _segRefresh = [self addSegments:choices to:_refreshCard frame:NSMakeRect(kInset, 31.0, kInnerWidth - 2 * kInset, 24.0)
                             action:@selector(onRefresh:)];
    y = 64.0;
    if (_model.showsLaunchAtLogin) {
        _chkLaunchAtLogin = [NSButton checkboxWithTitle:L(@"cust.launchAtLogin") target:self
                                                 action:@selector(onLaunchAtLogin:)];
        _chkLaunchAtLogin.font = bodyFont();
        _chkLaunchAtLogin.frame = NSMakeRect(kInset, 62.0, kInnerWidth - 2 * kInset, 18.0);
        [_refreshCard addSubview:_chkLaunchAtLogin];
        y = 88.0;
    }
    _refreshCard.frame = NSMakeRect(0, 0, kInnerWidth, y);

    _resetBtn = [[ErhaiPillView alloc] initWithSize:ErhaiPillButton style:ErhaiPillStyleCard];
    _resetBtn.text = L(@"cust.reset");
    _resetBtn.onAction = ^{ [weakSelf.delegate popoverDidResetPrefs]; };
    [_customizeGroup addSubview:_resetBtn];
    _doneBtn = [[ErhaiPillView alloc] initWithSize:ErhaiPillButton style:ErhaiPillStyleAccentSolid];
    _doneBtn.text = L(@"cust.done");
    _doneBtn.onAction = ^{ weakSelf.customizeMode = NO; };
    [_customizeGroup addSubview:_doneBtn];
}

- (void)setLaunchAtLogin:(BOOL)launchAtLogin {
    _launchAtLogin = launchAtLogin;
    _chkLaunchAtLogin.state = launchAtLogin ? NSControlStateValueOn : NSControlStateValueOff;
}

#pragma mark - Preferences

- (void)prefsChanged {
    if (!self.isViewLoaded) return;
    [self syncCustomize];
    [self relayout];
}

- (void)syncCustomize {
    ErhaiPrefs prefs = _store.prefs;
    for (NSButton *box in _flagBoxes) {
        box.state = prefs.flags[box.tag] ? NSControlStateValueOn : NSControlStateValueOff;
        if (box.tag == ErhaiFlagBarPowerOnBattery) box.enabled = prefs.flags[ErhaiFlagBarPower];
    }
    _segNetStyle.selectedSegment = prefs.flags[ErhaiFlagBarNetDualStacked] ? 1 : 0;
    _segRefresh.selectedSegment = -1;
    for (NSUInteger i = 0; i < kErhaiRefreshChoiceCount; ++i) {
        if (kErhaiRefreshChoices[i] == prefs.refreshSec) _segRefresh.selectedSegment = (NSInteger)i;
    }
    for (NSUInteger i = 0; i < _model.controls.count; ++i) {
        NSString *identifier = _model.controls[i].identifier;
        _chkControlPanel[i].state = [_store control:identifier inBar:NO] ? NSControlStateValueOn : NSControlStateValueOff;
        _chkControlBar[i].state = [_store control:identifier inBar:YES] ? NSControlStateValueOn : NSControlStateValueOff;
    }
    _chkLaunchAtLogin.state = _launchAtLogin ? NSControlStateValueOn : NSControlStateValueOff;
}

- (void)onFlagBox:(NSButton *)box {
    ErhaiPrefs prefs = _store.prefs;
    BOOL on = box.state == NSControlStateValueOn;
    prefs.flags[box.tag] = on;
    if (box.tag == ErhaiFlagExpandByDefault) self.expanded = on;
    [self.delegate popoverDidChangePrefs:prefs];
}

- (void)onNetStyle:(NSSegmentedControl *)seg {
    ErhaiPrefs prefs = _store.prefs;
    prefs.flags[ErhaiFlagBarNetDualStacked] = seg.selectedSegment == 1;
    [self.delegate popoverDidChangePrefs:prefs];
}

- (void)onRefresh:(NSSegmentedControl *)seg {
    ErhaiPrefs prefs = _store.prefs;
    prefs.refreshSec = kErhaiRefreshChoices[MAX(0, seg.selectedSegment)];
    [self.delegate popoverDidChangePrefs:prefs];
}

- (void)onPlaceControl:(NSButton *)box {
    [self.delegate popoverDidPlaceControl:_model.controls[box.tag] inBar:[_chkControlBar containsObject:box]
                                    shown:box.state == NSControlStateValueOn];
}

- (void)onLaunchAtLogin:(NSButton *)box {
    [self.delegate popoverRequestLaunchAtLogin:box.state == NSControlStateValueOn];
}

#pragma mark - Layout

- (void)setCustomizeMode:(BOOL)customizeMode {
    if (_customizeMode == customizeMode) return;
    _customizeMode = customizeMode;
    [_document scrollPoint:NSZeroPoint];
    if (!self.isViewLoaded) return;
    [self syncCustomize];
    [self relayout];
}

- (void)setExpanded:(BOOL)expanded {
    if (_expanded == expanded) return;
    _expanded = expanded;
    if (self.isViewLoaded) {
        [self relayout];
        if (_expanded && !_customizeMode) [self.delegate popoverNeedsDetails];
    }
}

- (void)fitBelowButton:(NSStatusBarButton *)button {
    NSWindow *window = button.window;
    NSScreen *screen = window.screen;
    if (!screen) return;
    NSRect anchor = [window convertRectToScreen:[button convertRect:button.bounds toView:nil]];
    NSRect visible = screen.visibleFrame;
    // Stay below the anchor even with a hidden menu bar. Reserve the menu bar's
    // own thickness for the popover arrow and window edge outside the view.
    _availableHeight = floor(MIN(NSMinY(anchor), NSMaxY(visible)) - NSMinY(visible)
                             - NSStatusBar.systemStatusBar.thickness);
    if (self.isViewLoaded) [self relayout];
}

- (void)viewDidLayout {
    [super viewDidLayout];
    // AppKit may allocate less than requested, e.g. during a display change.
    _scroll.frame = NSMakeRect(0, kContentTop, kPopoverWidth, MAX(0, NSHeight(_container.bounds) - kContentTop));
}

// Stacks the visible cards, each laid out by its own method, and sizes the popover to them.
- (void)relayout {
    [self layoutHeader];
    CGFloat bodyH = _customizeMode ? [self layoutCustomize] : [self layoutDashboard];
    _dashboardGroup.hidden = _customizeMode;
    _customizeGroup.hidden = !_customizeMode;
    (_customizeMode ? _customizeGroup : _dashboardGroup).frame = NSMakeRect(kPadX, 0, kInnerWidth, bodyH);
    PanelViewport v = panelViewport(bodyH, _availableHeight ?: CGFLOAT_MAX, NSMinY(_scroll.contentView.bounds));
    [_document setFrameSize:NSMakeSize(kPopoverWidth, v.document)];
    _scroll.frame = NSMakeRect(0, kContentTop, kPopoverWidth, v.clip);
    [_document scrollPoint:NSMakePoint(0, v.offset)];
    NSSize size = NSMakeSize(kPopoverWidth, v.height);
    // NSPopover resizes its window and content view itself; resizing the content view first leaves it believing the
    // size already matches, so expanding would clip the top.
    self.preferredContentSize = size;
    if (self.owningPopover) {
        self.owningPopover.contentSize = size;
    } else {
        [_effectView setFrameSize:size];
    }
}

- (CGFloat)layoutCustomize {
    CGFloat y = 0.0;
    for (NSView *card in @[_barPrefCard, _panelPrefCard, _controlsPrefCard, _refreshCard]) {
        if (card.hidden) continue;
        card.frame = NSMakeRect(0, y, kInnerWidth, card.frame.size.height);
        y += card.frame.size.height + kGap;
    }
    y += 2.0;
    _resetBtn.frame = NSMakeRect(0, y, MAX(102.0, _resetBtn.fittedWidth), kToggleHeight);
    _doneBtn.frame = NSMakeRect(kInnerWidth - 94.0, y, 94.0, kToggleHeight);
    return y + kToggleHeight;
}

// A hosted SwiftUI view fills its card at the height its content asks for.
static CGFloat layoutHosted(NSView *view) {
    if (!view) return 0.0;
    CGFloat width = kInnerWidth - 2 * kInset;
    [view setFrameSize:NSMakeSize(width, NSHeight(view.frame))];
    CGFloat h = ceil(view.fittingSize.height);
    view.frame = NSMakeRect(kInset, kInset, width, h);
    return h + 2 * kInset;
}

- (CGFloat)layoutDashboard {
    ErhaiPrefs prefs = _store.prefs;
    NSArray<NSView *> *cards = @[_computeRow, _netCard, _powerCard, _hwCard, _historyCard, _expandToggleBtn, _controlsCard,
                                 _actionsCard, _switchCard, _emptyHintCard];
    CGFloat heights[] = {
        prefs.flags[ErhaiFlagPanelCompute] ? [self layoutComputeRow] : 0.0,
        prefs.flags[ErhaiFlagPanelNetwork] ? [self layoutNetCard] : 0.0,
        prefs.flags[ErhaiFlagPanelPower] ? [self layoutPowerCard] : 0.0,
        _expanded ? [self layoutHardwareCard] : 0.0,
        _expanded ? layoutHosted(_historyView) : 0.0,
        [self layoutExpandToggle],
        [self layoutControlsCard],
        layoutHosted(_actionsView),
        prefs.flags[ErhaiFlagPanelBootSwitch] ? [self layoutBootSwitchCard] : 0.0,
        0.0,
    };
    // The hint stands for the modules the Customize page turns on and off.
    BOOL anyCard = NO;
    for (NSUInteger i = 0; i < cards.count; ++i) {
        if (cards[i] != _expandToggleBtn && cards[i] != _controlsCard && cards[i] != _actionsCard && heights[i] > 0) anyCard = YES;
    }
    if (!anyCard) heights[cards.count - 1] = [self layoutEmptyHint];
    CGFloat y = 0.0;
    for (NSUInteger i = 0; i < cards.count; ++i) {
        cards[i].hidden = heights[i] <= 0.0;
        if (cards[i].hidden) continue;
        cards[i].frame = NSMakeRect(0, panelStack(&y, heights[i]), kInnerWidth, heights[i]);
    }
    return y;
}

// A card's details below its summary, overlapping its bottom padding.
- (CGFloat)heightWithDetail:(ErhaiDetailList *)list base:(CGFloat)base width:(CGFloat)width {
    list.hidden = !_expanded;
    if (!_expanded) return base;
    CGFloat h = [list layoutWithWidth:width];
    list.frame = NSMakeRect(0, base - 2.0, width, h);
    return h > 0.0 ? base - 2.0 + h + kListBottom : base;
}

- (CGFloat)layoutComputeRow {
    CGFloat h = MAX([self heightWithDetail:_cpuDetail base:kTileHeight width:kTileWidth],
                    [self heightWithDetail:_memDetail base:kTileHeight width:kTileWidth]);
    _cpuCard.frame = NSMakeRect(0, 0, kTileWidth, h);
    _memCard.frame = NSMakeRect(kTileWidth + kGap, 0, kTileWidth, h);
    CGFloat right = kTileWidth - kInset;
    CGFloat pW = labelWidth(_memPressureLabel, _memPressureLabel.stringValue);
    _memPressureLabel.frame = NSMakeRect(right - pW, 64.0, pW, 15.0);
    _memPressureDot.frame = NSMakeRect(NSMinX(_memPressureLabel.frame) - 8.5, 68.0, 6.5, 6.5);
    _memUsedLabel.frame = NSMakeRect(kInset, 64.0, MAX(0.0, NSMinX(_memPressureDot.frame) - 2.0 - kInset), 15.0);
    return h;
}

- (CGFloat)layoutNetCard {
    return [self heightWithDetail:_netDetail base:kNetHeight width:kInnerWidth];
}

// Expanded, the battery's temperature is in its own row.
- (NSString *)thermalSummary {
    if (_lowPower) return [NSString stringWithFormat:L(@"panel.thermal.lowPower"), _thermalState ?: @""];
    return !_expanded && _batteryTemp ? [NSString stringWithFormat:L(@"panel.thermal.withTemp"), _thermalState, _batteryTemp]
                                      : [NSString stringWithFormat:L(@"panel.thermal.only"), _thermalState ?: @""];
}

// The battery's bar and time row, or for a Mac without a battery only the thermal row.
- (CGFloat)layoutPowerCard {
    CGFloat right = kInnerWidth - kInset;
    _powerBarView.hidden = _powerTimeLabel.hidden = !_batteryInstalled;
    CGFloat badgeW = MIN(_powerBadgePill.fittedWidth, kInnerWidth / 2.0 - kInset);
    _powerBadgePill.frame = NSMakeRect(right - badgeW, 11.0, badgeW, 16.0);
    _powerStateLabel.frame = NSMakeRect(34.0, 10.0, NSMinX(_powerBadgePill.frame) - 4.0 - 34.0, 18.0);
    CGFloat rowY = _batteryInstalled ? 53.0 : 36.0;
    _thermalLabel.stringValue = [self thermalSummary];
    CGFloat thW = MIN(labelWidth(_thermalLabel, _thermalLabel.stringValue), kInnerWidth / 2.0);
    _thermalLabel.frame = NSMakeRect(right - thW, rowY, thW, 16.0);
    _thermalDot.frame = NSMakeRect(NSMinX(_thermalLabel.frame) - 9.0, rowY + 4.5, 6.5, 6.5);
    _powerTimeLabel.frame = NSMakeRect(kInset, rowY, NSMinX(_thermalDot.frame) - 4.0 - kInset, 16.0);
    return [self heightWithDetail:_powerDetail base:rowY + 27.0 width:kInnerWidth];
}

- (CGFloat)layoutHardwareCard {
    CGFloat h = [self heightWithDetail:_hwDetail base:kHardwareHeader width:kInnerWidth];
    return h > kHardwareHeader ? h : 0.0;
}

- (CGFloat)layoutExpandToggle {
    _expandToggleBtn.text = L(_expanded ? @"panel.expand.less" : @"panel.expand.more");
    _expandToggleBtn.symbolName = _expanded ? @"chevron.up" : @"chevron.down";
    return kToggleHeight;
}

// Up to four buttons a row, evenly spread across the card.
- (CGFloat)layoutControlsCard {
    NSMutableArray<ErhaiControlButton *> *visible = [NSMutableArray array];
    for (ErhaiControlButton *b in _controlButtons) {
        b.hidden = ![_store control:b.control.identifier inBar:NO];
        if (!b.hidden) [visible addObject:b];
    }
    if (visible.count == 0) return 0.0;
    CGFloat columnW = floor((kInnerWidth - 2 * kGap) / (CGFloat)kControlsPerRow);
    for (NSUInteger i = 0; i < visible.count; ++i) {
        NSUInteger row = i / kControlsPerRow, col = i % kControlsPerRow;
        NSUInteger inRow = MIN((NSUInteger)kControlsPerRow, visible.count - row * kControlsPerRow);
        CGFloat x0 = floor((kInnerWidth - columnW * (CGFloat)inRow) / 2.0);
        visible[i].frame = NSMakeRect(x0 + columnW * (CGFloat)col, kInset + (kControlHeight + 10.0) * (CGFloat)row,
                                      columnW, kControlHeight);
    }
    NSUInteger rows = (visible.count + kControlsPerRow - 1) / kControlsPerRow;
    return kInset + (kControlHeight + 10.0) * (CGFloat)rows;
}

// The targets two to a row, a row stretched when alone, below the pending banner when a restart is pending.
- (CGFloat)layoutBootSwitchCard {
    if (!_model.hasBootSwitch) return 0.0;
    BOOL pending = _pendingText.length > 0;
    NSMutableArray<NSView *> *buttons = [NSMutableArray array];
    for (ErhaiBootTarget *target in _bootTargets) {
        if (target.button) [buttons addObject:_bootButtons[target.identifier]];
    }
    if (!pending && buttons.count == 0 && !_bootStatus.length) return 0.0;
    _pendingLabel.stringValue = pending ? [NSString stringWithFormat:L(@"panel.switch.pending"), _pendingText] : @"";
    CGFloat width = kInnerWidth - 2 * kInset;
    _pendingBanner.hidden = !pending;
    _pendingBanner.frame = NSMakeRect(kInset, 8.0, width, 24.0);
    CGFloat cancelW = MAX(52.0, _pendingCancelPill.fittedWidth);
    _pendingCancelPill.frame = NSMakeRect(width - cancelW, 2.0, cancelW, 20.0);
    _pendingLabel.frame = NSMakeRect(2.0, 4.0, width - cancelW - 8.0, 16.0);
    for (NSUInteger i = 0; i < buttons.count; ++i) {
        PanelBox box = panelSwitchButton(i, buttons.count, pending);
        buttons[i].frame = NSMakeRect(box.x, box.y, box.w, box.h);
    }
    CGFloat height = panelSwitchHeight(buttons.count, pending);
    _bootInfo.hidden = !_bootStatus.length;
    if (_bootInfo.hidden) return height;
    _bootInfo.stringValue = _bootStatus;
    CGFloat h = ceil([_bootInfo.cell cellSizeForBounds:NSMakeRect(0, 0, width, CGFLOAT_MAX)].height);
    _bootInfo.frame = NSMakeRect(kInset, height ?: kGap, width, h);
    return NSMaxY(_bootInfo.frame) + kGap;
}

- (CGFloat)layoutEmptyHint {
    _emptyHintLabel.frame = NSMakeRect(kInset, 20.0, kInnerWidth - 2 * kInset, 18.0);
    return 58.0;
}

- (ErhaiDetail)detailsNeeded {
    if (_customizeMode) return 0;
    ErhaiPrefs prefs = _store.prefs;
    ErhaiAvailable available = _available;
    ErhaiDetail d = 0;
    if (prefs.flags[ErhaiFlagPanelCompute]) {
        d |= ErhaiDetailMemory;
        if ((available & ErhaiAvailableClusterFreq) || _expanded) d |= ErhaiDetailClusters;
        if (available & ErhaiAvailableCpuTemp) d |= ErhaiDetailCpuTemp;
        if (_expanded) d |= ErhaiDetailLoad;
    }
    if (_expanded) {
        d |= ErhaiDetailHardware;
        if (prefs.flags[ErhaiFlagPanelNetwork]) d |= ErhaiDetailAddresses;
        if (prefs.flags[ErhaiFlagPanelPower] && (available & ErhaiAvailableSpeedLimit)) d |= ErhaiDetailSpeedLimit;
    }
    return d;
}

#pragma mark - Updates

- (void)updateControls {
    for (ErhaiControlButton *b in _controlButtons) [b refresh];
}

- (void)setToolUpdateAvailable:(BOOL)available {
    _moreBtn.badge = available;
}

- (void)updatePlatformRelease:(ErhaiUpdateState)state latestVersion:(NSString *)latestVersion {
    _updateState = state;
    _latestVersion = [latestVersion copy];
    if (!self.isViewLoaded) return;
    [self refreshVersionPill];
    [self layoutHeader];
}

- (void)refreshVersionPill {
    BOOL newer = _updateState == ErhaiUpdateStateAvailable && _latestVersion.length > 0;
    _versionPill.text = newer ? [@"↑ " stringByAppendingString:ErhaiVersionLabel(_latestVersion, nil)]
                              : ErhaiVersionLabel(_model.platformVersion, nil);
    _versionPill.style = newer ? ErhaiPillStyleAccentSolid : ErhaiPillStylePlain;
}

- (void)updateBootTargets:(NSArray<ErhaiBootTarget *> *)targets pendingLabel:(NSString *)pendingLabel {
    BOOL changed = ![_bootInfo.stringValue isEqualToString:_bootStatus ?: @""] || ![_bootTargets isEqualToArray:targets] ||
                   !(_pendingText == pendingLabel || [_pendingText isEqualToString:pendingLabel]);
    _bootTargets = [targets copy];
    _pendingText = [pendingLabel copy];
    if (!self.isViewLoaded || !changed) return;
    [self syncBootButtons];
    [self relayout];
}

// A button for each target that has one; the others' are hidden.
- (void)syncBootButtons {
    __weak typeof(self) weakSelf = self;
    for (ErhaiBootTarget *target in _bootTargets) {
        if (!target.button || _bootButtons[target.identifier]) continue;
        ErhaiPillView *b = [[ErhaiPillView alloc] initWithSize:ErhaiPillButton style:ErhaiPillStyleNeutral];
        b.symbolName = target.symbol;
        b.text = [NSString stringWithFormat:L(@"panel.switch.restartTo"), target.label];
        b.onAction = ^{ [weakSelf.delegate popoverRequestBoot:target]; };
        _bootButtons[target.identifier] = b;
        [_switchCard addSubview:b];
    }
    for (NSString *identifier in _bootButtons) {
        BOOL present = NO;
        for (ErhaiBootTarget *target in _bootTargets) present |= [target.identifier isEqualToString:identifier];
        _bootButtons[identifier].hidden = !present;
    }
}

// A name from the profile or the system, localized here once; a cluster without one is numbered.
- (NSString *)clusterName:(unsigned)index {
    NSString *raw = index < _model.clusterNames.count ? _model.clusterNames[index] : @"";
    if (raw.length == 0) return [NSString stringWithFormat:L(@"panel.cpu.cluster"), index + 1];
    return [NSBundle.mainBundle localizedStringForKey:[@"cluster." stringByAppendingString:raw] value:raw table:nil];
}

- (void)updateWithCpu:(ErhaiCpuSample)cpu
         cpuSparkline:(const double *)cpuHistory
             cpuCount:(unsigned)cpuCount
               memory:(ErhaiMemSample)mem
              details:(ErhaiPanelDetails)details
              network:(ErhaiNetSample)net
          rxSparkline:(const double *)rxHistory
          txSparkline:(const double *)txHistory
             netCount:(unsigned)netCount
                power:(ErhaiPowerSample)power
         thermalState:(NSProcessInfoThermalState)thermalState {
    if (!self.isViewLoaded) return;
    BOOL reshape = details.available != _available;
    _available = details.available;
    reshape |= [self refreshCpu:cpu history:cpuHistory count:cpuCount details:details];
    reshape |= [self refreshMemory:mem details:details];
    reshape |= [self refreshNetwork:net details:details rx:rxHistory tx:txHistory count:netCount];
    reshape |= [self refreshPower:power details:details thermalState:thermalState];
    reshape |= [self refreshHardware:details];
    if (_expanded && _historyView && !_customizeMode) {
        // A newly available reading, charge control or wrapped policy line changes the hosted view.
        reshape |= NSHeight(_historyView.frame) != ceil(_historyView.fittingSize.height);
    }
    if (_actionsView && !_customizeMode) {
        // An offered update or a flashlight message.
        reshape |= NSHeight(_actionsView.frame) != ceil(_actionsView.fittingSize.height);
    }
    if (reshape) [self relayout];
}

// Each refresh returns whether a row appeared or went, so the cards must be stacked again.
- (BOOL)refreshCpu:(ErhaiCpuSample)cpu history:(const double *)history count:(unsigned)count
           details:(ErhaiPanelDetails)details {
    setText(_cpuPctLabel, cpu.valid ? ErhaiPercent(cpu.totalPercent) : @"--");
    [_cpuSparkView setPrimary:history secondary:NULL count:count maxScale:100.0];

    NSString *split = cpu.valid ? [NSString stringWithFormat:L(@"panel.cpu.userSys"), (int)llround(cpu.userPercent),
                                   (int)llround(cpu.systemPercent)] : @"--";
    NSMutableArray<NSString *> *ghz = [NSMutableArray array];
    for (unsigned i = 0; i < details.clusterCount; ++i) {
        if (details.clusters[i].freqValid) [ghz addObject:ErhaiGHz(details.clusters[i].mhz)];
    }
    NSMutableArray<NSString *> *footer = [NSMutableArray array];
    if (ghz.count) [footer addObject:[ErhaiJoin(ghz) stringByAppendingString:@" GHz"]];
    else if (cpu.valid) [footer addObject:split];
    if (details.cpuTempValid) [footer addObject:ErhaiTemp(details.cpuTempC)];
    setText(_cpuFreqLabel, footer.count ? ErhaiJoin(footer) : @"--");

    BOOL reshape = [_cpuDetail setValue:details.loadValid ? ErhaiLoad(details.load) : @"--" ofRow:_cpuLoadRow];
    reshape |= [_cpuDetail setValue:split ofRow:_cpuSplitRow];
    BOOL haveFreq = _available & ErhaiAvailableClusterFreq;
    for (unsigned i = 0; i < kErhaiMaxClusters; ++i) {
        ErhaiClusterInfo c = details.clusters[i];
        NSString *value = nil;
        if (i < details.clusterCount) {
            if (!c.freqValid) value = haveFreq ? @"--" : [NSString stringWithFormat:L(@"panel.cpu.cores"), c.cores];
            else if (c.limitMhz > 0) value = ErhaiRatio(ErhaiGHz(c.mhz), ErhaiGHz(c.limitMhz), @"GHz");
            else value = [ErhaiGHz(c.mhz) stringByAppendingString:@" GHz"];
        }
        reshape |= [_cpuDetail setValue:value ofRow:_cpuClusterRow[i]];
    }
    return reshape;
}

- (BOOL)refreshMemory:(ErhaiMemSample)mem details:(ErhaiPanelDetails)details {
    int level = pressureLevel(details.pressureValid ? details.pressureLevel : 1);
    NSColor *color = levelColor(level);
    _memSymbolView.contentTintColor = color;
    _memPressureDot.dotColor = color;
    _memBarView.barColor = color;
    BOOL valid = mem.valid && mem.totalBytes > 0;
    if (valid) {
        uint64_t active = mem.usedBytes > mem.compressedBytes ? mem.usedBytes - mem.compressedBytes : 0;
        [_memBarView setPrimary:(double)active / (double)mem.totalBytes
                      secondary:(double)mem.compressedBytes / (double)mem.totalBytes];
    }
    setText(_memPctLabel, valid ? ErhaiPercent(mem.usedPercent) : @"--");
    setText(_memUsedLabel, valid ? ErhaiRatio(ErhaiGiB(mem.usedBytes), ErhaiGiB(mem.totalBytes), @"GB") : @"--");
    if (setText(_memPressureLabel, pressureText(level)) && !_computeRow.hidden) [self layoutComputeRow];

    BOOL reshape = [_memDetail setValue:valid ? ErhaiBytes(mem.appBytes) : @"--" ofRow:_memAppRow];
    reshape |= [_memDetail setValue:valid ? ErhaiBytes(mem.wiredBytes) : @"--" ofRow:_memWiredRow];
    reshape |= [_memDetail setValue:valid ? ErhaiBytes(mem.compressedBytes) : @"--" ofRow:_memCompRow];
    reshape |= [_memDetail setValue:details.swapValid ? ErhaiBytes(details.swapUsedBytes) : @"--" ofRow:_memSwapRow];
    return reshape;
}

- (BOOL)refreshNetwork:(ErhaiNetSample)net details:(ErhaiPanelDetails)details rx:(const double *)rx
                    tx:(const double *)tx count:(unsigned)count {
    setText(_netDownValueLabel, ErhaiRate(net.valid ? net.rxBytesPerSec : 0));
    setText(_netUpValueLabel, ErhaiRate(net.valid ? net.txBytesPerSec : 0));

    NSString *symbol = @"network", *kind = L(@"panel.net.offline");
    if (net.activeLink) {
        switch (net.primaryKind) {
            case ErhaiNetLinkWiFi:
                symbol = @"wifi";
                kind = L(@"panel.net.wifi");
                break;
            case ErhaiNetLinkCellular:
                symbol = @"antenna.radiowaves.left.and.right";
                kind = L(@"panel.net.cellular");
                break;
            case ErhaiNetLinkUSB:
                kind = L(@"panel.net.usb");
                break;
            case ErhaiNetLinkEthernet:
            case ErhaiNetLinkNone:
                kind = L(@"panel.net.ethernet");
                break;
        }
    }
    setSymbol(_netSymbolView, symbol, 12.0);
    _netSymbolView.contentTintColor = net.activeLink ? [NSColor controlAccentColor] : [NSColor tertiaryLabelColor];
    setText(_netTitleLabel, kind);
    setText(_netSessionLabel, [NSString stringWithFormat:L(@"panel.net.session"), ErhaiBytes(net.sessionRxBytes),
                               ErhaiBytes(net.sessionTxBytes)]);
    double peak = MAX(erhai_sparkline_peak(rx, count, 65536.0), erhai_sparkline_peak(tx, count, 65536.0));
    [_netSparkView setPrimary:rx secondary:tx count:count maxScale:peak];

    NSString *iface = details.address[0] ? ErhaiJoin(@[@(details.addressInterface), @(details.address)]) : @"--";
    BOOL reshape = [_netDetail setValue:iface ofRow:_netIfaceRow];
    reshape |= [_netDetail setValue:[NSString stringWithFormat:L(@"panel.net.packets.val"), ErhaiCount(net.totalRxPackets),
                                     ErhaiCount(net.totalTxPackets), ErhaiCount(net.totalErrors)]
                              ofRow:_netPacketsRow];
    return reshape;
}

- (BOOL)refreshPower:(ErhaiPowerSample)power details:(ErhaiPanelDetails)details
        thermalState:(NSProcessInfoThermalState)thermalState {
    BOOL battery = power.valid ? power.batteryInstalled : _batteryInstalled;
    BOOL reshape = battery != _batteryInstalled;
    _batteryInstalled = battery;
    NSString *state = thermalText(thermalState);
    _thermalDot.dotColor = levelColor(thermalLevel(thermalState));
    _thermalState = state;
    _lowPower = NSProcessInfo.processInfo.lowPowerModeEnabled;
    _batteryTemp = power.valid && power.temperatureValid ? ErhaiTemp(power.temperatureC) : nil;
    BOOL relayoutCard = ![_thermalLabel.stringValue isEqualToString:[self thermalSummary]];

    NSMutableArray<NSString *> *thermal = [NSMutableArray arrayWithObject:state];
    if (details.speedLimitValid) [thermal addObject:[NSString stringWithFormat:L(@"panel.power.val.limit"),
                                                     ErhaiPercent(details.speedLimitPct)]];
    if (details.skinTempValid) [thermal addObject:[NSString stringWithFormat:L(@"panel.power.val.body"),
                                                   ErhaiTemp(details.skinTempC)]];
    reshape |= [_powerDetail setValue:ErhaiJoin(thermal) ofRow:_powerThermalRow];

    if (!power.valid) {
        setText(_powerStateLabel, L(@"panel.power.unavailable"));
        _powerBadgePill.hidden = YES;
        [_powerBarView setPrimary:0.0 secondary:0.0];
        setText(_powerTimeLabel, @"--");
        reshape |= [_powerDetail setValue:nil ofRow:_powerInputRow];
        reshape |= [_powerDetail setValue:nil ofRow:_powerWattsRow];
        reshape |= [_powerDetail setValue:nil ofRow:_powerBatteryRow];
        if (relayoutCard && !reshape && !_powerCard.hidden) [self layoutPowerCard];
        return reshape;
    }

    NSString *symbol = @"battery.100percent";
    NSColor *color = [NSColor systemGreenColor];
    if (!power.batteryInstalled || (power.online && !power.charging)) {
        symbol = @"powerplug";
    } else if (power.charging) {
        symbol = @"battery.100percent.bolt";
        if (power.fastCharging) color = fastChargeColor();
    } else if (power.percent < 15) {
        symbol = @"battery.0percent";
        color = [NSColor systemRedColor];
    } else if (power.percent < 25) {
        symbol = @"battery.25percent";
        color = [NSColor systemOrangeColor];
    } else if (power.percent < 60) {
        symbol = @"battery.50percent";
    } else if (power.percent < 85) {
        symbol = @"battery.75percent";
    }
    setSymbol(_powerSymbolView, symbol, 13.0);
    _powerSymbolView.contentTintColor = color;
    _powerBarView.barColor = color;
    [_powerBarView setPrimary:power.percent / 100.0 secondary:0.0];

    NSString *stateText;
    if (!power.batteryInstalled) stateText = L(@"panel.power.externalOnly");
    else if (power.charging) stateText = [NSString stringWithFormat:L(@"panel.power.charging"), power.percent];
    else if (power.online && power.fullyCharged) stateText = [NSString stringWithFormat:L(@"panel.power.full"), power.percent];
    else if (power.online) stateText = [NSString stringWithFormat:L(@"panel.power.external"), power.percent];
    else stateText = [NSString stringWithFormat:L(@"panel.power.battery"), power.percent];
    setText(_powerStateLabel, stateText);

    NSString *badge;
    if (!power.batteryInstalled) {
        badge = [NSString stringWithFormat:L(@"panel.power.systemBadge"),
                 ErhaiWatts(power.loadW > 0.0 ? power.loadW : power.inputW)];
    } else if (power.online) {
        NSString *tag = power.adapterDescription[0] ? @(power.adapterDescription)
                      : L(power.fastCharging ? @"panel.power.fastTag" : @"panel.power.usbTag");
        badge = ErhaiJoin(@[tag, ErhaiWatts(power.inputW)]);
    } else {
        badge = [NSString stringWithFormat:L(@"panel.power.drawBadge"), ErhaiWatts(power.loadW)];
    }
    _powerBadgePill.hidden = NO;
    _powerBadgePill.symbolName = power.batteryInstalled && power.online ? @"bolt.fill" : nil;
    _powerBadgePill.style = power.fastCharging ? ErhaiPillStyleFastCharge : ErhaiPillStylePlain;
    relayoutCard |= ![_powerBadgePill.text isEqualToString:badge];
    _powerBadgePill.text = badge;

    NSString *time;
    if (power.charging) time = ErhaiTimeLeft(power.timeToFullMin, YES) ?: L(@"panel.power.chargingSub");
    else if (power.online) time = L(@"panel.power.externalSub");
    else time = ErhaiTimeLeft(power.timeToEmptyMin, NO) ?: L(@"panel.power.batterySub");
    setText(_powerTimeLabel, time);

    BOOL fromInput = power.online || !power.batteryInstalled;
    [_powerDetail setKey:L(fromInput ? @"panel.power.kv.input" : @"panel.power.kv.cell") ofRow:_powerInputRow];
    NSString *input = fromInput ? (power.inputMv ? ErhaiJoin(@[ErhaiVolts(power.inputMv), ErhaiAmps((int)power.inputMa)]) : nil)
                    : (power.voltageMv ? ErhaiJoin(@[ErhaiVolts((uint32_t)power.voltageMv), ErhaiAmps(power.amperageMa)]) : nil);
    reshape |= [_powerDetail setValue:input ofRow:_powerInputRow];

    NSMutableArray<NSString *> *watts = [NSMutableArray array];
    if (power.batteryInstalled) [watts addObject:[NSString stringWithFormat:L(@"panel.power.val.batt"),
                                                  ErhaiWattsPrecise(power.batteryW, YES)]];
    if (power.loadW > 0.0) [watts addObject:[NSString stringWithFormat:L(@"panel.power.val.sys"),
                                             ErhaiWattsPrecise(power.loadW, NO)]];
    reshape |= [_powerDetail setValue:watts.count ? ErhaiJoin(watts) : nil ofRow:_powerWattsRow];

    NSMutableArray<NSString *> *health = [NSMutableArray array];
    if (power.healthValid) [health addObject:[NSString stringWithFormat:L(@"panel.power.val.health"),
                                              ErhaiPercent(power.healthPct)]];
    if (power.cyclesValid) [health addObject:[NSString stringWithFormat:L(@"panel.power.val.cycles"), power.cycleCount]];
    if (power.temperatureValid) [health addObject:ErhaiTemp(power.temperatureC)];
    reshape |= [_powerDetail setValue:power.batteryInstalled && health.count ? ErhaiJoin(health) : nil
                                ofRow:_powerBatteryRow];
    if (relayoutCard && !reshape && !_powerCard.hidden) [self layoutPowerCard];
    return reshape;
}

- (BOOL)refreshHardware:(ErhaiPanelDetails)details {
    NSString *gpu = nil;
    if (_model.gpuName || (_available & ErhaiAvailableGpuFreq)) {
        NSMutableArray<NSString *> *parts = [NSMutableArray array];
        if (_model.gpuName) [parts addObject:_model.gpuName];
        // The limit over the maximum only while a limit holds the GPU below it.
        if (details.gpuFreqValid) {
            BOOL limited = details.gpuLimitMhz > 0 && details.gpuLimitMhz < details.gpuMaxMhz;
            [parts addObject:limited ? ErhaiRatio(ErhaiMHz(details.gpuLimitMhz), ErhaiMHz(details.gpuMaxMhz), @"MHz")
                                     : [ErhaiMHz(details.gpuMaxMhz) stringByAppendingString:@" MHz"]];
        }
        if (details.gpuTempValid) [parts addObject:ErhaiTemp(details.gpuTempC)];
        if (details.gpuIrqActive) [parts addObject:@"IRQ"];
        gpu = ErhaiJoin(parts);
    }
    BOOL reshape = [_hwDetail setValue:gpu ofRow:_hwGpuRow];

    NSMutableArray<NSString *> *display = [NSMutableArray array];
    if (details.displayValid) {
        [display addObject:ErhaiResolution(details.displayWidthPx, details.displayHeightPx)];
        if (details.displayRefreshHz >= 1.0) [display addObject:ErhaiHz(details.displayRefreshHz)];
    }
    if (details.brightnessValid) [display addObject:[NSString stringWithFormat:L(@"panel.hw.val.brightness"),
                                                     ErhaiPercent(details.brightnessPct)]];
    reshape |= [_hwDetail setValue:display.count ? ErhaiJoin(display) : @"--" ofRow:_hwDisplayRow];
    reshape |= [_hwDetail setValue:details.storageValid ? ErhaiRatio(ErhaiGiB(details.storageUsedBytes),
                                                                     ErhaiGiB(details.storageTotalBytes), @"GB")
                                                        : @"--"
                             ofRow:_hwStorageRow];
    reshape |= [_hwDetail setValue:details.uptimeSeconds ? ErhaiDuration(details.uptimeSeconds) : @"--"
                             ofRow:_hwUptimeRow];
    return reshape;
}

@end
