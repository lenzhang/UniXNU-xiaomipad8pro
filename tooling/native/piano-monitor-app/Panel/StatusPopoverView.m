// SPDX-License-Identifier: BSD-2-Clause-Patent
// Apple Control Center–style popover for Piano Monitor (Xiaomi Pad 8 Pro).
// Three-tier progressive disclosure:
//   1. Minimal header + conditional alert/update banner + 2x2 quick control tiles
//   2. Two human-readable health cards (Power & Battery with signed wattage, Performance & Thermal) + 1-click Next Boot strip
//   3. Collapsible drawers (default collapsed): Updates & Packs, Pro Telemetry (with redacted diagnostics copy), Brand & Copyright
#import "StatusPopoverView.h"
#import "StatusFormat.h"
#import "PanelLayout.h"
#include <math.h>
#include <string.h>

#pragma mark - Constants & Style

static const CGFloat kCardRadius = 13.0;
static const CGFloat kButtonRadius = 9.0;
static const CGFloat kPillRadius = 6.0;
static const CGFloat kIconRadius = 9.0;
static const CGFloat kTileHeightCC = 48.0;
static const CGFloat kTorchBarHeight = 24.0;
static const CGFloat kBootStripHeight = 94.0;
static const CGFloat kBootStripPendingHeight = 118.0;
static const CGFloat kDrawerToggleHeight = 30.0;
static const CGFloat kBrandBarHeight = 30.0;
static NSString *const kRepoURLString = @"https://github.com/lenzhang/UniXNU-xiaomipad8pro";
static NSString *const kPackMetalCmd = @"sudo piano-update install --pack directmetal";
static NSString *const kPackInferCmd = @"sudo piano-update install --pack directinfer";

typedef NS_ENUM(NSInteger, ErhaiDrawerMode) {
    ErhaiDrawerNone = 0,
    ErhaiDrawerPacks,
    ErhaiDrawerTelemetry,
    ErhaiDrawerAbout,
};

static NSFont *textFont(CGFloat size, NSFontWeight weight) {
    return [NSFont systemFontOfSize:size weight:weight];
}

static NSFont *digitFont(CGFloat size, NSFontWeight weight) {
    return [NSFont monospacedDigitSystemFontOfSize:size weight:weight];
}

static NSFont *monoFont(CGFloat size, NSFontWeight weight) {
    return [NSFont monospacedSystemFontOfSize:size weight:weight];
}

static NSFont *sectionFont(void) { return textFont(11.5, NSFontWeightSemibold); }
static NSFont *bodyFont(void) { return textFont(11.5, NSFontWeightRegular); }
static NSFont *captionFont(void) { return textFont(10.0, NSFontWeightRegular); }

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
        normal = dynamicColor([NSColor colorWithWhite:1.0 alpha:0.70], [NSColor colorWithWhite:1.0 alpha:0.07]);
        hover = dynamicColor([NSColor colorWithWhite:1.0 alpha:0.88], [NSColor colorWithWhite:1.0 alpha:0.11]);
    });
    return hovered ? hover : normal;
}

static NSColor *drawerFill(void) {
    static NSColor *color;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        color = dynamicColor([NSColor colorWithWhite:1.0 alpha:0.88], [NSColor colorWithWhite:1.0 alpha:0.095]);
    });
    return color;
}

static NSColor *trackColor(void) {
    static NSColor *color;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        color = dynamicColor([NSColor colorWithWhite:0.0 alpha:0.08], [NSColor colorWithWhite:1.0 alpha:0.12]);
    });
    return color;
}

static NSColor *hairlineColor(void) {
    return dynamicColor([NSColor colorWithWhite:0.0 alpha:0.08], [NSColor colorWithWhite:1.0 alpha:0.12]);
}

static NSColor *softGreenBg(void) {
    return dynamicColor([NSColor colorWithRed:0.09 green:0.53 blue:0.29 alpha:0.14],
                        [NSColor colorWithRed:0.22 green:0.81 blue:0.49 alpha:0.20]);
}
static NSColor *softGreenFg(void) {
    return dynamicColor([NSColor colorWithRed:0.07 green:0.43 blue:0.24 alpha:1.0],
                        [NSColor colorWithRed:0.35 green:0.89 blue:0.58 alpha:1.0]);
}

static NSColor *softBlueBg(void) {
    return dynamicColor([NSColor colorWithRed:0.0 green:0.44 blue:0.89 alpha:0.13],
                        [NSColor colorWithRed:0.23 green:0.61 blue:1.0 alpha:0.22]);
}
static NSColor *softBlueFg(void) {
    return dynamicColor([NSColor colorWithRed:0.0 green:0.35 blue:0.69 alpha:1.0],
                        [NSColor colorWithRed:0.46 green:0.75 blue:1.0 alpha:1.0]);
}

static NSColor *softAmberBg(void) {
    return dynamicColor([NSColor colorWithRed:0.75 green:0.38 blue:0.0 alpha:0.13],
                        [NSColor colorWithRed:0.97 green:0.68 blue:0.27 alpha:0.22]);
}
static NSColor *softAmberFg(void) {
    return dynamicColor([NSColor colorWithRed:0.61 green:0.30 blue:0.0 alpha:1.0],
                        [NSColor colorWithRed:0.99 green:0.77 blue:0.40 alpha:1.0]);
}

static NSColor *softRedBg(void) {
    return dynamicColor([NSColor colorWithRed:0.81 green:0.18 blue:0.17 alpha:0.13],
                        [NSColor colorWithRed:1.0 green:0.42 blue:0.40 alpha:0.22]);
}
static NSColor *softRedFg(void) {
    return dynamicColor([NSColor colorWithRed:0.71 green:0.14 blue:0.13 alpha:1.0],
                        [NSColor colorWithRed:1.0 green:0.56 blue:0.54 alpha:1.0]);
}

static NSColor *xhsRed(void) {
    return [NSColor colorWithRed:1.0 green:0.141 blue:0.259 alpha:1.0]; // #FF2442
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

static NSString *pressureText(int level) {
    if (level >= 4) return L(@"mem.pressure.critical");
    if (level >= 2) return L(@"mem.pressure.warn");
    return L(@"mem.pressure.normal");
}

#pragma mark - Redaction Helper

NSString *ErhaiRedactDiagnostics(NSString *raw) {
    if (!raw.length) return @"";
    NSMutableString *out = [raw mutableCopy];
    NSArray<NSArray<NSString *> *> *rules = @[
        // Serial numbers / SN lines
        @[@"(?im)^(\\s*(?:serial(?:\\s*number)?|ioplatformserialnumber|sn)\\s*[:=]\\s*).*$", @"$1<redacted>"],
        // Wi-Fi SSID lines
        @[@"(?i)(\\b(?:ssid|wifi[_\\s]?name)\\s*[:=]\\s*)(?:\"[^\"]*\"|'[^']*'|[^\\s,;]+)", @"$1<redacted>"],
        // UUIDs
        @[@"\\b[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}\\b", @"<uuid>"],
        // MAC addresses
        @[@"\\b(?:[0-9A-Fa-f]{2}[:\\-]){5}[0-9A-Fa-f]{2}\\b", @"<mac>"],
        // IPv4 addresses
        @[@"\\b(?:25[0-5]|2[0-4]\\d|1?\\d?\\d)(?:\\.(?:25[0-5]|2[0-4]\\d|1?\\d?\\d)){3}\\b", @"<ip>"],
        // IPv6 addresses (full, compressed with '::', and optional zone id like %en0)
        @[@"(?<![A-Za-z0-9_:])(?:[0-9A-Fa-f]{1,4}:){2,7}[0-9A-Fa-f]{1,4}(?:%[A-Za-z0-9_]+)?(?![A-Za-z0-9_:])", @"<ipv6>"],
        @[@"(?<![A-Za-z0-9_:])(?:(?:[0-9A-Fa-f]{1,4}:){0,6}[0-9A-Fa-f]{1,4})?::(?:[0-9A-Fa-f]{1,4}(?::[0-9A-Fa-f]{1,4}){0,6})?(?:%[A-Za-z0-9_]+)?(?![A-Za-z0-9_:])", @"<ipv6>"],
        // Home directory usernames
        @[@"/Users/[^/\\s]+", @"/Users/<redacted>"],
    ];
    for (NSArray<NSString *> *rule in rules) {
        NSRegularExpression *re = [NSRegularExpression regularExpressionWithPattern:rule[0] options:0 error:nil];
        if (re) [re replaceMatchesInString:out options:0 range:NSMakeRange(0, out.length) withTemplate:rule[1]];
    }
    return out;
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

static NSTextField *addLabel(NSView *parent, NSFont *font, NSColor *color, NSTextAlignment align, NSRect frame) {
    NSTextField *label = makeLabel(font, color, align);
    label.frame = frame;
    [parent addSubview:label];
    return label;
}

static BOOL setText(NSTextField *label, NSString *text) {
    NSString *safe = text ?: @"";
    if ([label.stringValue isEqualToString:safe]) return NO;
    label.stringValue = safe;
    return YES;
}

static CGFloat labelWidth(NSTextField *label, NSString *text) {
    if (!text.length) return 0.0;
    return ceil([text sizeWithAttributes:@{ NSFontAttributeName: label.font }].width) + 4.0;
}

static NSImage *symbolImage(NSString *name, CGFloat ptSize, NSFontWeight weight) {
    NSImageSymbolConfiguration *cfg = [NSImageSymbolConfiguration configurationWithPointSize:ptSize weight:weight];
    NSImage *img = [[NSImage imageWithSystemSymbolName:name accessibilityDescription:nil] imageWithSymbolConfiguration:cfg];
    img.template = YES;
    return img;
}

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

static NSImage *loadBundlePNG(NSString *name) {
    NSString *path = [[NSBundle mainBundle] pathForResource:name ofType:@"png"];
    if (path) return [[NSImage alloc] initWithContentsOfFile:path];
    return nil;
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

#pragma mark - Model Classes

@implementation PianoLiveState
- (instancetype)init {
    self = [super init];
    if (self) {
        _clusterSummaries = @[];
        _torchLevelMa = 0;
        _lidSleepOnBattery = YES;
        _powerKeyDisplayOff = YES;
        _autoBrightnessOn = YES;
        _autoDeepSleepOn = YES;
        _backlightRequested = -1;
    }
    return self;
}
@end

@implementation ErhaiPanelModel
+ (instancetype)modelWithProfile:(ErhaiProfile *)profile
                         metrics:(ErhaiMetricsCollector *)metrics
                        controls:(NSArray<ErhaiControl *> *)controls {
    ErhaiPanelModel *m = [[ErhaiPanelModel alloc] init];
    ErhaiPowerSample power = [metrics readPowerFull:NO];
    m.deviceName = metrics.machineName;
    m.deviceSymbol = profile.deviceSymbol ?: (power.valid && power.batteryInstalled ? @"ipad.landscape"
                                                                                      : @"desktopcomputer");
    NSOperatingSystemVersion v = NSProcessInfo.processInfo.operatingSystemVersion;
    m.macOSLabel = v.patchVersion
        ? [NSString stringWithFormat:@"macOS %ld.%ld.%ld", (long)v.majorVersion, (long)v.minorVersion, (long)v.patchVersion]
        : [NSString stringWithFormat:@"macOS %ld.%ld", (long)v.majorVersion, (long)v.minorVersion];
    m.platformVersion = profile.platformVersion;
    m.platformCommit = profile.platformCommit;
    m.kernelVersion = profile.kernelVersion;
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

#pragma mark - Views

@interface ErhaiFlippedView : NSView
@end
@implementation ErhaiFlippedView
- (BOOL)isFlipped { return YES; }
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

@interface ErhaiSquircleIconView : NSView
@end
@implementation ErhaiSquircleIconView
- (instancetype)initWithFrame:(NSRect)frameRect symbolName:(NSString *)symbolName {
    self = [super initWithFrame:frameRect];
    if (!self) return nil;
    NSImageView *symbol = makeSymbolView(symbolName, 16.0, [NSColor controlAccentColor]);
    symbol.frame = NSInsetRect(self.bounds, 5.0, 5.0);
    [self addSubview:symbol];
    return self;
}
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSBezierPath *p = [NSBezierPath bezierPathWithRoundedRect:NSInsetRect(self.bounds, 0.5, 0.5)
                                                      xRadius:kIconRadius yRadius:kIconRadius];
    [[[NSColor controlAccentColor] colorWithAlphaComponent:0.15] setFill];
    [p fill];
    p.lineWidth = 0.5;
    [[[NSColor controlAccentColor] colorWithAlphaComponent:0.28] setStroke];
    [p stroke];
}
@end

@interface ErhaiCircularImageView : NSView
@property (nonatomic, strong, nullable) NSImage *image;
@property (nonatomic, assign) BOOL circle;
@property (nonatomic, assign) CGFloat cornerRadius;
@property (nonatomic, assign) BOOL whiteBackdrop;
@end

@implementation ErhaiCircularImageView
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSRect b = self.bounds;
    NSBezierPath *clip = _circle
        ? [NSBezierPath bezierPathWithOvalInRect:b]
        : [NSBezierPath bezierPathWithRoundedRect:b xRadius:_cornerRadius yRadius:_cornerRadius];
    [NSGraphicsContext saveGraphicsState];
    [clip addClip];
    if (_whiteBackdrop) {
        [[NSColor whiteColor] setFill];
        NSRectFill(b);
        NSRect inset = NSInsetRect(b, 3.0, 3.0);
        if (_image) [_image drawInRect:inset fromRect:NSZeroRect operation:NSCompositingOperationSourceOver fraction:1.0];
    } else if (_image) {
        [_image drawInRect:b fromRect:NSZeroRect operation:NSCompositingOperationSourceOver fraction:1.0];
    } else {
        [[[NSColor labelColor] colorWithAlphaComponent:0.08] setFill];
        NSRectFill(b);
    }
    [NSGraphicsContext restoreGraphicsState];
    if (_whiteBackdrop || _circle) {
        clip.lineWidth = 0.75;
        [hairlineColor() setStroke];
        [clip stroke];
    }
}
@end

// The controls drawn here are buttons to VoiceOver, and to the check that operates each one by its identifier
// (piano-gui-checks/verify_monitor_controls.py).
#define ERHAI_BUTTON_ACCESSIBILITY(ACTION, ENABLED, LABEL, PRESS) \
- (BOOL)isAccessibilityElement { return (ACTION) != nil; } \
- (NSAccessibilityRole)accessibilityRole { return NSAccessibilityButtonRole; } \
- (BOOL)isAccessibilityEnabled { return (ENABLED); } \
- (NSString *)accessibilityLabel { return (LABEL); } \
- (BOOL)accessibilityPerformPress { \
    if (!(ACTION) || !(ENABLED)) return NO; \
    PRESS; \
    return YES; \
}

@interface ErhaiBentoCardView : NSView
@property (nonatomic, copy, nullable) void (^onClick)(void);
@property (nonatomic, assign) BOOL drawerStyle;
@end

@implementation ErhaiBentoCardView {
    NSTrackingArea *_trackingArea;
    BOOL _hovered;
    BOOL _pressed;
}
ERHAI_BUTTON_ACCESSIBILITY(_onClick, YES, [super accessibilityLabel], _onClick())
- (BOOL)isFlipped { return YES; }
- (NSView *)hitTest:(NSPoint)point {
    NSView *hit = [super hitTest:point];
    return hit && self.onClick ? self : hit;
}
- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    if (_trackingArea) [self removeTrackingArea:_trackingArea];
    if (!self.onClick) return;
    _trackingArea = [[NSTrackingArea alloc] initWithRect:NSZeroRect
                                                 options:(NSTrackingMouseEnteredAndExited | NSTrackingActiveAlways | NSTrackingInVisibleRect)
                                                   owner:self
                                                userInfo:nil];
    [self addTrackingArea:_trackingArea];
}
- (void)setOnClick:(void (^)(void))onClick {
    _onClick = [onClick copy];
    [self updateTrackingAreas];
}
- (void)mouseEntered:(NSEvent *)e { (void)e; _hovered = YES; [self setNeedsDisplay:YES]; }
- (void)mouseExited:(NSEvent *)e { (void)e; _hovered = NO; _pressed = NO; [self setNeedsDisplay:YES]; }
- (void)mouseDown:(NSEvent *)e {
    if (!self.onClick) { [super mouseDown:e]; return; }
    _pressed = YES;
    [self setNeedsDisplay:YES];
}
- (void)mouseUp:(NSEvent *)e {
    if (!self.onClick) { [super mouseUp:e]; return; }
    BOOL wasPressed = _pressed;
    _pressed = NO;
    _hovered = NSPointInRect([self convertPoint:e.locationInWindow fromView:nil], self.bounds);
    [self setNeedsDisplay:YES];
    if (wasPressed && _hovered) self.onClick();
}
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSBezierPath *path = [NSBezierPath bezierPathWithRoundedRect:NSInsetRect(self.bounds, 0.5, 0.5)
                                                         xRadius:kCardRadius yRadius:kCardRadius];
    [(_drawerStyle ? drawerFill() : cardFill(_hovered || _pressed)) setFill];
    [path fill];
    path.lineWidth = 0.5;
    [hairlineColor() setStroke];
    [path stroke];
}
@end

@interface ErhaiCircleIconButton : NSView
@property (nonatomic, assign) BOOL badge;
@property (nonatomic, copy, nullable) void (^onAction)(NSView *sender);
@end

@implementation ErhaiCircleIconButton {
    NSTrackingArea *_tracking;
    BOOL _hovered;
    BOOL _pressed;
}
ERHAI_BUTTON_ACCESSIBILITY(_onAction, YES, self.toolTip, _onAction(self))
- (BOOL)isFlipped { return YES; }
- (instancetype)initWithFrame:(NSRect)frame symbolName:(NSString *)symbolName pointSize:(CGFloat)ptSize {
    self = [super initWithFrame:frame];
    if (!self) return nil;
    NSImageView *icon = makeSymbolView(symbolName, ptSize, [NSColor secondaryLabelColor]);
    icon.frame = NSInsetRect(self.bounds, 5.0, 5.0);
    [self addSubview:icon];
    return self;
}
- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    if (_tracking) [self removeTrackingArea:_tracking];
    _tracking = [[NSTrackingArea alloc] initWithRect:NSZeroRect
                                             options:(NSTrackingMouseEnteredAndExited | NSTrackingActiveAlways | NSTrackingInVisibleRect)
                                               owner:self
                                            userInfo:nil];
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
    NSBezierPath *bg = [NSBezierPath bezierPathWithRoundedRect:NSInsetRect(self.bounds, 0.5, 0.5) xRadius:8.0 yRadius:8.0];
    CGFloat alpha = _pressed ? 0.14 : (_hovered ? 0.10 : 0.055);
    [[[NSColor labelColor] colorWithAlphaComponent:alpha] setFill];
    [bg fill];
    if (_badge) {
        [[NSColor systemBlueColor] setFill];
        [[NSBezierPath bezierPathWithOvalInRect:NSMakeRect(self.bounds.size.width - 7.0, 1.0, 6.0, 6.0)] fill];
    }
}
@end

#pragma mark - Pills & Badges

typedef NS_ENUM(NSInteger, ErhaiPillSize) {
    ErhaiPillSmall,
    ErhaiPillButton,
};

typedef NS_ENUM(NSInteger, ErhaiPillStyle) {
    ErhaiPillStyleNeutral,
    ErhaiPillStyleCard,
    ErhaiPillStyleAccentSubtle,
    ErhaiPillStyleAccentSolid,
    ErhaiPillStyleGreenSoft,
    ErhaiPillStyleBlueSoft,
    ErhaiPillStyleAmberSoft,
    ErhaiPillStyleRedSoft,
    ErhaiPillStyleDarkActive,
    ErhaiPillStyleWhiteOnBanner,
    ErhaiPillStyleXHS,
    ErhaiPillStylePlain,
};

@interface ErhaiPillView : NSView
@property (nonatomic, copy) NSString *text;
@property (nonatomic, assign) ErhaiPillStyle style;
@property (nonatomic, copy, nullable) NSString *symbolName;
@property (nonatomic, assign) BOOL badgeDot;
@property (nonatomic, assign) BOOL enabled;
@property (nonatomic, assign) BOOL boldText;
@property (nonatomic, copy, nullable) NSColor *customFg;
@property (nonatomic, copy, nullable) void (^onAction)(void);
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

ERHAI_BUTTON_ACCESSIBILITY(_onAction, _enabled, _text, _onAction())

- (instancetype)initWithSize:(ErhaiPillSize)size style:(ErhaiPillStyle)style {
    self = [super initWithFrame:NSZeroRect];
    if (!self) return nil;
    BOOL small = size == ErhaiPillSmall;
    _font = small ? digitFont(10.5, NSFontWeightBold) : textFont(11.5, NSFontWeightSemibold);
    _padding = small ? 7.0 : 8.0;
    _radius = small ? kPillRadius : kButtonRadius;
    _style = style;
    _text = @"";
    _enabled = YES;
    return self;
}

- (void)setText:(NSString *)text {
    NSString *safe = text ?: @"";
    if ([_text isEqualToString:safe]) return;
    _text = [safe copy];
    [self setNeedsDisplay:YES];
}

- (void)setStyle:(ErhaiPillStyle)style {
    if (_style == style) return;
    _style = style;
    [self setNeedsDisplay:YES];
}

- (void)setBadgeDot:(BOOL)badgeDot {
    if (_badgeDot == badgeDot) return;
    _badgeDot = badgeDot;
    [self setNeedsDisplay:YES];
}

- (void)setEnabled:(BOOL)enabled {
    if (_enabled == enabled) return;
    _enabled = enabled;
    [self setNeedsDisplay:YES];
}

- (void)setSymbolName:(NSString *)symbolName {
    if (_symbolName == symbolName || [_symbolName isEqualToString:symbolName]) return;
    _symbolName = [symbolName copy];
    _symbol = symbolName ? symbolImage(symbolName, _font.pointSize - 0.5, NSFontWeightSemibold) : nil;
    [self setNeedsDisplay:YES];
}

- (CGFloat)symbolWidth { return _symbol ? _symbol.size.width + 4.0 : 0.0; }

- (CGFloat)fittedWidth {
    NSFont *f = _boldText ? digitFont(_font.pointSize, NSFontWeightBold) : _font;
    return ceil([_text sizeWithAttributes:@{ NSFontAttributeName: f }].width + [self symbolWidth] + 2.0 * _padding + 4.0);
}

- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    if (_tracking) [self removeTrackingArea:_tracking];
    if (!self.onAction) return;
    _tracking = [[NSTrackingArea alloc] initWithRect:NSZeroRect
                                             options:(NSTrackingMouseEnteredAndExited | NSTrackingActiveAlways | NSTrackingInVisibleRect)
                                               owner:self
                                            userInfo:nil];
    [self addTrackingArea:_tracking];
}

- (void)setOnAction:(void (^)(void))onAction {
    _onAction = [onAction copy];
    [self updateTrackingAreas];
}

- (void)mouseEntered:(NSEvent *)e { (void)e; _hovered = YES; [self setNeedsDisplay:YES]; }
- (void)mouseExited:(NSEvent *)e { (void)e; _hovered = NO; _pressed = NO; [self setNeedsDisplay:YES]; }
- (void)mouseDown:(NSEvent *)e {
    if (!_onAction || !_enabled) { [super mouseDown:e]; return; }
    _pressed = YES;
    [self setNeedsDisplay:YES];
}
- (void)mouseUp:(NSEvent *)e {
    if (!_onAction || !_enabled) { [super mouseUp:e]; return; }
    BOOL wasPressed = _pressed;
    _pressed = NO;
    _hovered = NSPointInRect([self convertPoint:e.locationInWindow fromView:nil], self.bounds);
    [self setNeedsDisplay:YES];
    if (wasPressed && _hovered) _onAction();
}

- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    CGFloat radius = (_style == ErhaiPillStyleGreenSoft || _style == ErhaiPillStyleBlueSoft ||
                      _style == ErhaiPillStyleAmberSoft || _style == ErhaiPillStyleRedSoft ||
                      _style == ErhaiPillStyleXHS) ? self.bounds.size.height * 0.5 : _radius;
    NSBezierPath *p = [NSBezierPath bezierPathWithRoundedRect:NSInsetRect(self.bounds, 0.5, 0.5)
                                                      xRadius:radius yRadius:radius];
    BOOL hi = _enabled && _onAction && (_hovered || _pressed);
    NSColor *fill = nil, *stroke = nil, *fg = [NSColor labelColor];
    switch (_style) {
        case ErhaiPillStyleCard:
            fill = cardFill(hi);
            stroke = hairlineColor();
            break;
        case ErhaiPillStyleAccentSolid:
            fill = [[NSColor controlAccentColor] colorWithAlphaComponent:(_pressed ? 0.80 : (hi ? 0.90 : 1.0))];
            fg = [NSColor whiteColor];
            break;
        case ErhaiPillStyleAccentSubtle:
            fill = softBlueBg();
            fg = softBlueFg();
            break;
        case ErhaiPillStyleGreenSoft:
            fill = softGreenBg();
            fg = softGreenFg();
            break;
        case ErhaiPillStyleBlueSoft:
            fill = softBlueBg();
            fg = softBlueFg();
            break;
        case ErhaiPillStyleAmberSoft:
            fill = softAmberBg();
            fg = softAmberFg();
            break;
        case ErhaiPillStyleRedSoft:
            fill = softRedBg();
            fg = softRedFg();
            break;
        case ErhaiPillStyleDarkActive:
            fill = dynamicColor([NSColor colorWithRed:0.11 green:0.14 blue:0.19 alpha:1.0],
                                [NSColor colorWithWhite:0.94 alpha:1.0]);
            fg = dynamicColor([NSColor whiteColor], [NSColor colorWithWhite:0.08 alpha:1.0]);
            break;
        case ErhaiPillStyleWhiteOnBanner:
            fill = [NSColor colorWithWhite:1.0 alpha:(_pressed ? 0.82 : (hi ? 0.94 : 1.0))];
            fg = _customFg ?: [NSColor colorWithRed:0.0 green:0.33 blue:0.68 alpha:1.0];
            break;
        case ErhaiPillStyleXHS:
            fill = xhsRed();
            fg = [NSColor whiteColor];
            break;
        case ErhaiPillStylePlain:
            fill = [[NSColor labelColor] colorWithAlphaComponent:(_pressed ? 0.14 : (hi ? 0.11 : 0.065))];
            break;
        case ErhaiPillStyleNeutral:
            fill = [[NSColor labelColor] colorWithAlphaComponent:(_pressed ? 0.14 : (hi ? 0.10 : 0.055))];
            break;
    }
    if (!_enabled) fg = [fg colorWithAlphaComponent:0.42];
    [fill setFill];
    [p fill];
    if (stroke) {
        p.lineWidth = 0.5;
        [stroke setStroke];
        [p stroke];
    }

    NSFont *drawFont = _boldText ? digitFont(_font.pointSize, NSFontWeightBold) : _font;
    NSMutableParagraphStyle *ps = [[NSMutableParagraphStyle alloc] init];
    ps.lineBreakMode = NSLineBreakByTruncatingTail;
    NSDictionary *attrs = @{ NSFontAttributeName: drawFont, NSForegroundColorAttributeName: fg,
                             NSParagraphStyleAttributeName: ps };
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

    if (_badgeDot) {
        [[NSColor systemBlueColor] setFill];
        [[NSBezierPath bezierPathWithOvalInRect:NSMakeRect(self.bounds.size.width - 10.0, 5.0, 6.0, 6.0)] fill];
    }
}
@end

#pragma mark - Banner View

@interface ErhaiAlertBannerView : NSView
@property (nonatomic, assign) BOOL warning;
@property (nonatomic, strong) NSTextField *titleField;
@property (nonatomic, strong) NSTextField *subField;
@property (nonatomic, strong) ErhaiPillView *actionBtn;
@end

@implementation ErhaiAlertBannerView
- (BOOL)isFlipped { return YES; }
- (instancetype)initWithFrame:(NSRect)frame {
    self = [super initWithFrame:frame];
    if (!self) return nil;
    _titleField = addLabel(self, textFont(12.0, NSFontWeightBold), [NSColor whiteColor], NSTextAlignmentLeft, NSZeroRect);
    _subField = addLabel(self, textFont(10.5, NSFontWeightRegular), [[NSColor whiteColor] colorWithAlphaComponent:0.92],
                         NSTextAlignmentLeft, NSZeroRect);
    _actionBtn = [[ErhaiPillView alloc] initWithSize:ErhaiPillButton style:ErhaiPillStyleWhiteOnBanner];
    [self addSubview:_actionBtn];
    return self;
}
- (void)layoutSubtree {
    CGFloat w = self.bounds.size.width;
    CGFloat btnW = MAX(68.0, _actionBtn.fittedWidth + 4.0);
    _actionBtn.frame = NSMakeRect(w - 10.0 - btnW, (self.bounds.size.height - 26.0) * 0.5, btnW, 26.0);
    _actionBtn.customFg = _warning
        ? [NSColor colorWithRed:0.57 green:0.25 blue:0.05 alpha:1.0]
        : [NSColor colorWithRed:0.0 green:0.33 blue:0.68 alpha:1.0];
    CGFloat textW = MAX(40.0, NSMinX(_actionBtn.frame) - 18.0);
    _titleField.frame = NSMakeRect(12.0, 9.0, textW, 16.0);
    _subField.frame = NSMakeRect(12.0, 26.0, textW, 14.0);
}
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSBezierPath *p = [NSBezierPath bezierPathWithRoundedRect:self.bounds xRadius:kCardRadius yRadius:kCardRadius];
    NSColor *start = _warning
        ? [NSColor colorWithRed:0.85 green:0.47 blue:0.02 alpha:1.0]
        : [NSColor colorWithRed:0.0 green:0.44 blue:0.89 alpha:1.0];
    NSColor *end = _warning
        ? [NSColor colorWithRed:0.96 green:0.62 blue:0.04 alpha:1.0]
        : [NSColor colorWithRed:0.17 green:0.56 blue:1.0 alpha:1.0];
    NSGradient *g = [[NSGradient alloc] initWithStartingColor:start endingColor:end];
    [g drawInBezierPath:p angle:35.0];
}
@end

#pragma mark - Quick Tile (2x2 Control Center)

@interface ErhaiQuickTileView : NSView
@property (nonatomic, assign) BOOL active;
@property (nonatomic, assign) BOOL enabled;
@property (nonatomic, strong) NSColor *activeColor;
@property (nonatomic, copy) NSString *symbolName;
@property (nonatomic, copy) NSString *titleText;
@property (nonatomic, copy) NSString *subText;
@property (nonatomic, copy, nullable) void (^onAction)(void);
@end

@implementation ErhaiQuickTileView {
    NSImageView *_icon;
    NSTextField *_title;
    NSTextField *_sub;
    NSTrackingArea *_tracking;
    BOOL _hovered;
    BOOL _pressed;
}
ERHAI_BUTTON_ACCESSIBILITY(_onAction, _enabled, _titleText, _onAction())
- (BOOL)isFlipped { return YES; }
- (instancetype)initWithFrame:(NSRect)frame {
    self = [super initWithFrame:frame];
    if (!self) return nil;
    _enabled = YES;
    _activeColor = [NSColor controlAccentColor];
    _icon = [[NSImageView alloc] initWithFrame:NSMakeRect(10.0, 9.0, 30.0, 30.0)];
    _icon.imageScaling = NSImageScaleProportionallyDown;
    [self addSubview:_icon];
    _title = addLabel(self, textFont(11.5, NSFontWeightSemibold), [NSColor labelColor], NSTextAlignmentLeft,
                      NSMakeRect(46.0, 10.0, frame.size.width - 54.0, 15.0));
    _sub = addLabel(self, textFont(10.0, NSFontWeightRegular), [NSColor secondaryLabelColor], NSTextAlignmentLeft,
                    NSMakeRect(46.0, 25.0, frame.size.width - 54.0, 14.0));
    return self;
}
- (void)setFrame:(NSRect)frame {
    [super setFrame:frame];
    _icon.frame = NSMakeRect(10.0, (frame.size.height - 30.0) * 0.5, 30.0, 30.0);
    CGFloat tx = 46.0, tw = MAX(20.0, frame.size.width - tx - 8.0);
    _title.frame = NSMakeRect(tx, 9.0, tw, 15.0);
    _sub.frame = NSMakeRect(tx, 24.0, tw, 14.0);
}
- (void)setSymbolName:(NSString *)symbolName {
    _symbolName = [symbolName copy];
    setSymbol(_icon, symbolName, 13.5);
    [self syncColors];
}
- (void)setTitleText:(NSString *)titleText { _titleText = [titleText copy]; setText(_title, titleText); }
- (void)setSubText:(NSString *)subText { _subText = [subText copy]; setText(_sub, subText); }
- (void)setActive:(BOOL)active { _active = active; [self syncColors]; [self setNeedsDisplay:YES]; }
- (void)setEnabled:(BOOL)enabled { _enabled = enabled; [self syncColors]; [self setNeedsDisplay:YES]; }
- (void)setActiveColor:(NSColor *)activeColor { _activeColor = activeColor; [self syncColors]; [self setNeedsDisplay:YES]; }
- (void)syncColors {
    _icon.contentTintColor = _active ? [NSColor whiteColor] : [self _labelColorOrDimmed:NO];
    _title.textColor = [self _labelColorOrDimmed:NO];
    _sub.textColor = [self _labelColorOrDimmed:YES];
}
- (NSColor *)_labelColorOrDimmed:(BOOL)secondary {
    NSColor *base = secondary ? [NSColor secondaryLabelColor] : [NSColor labelColor];
    return _enabled ? base : [base colorWithAlphaComponent:0.45];
}
- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    if (_tracking) [self removeTrackingArea:_tracking];
    _tracking = [[NSTrackingArea alloc] initWithRect:NSZeroRect
                                             options:(NSTrackingMouseEnteredAndExited | NSTrackingActiveAlways | NSTrackingInVisibleRect)
                                               owner:self
                                            userInfo:nil];
    [self addTrackingArea:_tracking];
}
- (void)mouseEntered:(NSEvent *)e { (void)e; _hovered = YES; [self setNeedsDisplay:YES]; }
- (void)mouseExited:(NSEvent *)e { (void)e; _hovered = NO; _pressed = NO; [self setNeedsDisplay:YES]; }
- (void)mouseDown:(NSEvent *)e {
    if (!_enabled || !_onAction) { [super mouseDown:e]; return; }
    _pressed = YES;
    [self setNeedsDisplay:YES];
}
- (void)mouseUp:(NSEvent *)e {
    if (!_enabled || !_onAction) { [super mouseUp:e]; return; }
    BOOL wasPressed = _pressed;
    _pressed = NO;
    _hovered = NSPointInRect([self convertPoint:e.locationInWindow fromView:nil], self.bounds);
    [self setNeedsDisplay:YES];
    if (wasPressed && _hovered) _onAction();
}
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSBezierPath *p = [NSBezierPath bezierPathWithRoundedRect:NSInsetRect(self.bounds, 0.5, 0.5)
                                                      xRadius:kCardRadius yRadius:kCardRadius];
    [cardFill(_enabled && (_hovered || _pressed)) setFill];
    [p fill];
    p.lineWidth = 0.5;
    [hairlineColor() setStroke];
    [p stroke];

    NSRect circleRect = NSMakeRect(10.0, (self.bounds.size.height - 30.0) * 0.5, 30.0, 30.0);
    NSColor *circleFill = _active ? _activeColor : trackColor();
    if (!_enabled) circleFill = [circleFill colorWithAlphaComponent:0.5];
    [circleFill setFill];
    [[NSBezierPath bezierPathWithOvalInRect:circleRect] fill];
}
@end

#pragma mark - Capsule Bar (with optional 80% marker tick)

@interface ErhaiCapsuleBarView : NSView
@property (nonatomic, strong) NSColor *barColor;
@property (nonatomic, assign) double markerFraction; // e.g. 0.80 when ChargeLimit is active
- (void)setPrimary:(double)primary;
@end

@implementation ErhaiCapsuleBarView {
    double _primary;
}
- (void)setBarColor:(NSColor *)barColor {
    if ([_barColor isEqual:barColor]) return;
    _barColor = barColor;
    [self setNeedsDisplay:YES];
}
- (void)setMarkerFraction:(double)markerFraction {
    if (_markerFraction == markerFraction) return;
    _markerFraction = markerFraction;
    [self setNeedsDisplay:YES];
}
- (void)setPrimary:(double)primary {
    primary = isfinite(primary) ? MAX(0.0, MIN(1.0, primary)) : 0.0;
    if (primary == _primary) return;
    _primary = primary;
    [self setNeedsDisplay:YES];
}
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSRect b = self.bounds;
    CGFloat r = b.size.height * 0.5;
    NSBezierPath *capsule = [NSBezierPath bezierPathWithRoundedRect:b xRadius:r yRadius:r];
    [trackColor() setFill];
    [capsule fill];
    if (_primary > 0.0) {
        [NSGraphicsContext saveGraphicsState];
        [capsule addClip];
        [_barColor setFill];
        CGFloat w = MAX((CGFloat)_primary * b.size.width, b.size.height);
        NSRectFillUsingOperation(NSMakeRect(0, 0, w, b.size.height), NSCompositingOperationSourceOver);
        [NSGraphicsContext restoreGraphicsState];
    }
    if (_markerFraction > 0.0 && _markerFraction < 1.0) {
        CGFloat mx = floor(b.size.width * (CGFloat)_markerFraction);
        [dynamicColor([NSColor colorWithWhite:0.0 alpha:0.55], [NSColor colorWithWhite:1.0 alpha:0.85]) setFill];
        NSRectFillUsingOperation(NSMakeRect(mx - 0.75, -1.5, 1.5, b.size.height + 3.0), NSCompositingOperationSourceOver);
    }
}
@end

#pragma mark - Brand Footer View

@interface ErhaiBrandFooterView : NSView
@property (nonatomic, copy, nullable) void (^onAction)(void);
@property (nonatomic, strong) NSTextField *chevronField;
@end

@implementation ErhaiBrandFooterView {
    NSTrackingArea *_tracking;
    BOOL _hovered;
    BOOL _pressed;
}
ERHAI_BUTTON_ACCESSIBILITY(_onAction, YES, L(@"cc.brand.name"), _onAction())
- (BOOL)isFlipped { return YES; }
- (instancetype)initWithFrame:(NSRect)frame {
    self = [super initWithFrame:frame];
    if (!self) return nil;
    ErhaiCircularImageView *ava = [[ErhaiCircularImageView alloc] initWithFrame:NSMakeRect(8.0, 6.0, 18.0, 18.0)];
    ava.circle = YES;
    ava.image = loadBundlePNG(@"xiaohongshu-avatar");
    [self addSubview:ava];

    ErhaiPillView *xhs = [[ErhaiPillView alloc] initWithSize:ErhaiPillSmall style:ErhaiPillStyleXHS];
    xhs.text = L(@"cc.brand.xhs");
    CGFloat xhsW = MAX(42.0, xhs.fittedWidth - 2.0);
    xhs.frame = NSMakeRect(32.0, 7.0, xhsW, 16.0);
    [self addSubview:xhs];

    NSTextField *name = addLabel(self, textFont(10.5, NSFontWeightMedium), [NSColor secondaryLabelColor],
                                 NSTextAlignmentLeft, NSMakeRect(NSMaxX(xhs.frame) + 6.0, 7.0, 128.0, 16.0));
    name.stringValue = L(@"cc.brand.name");

    _chevronField = addLabel(self, textFont(10.0, NSFontWeightSemibold), [NSColor tertiaryLabelColor],
                             NSTextAlignmentRight, NSMakeRect(frame.size.width - 20.0, 7.0, 12.0, 16.0));
    _chevronField.stringValue = @"▴";

    NSTextField *copy = addLabel(self, textFont(10.5, NSFontWeightBold), [NSColor labelColor],
                                 NSTextAlignmentRight, NSMakeRect(frame.size.width - 104.0, 7.0, 82.0, 16.0));
    copy.stringValue = @"© lenzhang";
    return self;
}
- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    if (_tracking) [self removeTrackingArea:_tracking];
    _tracking = [[NSTrackingArea alloc] initWithRect:NSZeroRect
                                             options:(NSTrackingMouseEnteredAndExited | NSTrackingActiveAlways | NSTrackingInVisibleRect)
                                               owner:self
                                            userInfo:nil];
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
    if (wasPressed && _hovered && self.onAction) self.onAction();
}
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSBezierPath *p = [NSBezierPath bezierPathWithRoundedRect:NSInsetRect(self.bounds, 0.5, 0.5)
                                                      xRadius:10.0 yRadius:10.0];
    [dynamicColor([NSColor colorWithWhite:1.0 alpha:(_hovered || _pressed ? 0.88 : 0.52)],
                  [NSColor colorWithWhite:1.0 alpha:(_hovered || _pressed ? 0.11 : 0.055)]) setFill];
    [p fill];
    p.lineWidth = 0.5;
    [hairlineColor() setStroke];
    [p stroke];
}
@end

#pragma mark - Popover Controller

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
    PianoLiveState *_piano;

    NSArray<ErhaiBootTarget *> *_bootTargets;
    NSString *_pendingText;
    ErhaiUpdateState _updateState;
    NSString *_latestVersion;
    BOOL _toolUpdateAvailable;
    BOOL _diagCopied;
    BOOL _metalCopied;
    BOOL _inferCopied;
    ErhaiDrawerMode _drawer;

    ErhaiCpuSample _lastCpu;
    ErhaiMemSample _lastMem;
    ErhaiNetSample _lastNet;
    ErhaiPanelDetails _lastDetails;
    ErhaiPowerSample _lastPower;
    NSProcessInfoThermalState _lastThermal;

    NSVisualEffectView *_effectView;
    ErhaiFlippedView *_container;
    NSScrollView *_scroll;
    ErhaiFlippedView *_document;
    CGFloat _availableHeight;

    // Header
    ErhaiFlippedView *_headerRow;
    NSTextField *_titleLabel;
    NSTextField *_subtitleLabel;
    ErhaiPillView *_versionPill;
    ErhaiCircleIconButton *_moreBtn;

    // Dashboard
    ErhaiFlippedView *_dashboardGroup;
    ErhaiAlertBannerView *_alertBanner;
    ErhaiFlippedView *_controlCenterBox;

    // 2x2 quick control tiles + conditional torch brightness bar
    ErhaiFlippedView *_tileGrid;
    ErhaiQuickTileView *_rotateTile;
    ErhaiQuickTileView *_limitTile;
    ErhaiQuickTileView *_torchTile;
    ErhaiQuickTileView *_awakeTile;
    ErhaiFlippedView *_torchBar;
    ErhaiPillView *_torchLowBtn;
    ErhaiPillView *_torchMedBtn;
    ErhaiPillView *_torchHighBtn;

    // Card 1: Power & Battery
    ErhaiBentoCardView *_powerCard;
    NSImageView *_powerSymbolView;
    NSTextField *_powerTitleLabel;
    ErhaiPillView *_powerWattBadge;
    NSTextField *_powerPctLabel;
    ErhaiCapsuleBarView *_powerBarView;
    NSTextField *_powerStatusLabel;

    // Card 2: Performance & Thermal
    ErhaiBentoCardView *_perfCard;
    NSImageView *_perfSymbolView;
    NSTextField *_perfTitleLabel;
    ErhaiPillView *_thermalPill;
    NSTextField *_perfCpuLabel;
    NSTextField *_perfGpuLabel;
    NSTextField *_perfDisplayLabel;

    // Card 3: Cover & Power Button (integrated tablet policy controls)
    ErhaiBentoCardView *_tabletPolicyCard;
    NSImageView *_policySymbolView;
    NSTextField *_policyTitleLabel;
    ErhaiPillView *_policyBadgePill;
    NSTextField *_lidTitleLabel;
    ErhaiPillView *_lidSleepBtn;
    ErhaiPillView *_lidScreenOffBtn;
    NSTextField *_lidDescLabel;
    NSTextField *_keyTitleLabel;
    ErhaiPillView *_keyLockBtn;
    ErhaiPillView *_keySleepBtn;
    NSTextField *_keyDescLabel;
    ErhaiPillView *_lockPrefsBtn;
    NSTextField *_brightTitleLabel;
    ErhaiPillView *_brightAutoBtn;
    ErhaiPillView *_brightManualBtn;

    // Boot & Online Upgrade strip
    ErhaiBentoCardView *_switchCard;
    NSTextField *_bootTitleLabel;
    NSTextField *_bootHintLabel;
    ErhaiFlippedView *_pendingBanner;
    NSTextField *_pendingLabel;
    ErhaiPillView *_pendingCancelPill;
    ErhaiPillView *_bootHyperBtn;
    ErhaiPillView *_bootUbuntuBtn;
    ErhaiPillView *_bootMacBtn;
    ErhaiPillView *_bootFastbootBtn;
    ErhaiPillView *_bootUpgradeBtn;

    // Legacy hosted slots (nil in production Piano Monitor; kept for panel_events.m contract)
    ErhaiBentoCardView *_actionsCard;

    // Drawer toggles (default both collapsed)
    ErhaiFlippedView *_drawerToggleRow;
    ErhaiPillView *_packsToggleBtn;
    ErhaiPillView *_telemetryToggleBtn;

    // Drawer 1: Updates & Packs
    ErhaiBentoCardView *_packsDrawer;
    NSTextField *_sysPackTitle;
    NSTextField *_sysPackSub;
    ErhaiPillView *_sysPackBtn;
    NSTextField *_metalPackTitle;
    NSTextField *_metalPackSub;
    ErhaiPillView *_metalPackBtn;
    NSTextField *_inferPackTitle;
    NSTextField *_inferPackSub;
    ErhaiPillView *_inferPackBtn;

    // Drawer 2: Pro Telemetry
    ErhaiBentoCardView *_telemetryDrawer;
    NSMutableArray<NSTextField *> *_geekKeys;
    NSMutableArray<NSTextField *> *_geekVals;
    NSTextField *_policyField;
    ErhaiBentoCardView *_historyCard;
    ErhaiPillView *_copyDiagBtn;

    // Drawer 3: Brand & Copyright
    ErhaiBentoCardView *_aboutDrawer;
    ErhaiBrandFooterView *_brandFooter;

    // Customize Mode (opened from gear menu)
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
    _piano = [PianoLiveState new];
    _drawer = store.prefs.flags[ErhaiFlagExpandByDefault] ? ErhaiDrawerTelemetry : ErhaiDrawerNone;
    _expanded = (_drawer == ErhaiDrawerTelemetry);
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
    [self refreshQuickTiles];
    [self refreshTabletPolicyCard];
    [self refreshPacksDrawer];
    [self updateControls];

    self.view = _effectView;
    [self relayout];
}

#pragma mark - Control Lookup

- (nullable ErhaiControl *)controlWithID:(NSString *)identifier {
    for (ErhaiControl *c in _model.controls) {
        if ([c.identifier isEqualToString:identifier]) return c;
    }
    return nil;
}

#pragma mark - Building

- (void)buildHeader {
    _headerRow = [[ErhaiFlippedView alloc] initWithFrame:NSMakeRect(kPadX, kHeaderTop, kInnerWidth, 38.0)];
    [_container addSubview:_headerRow];
    [_headerRow addSubview:[[ErhaiSquircleIconView alloc] initWithFrame:NSMakeRect(0, 2.0, 34.0, 34.0)
                                                             symbolName:_model.deviceSymbol ?: @"ipad.landscape"]];

    _titleLabel = addLabel(_headerRow, textFont(13.5, NSFontWeightSemibold), [NSColor labelColor],
                           NSTextAlignmentLeft, NSZeroRect);
    _titleLabel.stringValue = @"Piano Monitor";

    _subtitleLabel = addLabel(_headerRow, textFont(11.0, NSFontWeightRegular), [NSColor secondaryLabelColor],
                              NSTextAlignmentLeft, NSZeroRect);
    _subtitleLabel.stringValue = L(@"cc.subtitle");

    __weak typeof(self) weakSelf = self;
    _versionPill = [[ErhaiPillView alloc] initWithSize:ErhaiPillSmall style:ErhaiPillStyleGreenSoft];
    _versionPill.hidden = _model.platformVersion == nil;
    _versionPill.accessibilityIdentifier = @"panel.version";
    _versionPill.onAction = ^{
        [weakSelf toggleDrawer:ErhaiDrawerPacks];
    };
    [_headerRow addSubview:_versionPill];

    _moreBtn = [[ErhaiCircleIconButton alloc] initWithFrame:NSMakeRect(kInnerWidth - 26.0, 6.0, 26.0, 26.0)
                                                 symbolName:@"gearshape"
                                                  pointSize:13.0];
    _moreBtn.toolTip = L(@"header.more.tip");
    _moreBtn.accessibilityIdentifier = @"panel.more";
    _moreBtn.onAction = ^(NSView *sender) { [weakSelf.delegate popoverRequestShowMoreMenuFromView:sender]; };
    [_headerRow addSubview:_moreBtn];
}

- (void)layoutHeader {
    CGFloat moreX = NSMinX(_moreBtn.frame);
    CGFloat pillW = _versionPill.hidden ? 0.0 : MIN(_versionPill.fittedWidth, 160.0);
    if (!_versionPill.hidden) {
        _versionPill.frame = NSMakeRect(moreX - 6.0 - pillW, 10.0, pillW, 18.0);
    }
    CGFloat textMaxW = MAX(40.0, (_versionPill.hidden ? moreX : NSMinX(_versionPill.frame)) - 44.0 - 6.0);
    _titleLabel.frame = NSMakeRect(44.0, 1.0, textMaxW, 18.0);
    _subtitleLabel.frame = NSMakeRect(44.0, 20.0, textMaxW, 15.0);
}

- (void)buildDashboard {
    _dashboardGroup = [[ErhaiFlippedView alloc] initWithFrame:NSZeroRect];
    [_document addSubview:_dashboardGroup];
    __weak typeof(self) weakSelf = self;

    // Conditional update / warning banner
    _alertBanner = [[ErhaiAlertBannerView alloc] initWithFrame:NSMakeRect(0, 0, kInnerWidth, 48.0)];
    _alertBanner.hidden = YES;
    _alertBanner.actionBtn.accessibilityIdentifier = @"panel.alert";
    _alertBanner.actionBtn.onAction = ^{
        ErhaiStatusPopoverController *s = weakSelf;
        if (!s) return;
        if (s->_alertBanner.warning) {
            [s toggleDrawer:ErhaiDrawerTelemetry];
        } else if ([s.delegate respondsToSelector:@selector(popoverRequestMaintUpgrade)]) {
            [s.delegate popoverRequestMaintUpgrade];
        } else {
            [s.delegate popoverRequestShowChangelog];
        }
    };
    [_dashboardGroup addSubview:_alertBanner];

    // Unified macOS 27 Liquid Glass quick-control grid (hosted SwiftUI view from PianoServices)
    _controlCenterBox = [[ErhaiFlippedView alloc] initWithFrame:NSZeroRect];
    if (_controlCenterView) [_controlCenterBox addSubview:_controlCenterView];
    [_dashboardGroup addSubview:_controlCenterBox];

    // 2x2 quick control tiles (legacy fallback when _controlCenterView is nil in bare Objective-C tests)
    _tileGrid = [[ErhaiFlippedView alloc] initWithFrame:NSZeroRect];
    [_dashboardGroup addSubview:_tileGrid];

    _rotateTile = [[ErhaiQuickTileView alloc] initWithFrame:NSMakeRect(0, 0, kTileWidth, kTileHeightCC)];
    _rotateTile.symbolName = @"rotate.right";
    _rotateTile.titleText = L(@"cc.tile.rotate");
    _rotateTile.activeColor = [NSColor systemBlueColor];
    _rotateTile.accessibilityIdentifier = @"legacy.rotate";
    _rotateTile.onAction = ^{
        [[weakSelf controlWithID:@"auto-rotate"] toggle];
        [weakSelf refreshQuickTiles];
    };
    [_tileGrid addSubview:_rotateTile];

    _limitTile = [[ErhaiQuickTileView alloc] initWithFrame:NSMakeRect(kTileWidth + kGap, 0, kTileWidth, kTileHeightCC)];
    _limitTile.symbolName = @"shield.checkered";
    _limitTile.titleText = L(@"cc.tile.limit");
    _limitTile.activeColor = [NSColor systemGreenColor];
    _limitTile.accessibilityIdentifier = @"legacy.limit";
    _limitTile.onAction = ^{
        ErhaiStatusPopoverController *s = weakSelf;
        if (!s || !s->_piano.chargeLimitAvailable) return;
        BOOL nextOn = !s->_piano.chargeLimitOn;
        s->_piano.chargeLimitOn = nextOn;
        [s refreshQuickTiles];
        if ([s.delegate respondsToSelector:@selector(popoverRequestToggleChargeLimit:)]) {
            [s.delegate popoverRequestToggleChargeLimit:nextOn];
        }
    };
    [_tileGrid addSubview:_limitTile];

    _torchTile = [[ErhaiQuickTileView alloc] initWithFrame:NSMakeRect(0, kTileHeightCC + kGap, kTileWidth, kTileHeightCC)];
    _torchTile.symbolName = @"flashlight.off.fill";
    _torchTile.titleText = L(@"cc.tile.torch");
    _torchTile.activeColor = [NSColor systemOrangeColor];
    _torchTile.accessibilityIdentifier = @"legacy.torch";
    _torchTile.onAction = ^{
        ErhaiStatusPopoverController *s = weakSelf;
        if (!s || !s->_piano.torchAvailable) return;
        int cur = s->_piano.torchLevelMa;
        int next = 0;
        if (cur <= 0) next = 100;
        else if (cur < 200) next = 200;
        else if (cur < 400) next = 400;
        else next = 0;
        [s applyTorchLevel:next];
    };
    [_tileGrid addSubview:_torchTile];

    _awakeTile = [[ErhaiQuickTileView alloc] initWithFrame:NSMakeRect(kTileWidth + kGap, kTileHeightCC + kGap, kTileWidth, kTileHeightCC)];
    _awakeTile.symbolName = @"cup.and.saucer";
    _awakeTile.titleText = L(@"cc.tile.awake");
    _awakeTile.activeColor = [NSColor systemBlueColor];
    _awakeTile.accessibilityIdentifier = @"legacy.awake";
    _awakeTile.onAction = ^{
        [[weakSelf controlWithID:@"keep-awake"] toggle];
        [weakSelf refreshQuickTiles];
    };
    [_tileGrid addSubview:_awakeTile];

    // Inline 3-step brightness selector shown while flashlight is ON
    _torchBar = [[ErhaiFlippedView alloc] initWithFrame:NSMakeRect(0, 0, kInnerWidth, kTorchBarHeight)];
    CGFloat tbW = floor((kInnerWidth - 2 * 6.0) / 3.0);
    _torchLowBtn = [[ErhaiPillView alloc] initWithSize:ErhaiPillSmall style:ErhaiPillStylePlain];
    _torchLowBtn.text = L(@"cc.torch.low");
    _torchLowBtn.frame = NSMakeRect(0, 0, tbW, kTorchBarHeight);
    _torchLowBtn.accessibilityIdentifier = @"legacy.torchLow";
    _torchLowBtn.onAction = ^{ [weakSelf applyTorchLevel:100]; };
    [_torchBar addSubview:_torchLowBtn];

    _torchMedBtn = [[ErhaiPillView alloc] initWithSize:ErhaiPillSmall style:ErhaiPillStylePlain];
    _torchMedBtn.text = L(@"cc.torch.med");
    _torchMedBtn.frame = NSMakeRect(tbW + 6.0, 0, tbW, kTorchBarHeight);
    _torchMedBtn.accessibilityIdentifier = @"legacy.torchMedium";
    _torchMedBtn.onAction = ^{ [weakSelf applyTorchLevel:200]; };
    [_torchBar addSubview:_torchMedBtn];

    _torchHighBtn = [[ErhaiPillView alloc] initWithSize:ErhaiPillSmall style:ErhaiPillStylePlain];
    _torchHighBtn.text = L(@"cc.torch.high");
    _torchHighBtn.frame = NSMakeRect(2 * (tbW + 6.0), 0, kInnerWidth - 2 * (tbW + 6.0), kTorchBarHeight);
    _torchHighBtn.accessibilityIdentifier = @"legacy.torchHigh";
    _torchHighBtn.onAction = ^{ [weakSelf applyTorchLevel:400]; };
    [_torchBar addSubview:_torchHighBtn];
    [_dashboardGroup addSubview:_torchBar];

    // Card 1: Power & Battery
    _powerCard = [[ErhaiBentoCardView alloc] initWithFrame:NSZeroRect];
    _powerCard.accessibilityIdentifier = @"panel.power";
    _powerCard.accessibilityLabel = L(@"cc.power.title");
    _powerCard.onClick = ^{ [weakSelf toggleDrawer:ErhaiDrawerTelemetry]; };
    _powerSymbolView = makeSymbolView(@"battery.100percent", 12.5, [NSColor systemGreenColor]);
    _powerSymbolView.frame = NSMakeRect(kInset, 10.0, 16.0, 16.0);
    [_powerCard addSubview:_powerSymbolView];
    _powerTitleLabel = addLabel(_powerCard, textFont(11.0, NSFontWeightSemibold), [NSColor secondaryLabelColor],
                                NSTextAlignmentLeft, NSMakeRect(32.0, 10.0, 140.0, 16.0));
    _powerTitleLabel.stringValue = L(@"cc.power.title");
    _powerWattBadge = [[ErhaiPillView alloc] initWithSize:ErhaiPillSmall style:ErhaiPillStyleBlueSoft];
    _powerWattBadge.boldText = YES;
    [_powerCard addSubview:_powerWattBadge];
    _powerPctLabel = addLabel(_powerCard, digitFont(22.0, NSFontWeightBold), [NSColor labelColor],
                              NSTextAlignmentLeft, NSMakeRect(kInset, 30.0, 66.0, 26.0));
    _powerBarView = [[ErhaiCapsuleBarView alloc] initWithFrame:NSMakeRect(kInset + 72.0, 40.0, kInnerWidth - 2 * kInset - 72.0, 7.0)];
    _powerBarView.barColor = [NSColor systemGreenColor];
    [_powerCard addSubview:_powerBarView];
    _powerStatusLabel = addLabel(_powerCard, textFont(10.5, NSFontWeightRegular), [NSColor secondaryLabelColor],
                                 NSTextAlignmentLeft, NSMakeRect(kInset, 58.0, kInnerWidth - 2 * kInset, 15.0));
    [_dashboardGroup addSubview:_powerCard];

    // Card 2: Performance & Thermal
    _perfCard = [[ErhaiBentoCardView alloc] initWithFrame:NSZeroRect];
    _perfCard.accessibilityIdentifier = @"panel.performance";
    _perfCard.accessibilityLabel = L(@"cc.perf.title");
    _perfCard.onClick = ^{ [weakSelf toggleDrawer:ErhaiDrawerTelemetry]; };
    _perfSymbolView = makeSymbolView(@"cpu", 12.5, [NSColor controlAccentColor]);
    _perfSymbolView.frame = NSMakeRect(kInset, 10.0, 16.0, 16.0);
    [_perfCard addSubview:_perfSymbolView];
    _perfTitleLabel = addLabel(_perfCard, textFont(11.0, NSFontWeightSemibold), [NSColor secondaryLabelColor],
                               NSTextAlignmentLeft, NSMakeRect(32.0, 10.0, 130.0, 16.0));
    _perfTitleLabel.stringValue = L(@"cc.perf.title");
    _thermalPill = [[ErhaiPillView alloc] initWithSize:ErhaiPillSmall style:ErhaiPillStyleGreenSoft];
    [_perfCard addSubview:_thermalPill];
    CGFloat colW = floor((kInnerWidth - 2 * kInset - 12.0) / 3.0);
    _perfCpuLabel = addLabel(_perfCard, digitFont(10.5, NSFontWeightSemibold), [NSColor labelColor],
                             NSTextAlignmentLeft, NSMakeRect(kInset, 34.0, colW + 18.0, 16.0));
    _perfGpuLabel = addLabel(_perfCard, digitFont(10.5, NSFontWeightSemibold), [NSColor labelColor],
                             NSTextAlignmentCenter, NSMakeRect(kInset + colW + 16.0, 34.0, colW - 8.0, 16.0));
    _perfDisplayLabel = addLabel(_perfCard, digitFont(10.5, NSFontWeightSemibold), [NSColor labelColor],
                                 NSTextAlignmentRight, NSMakeRect(kInnerWidth - kInset - colW + 4.0, 34.0, colW - 4.0, 16.0));
    [_dashboardGroup addSubview:_perfCard];

    // Card 3: Cover & Power Button (integrated tablet scenario settings)
    [self buildTabletPolicyCard];

    // Next Boot strip: HyperOS | Ubuntu | Install & Update
    _switchCard = [[ErhaiBentoCardView alloc] initWithFrame:NSZeroRect];
    _bootTitleLabel = addLabel(_switchCard, textFont(10.5, NSFontWeightSemibold), [NSColor secondaryLabelColor],
                               NSTextAlignmentLeft, NSMakeRect(kInset, 8.0, 110.0, 14.0));
    _bootTitleLabel.stringValue = L(@"cc.boot.title");
    _bootHintLabel = addLabel(_switchCard, captionFont(), [NSColor tertiaryLabelColor],
                              NSTextAlignmentRight, NSMakeRect(128.0, 8.0, kInnerWidth - kInset - 128.0, 14.0));

    _pendingBanner = [[ErhaiFlippedView alloc] initWithFrame:NSMakeRect(kInset, 24.0, kInnerWidth - 2 * kInset, 22.0)];
    _pendingLabel = addLabel(_pendingBanner, textFont(10.5, NSFontWeightSemibold), softBlueFg(), NSTextAlignmentLeft, NSZeroRect);
    _pendingCancelPill = [[ErhaiPillView alloc] initWithSize:ErhaiPillSmall style:ErhaiPillStyleBlueSoft];
    _pendingCancelPill.text = L(@"panel.switch.cancel");
    _pendingCancelPill.accessibilityIdentifier = @"panel.boot.cancelPending";
    _pendingCancelPill.onAction = ^{ [weakSelf.delegate popoverRequestCancelPendingBoot]; };
    [_pendingBanner addSubview:_pendingCancelPill];
    _pendingBanner.hidden = YES;
    [_switchCard addSubview:_pendingBanner];

    _bootHyperBtn = [[ErhaiPillView alloc] initWithSize:ErhaiPillButton style:ErhaiPillStyleNeutral];
    _bootHyperBtn.text = L(@"cc.boot.hyperos");
    _bootHyperBtn.accessibilityIdentifier = @"panel.boot.android";
    _bootHyperBtn.onAction = ^{ [weakSelf triggerBootID:@"android"]; };
    [_switchCard addSubview:_bootHyperBtn];

    _bootUbuntuBtn = [[ErhaiPillView alloc] initWithSize:ErhaiPillButton style:ErhaiPillStyleNeutral];
    _bootUbuntuBtn.text = L(@"cc.boot.ubuntu");
    _bootUbuntuBtn.accessibilityIdentifier = @"panel.boot.ubuntu";
    _bootUbuntuBtn.onAction = ^{ [weakSelf triggerBootID:@"ubuntu"]; };
    [_switchCard addSubview:_bootUbuntuBtn];

    _bootMacBtn = [[ErhaiPillView alloc] initWithSize:ErhaiPillButton style:ErhaiPillStyleNeutral];
    _bootMacBtn.text = L(@"cc.boot.macos");
    _bootMacBtn.accessibilityIdentifier = @"panel.boot.macos";
    _bootMacBtn.onAction = ^{ [weakSelf triggerBootID:@"macos"]; };
    [_switchCard addSubview:_bootMacBtn];

    _bootFastbootBtn = [[ErhaiPillView alloc] initWithSize:ErhaiPillButton style:ErhaiPillStyleNeutral];
    _bootFastbootBtn.text = L(@"cc.boot.fastboot");
    _bootFastbootBtn.accessibilityIdentifier = @"panel.boot.fastboot";
    _bootFastbootBtn.onAction = ^{ [weakSelf triggerBootID:@"fastboot"]; };
    [_switchCard addSubview:_bootFastbootBtn];

    _bootUpgradeBtn = [[ErhaiPillView alloc] initWithSize:ErhaiPillButton style:ErhaiPillStyleAccentSubtle];
    _bootUpgradeBtn.symbolName = @"icloud.and.arrow.down";
    _bootUpgradeBtn.text = L(@"cc.boot.upgrade");
    _bootUpgradeBtn.accessibilityIdentifier = @"panel.upgrade";
    _bootUpgradeBtn.onAction = ^{
        ErhaiStatusPopoverController *s = weakSelf;
        if (!s) return;
        if ([s.delegate respondsToSelector:@selector(popoverRequestMaintUpgrade)]) {
            [s.delegate popoverRequestMaintUpgrade];
        }
    };
    [_switchCard addSubview:_bootUpgradeBtn];
    [_dashboardGroup addSubview:_switchCard];

    // Optional legacy actions slot (hidden when nil)
    _actionsCard = [[ErhaiBentoCardView alloc] initWithFrame:NSZeroRect];
    if (_actionsView) [_actionsCard addSubview:_actionsView];
    [_dashboardGroup addSubview:_actionsCard];

    // Drawer toggle row (2 buttons side-by-side, default both collapsed)
    _drawerToggleRow = [[ErhaiFlippedView alloc] initWithFrame:NSMakeRect(0, 0, kInnerWidth, kDrawerToggleHeight)];
    CGFloat half = floor((kInnerWidth - kGap) / 2.0);
    _packsToggleBtn = [[ErhaiPillView alloc] initWithSize:ErhaiPillButton style:ErhaiPillStyleCard];
    _packsToggleBtn.text = L(@"cc.drawer.packs");
    _packsToggleBtn.symbolName = @"shippingbox";
    _packsToggleBtn.frame = NSMakeRect(0, 0, half, kDrawerToggleHeight);
    _packsToggleBtn.accessibilityIdentifier = @"panel.packs";
    _packsToggleBtn.onAction = ^{ [weakSelf toggleDrawer:ErhaiDrawerPacks]; };
    [_drawerToggleRow addSubview:_packsToggleBtn];

    _telemetryToggleBtn = [[ErhaiPillView alloc] initWithSize:ErhaiPillButton style:ErhaiPillStyleCard];
    _telemetryToggleBtn.text = L(@"cc.drawer.telemetry");
    _telemetryToggleBtn.symbolName = @"waveform.path.ecg";
    _telemetryToggleBtn.frame = NSMakeRect(half + kGap, 0, kInnerWidth - half - kGap, kDrawerToggleHeight);
    _telemetryToggleBtn.accessibilityIdentifier = @"panel.telemetry";
    _telemetryToggleBtn.onAction = ^{ [weakSelf toggleDrawer:ErhaiDrawerTelemetry]; };
    [_drawerToggleRow addSubview:_telemetryToggleBtn];
    [_dashboardGroup addSubview:_drawerToggleRow];

    [self buildPacksDrawer];
    [self buildTelemetryDrawer];
    [self buildBrandSection];
}

- (void)buildTabletPolicyCard {
    __weak typeof(self) weakSelf = self;
    _tabletPolicyCard = [[ErhaiBentoCardView alloc] initWithFrame:NSZeroRect];
    _policySymbolView = makeSymbolView(@"keyboard", 12.5, [NSColor controlAccentColor]);
    _policySymbolView.frame = NSMakeRect(kInset, 10.0, 16.0, 16.0);
    [_tabletPolicyCard addSubview:_policySymbolView];

    _policyTitleLabel = addLabel(_tabletPolicyCard, textFont(11.0, NSFontWeightSemibold), [NSColor secondaryLabelColor],
                                 NSTextAlignmentLeft, NSMakeRect(32.0, 10.0, 150.0, 16.0));
    _policyTitleLabel.stringValue = L(@"cc.policy.title");

    _policyBadgePill = [[ErhaiPillView alloc] initWithSize:ErhaiPillSmall style:ErhaiPillStyleGreenSoft];
    [_tabletPolicyCard addSubview:_policyBadgePill];

    CGFloat contentW = kInnerWidth - 2 * kInset;
    CGFloat segX = 104.0;
    CGFloat segW = floor((kInnerWidth - kInset - segX - 6.0) / 2.0);
    CGFloat seg2W = kInnerWidth - kInset - segX - segW - 6.0;

    // Row 1: Cover close action on battery (Clamshell on AC + external display stays automatic)
    _lidTitleLabel = addLabel(_tabletPolicyCard, textFont(11.5, NSFontWeightMedium), [NSColor labelColor],
                              NSTextAlignmentLeft, NSMakeRect(kInset, 36.0, segX - kInset - 4.0, 16.0));
    _lidTitleLabel.stringValue = L(@"cc.policy.lid");

    _lidSleepBtn = [[ErhaiPillView alloc] initWithSize:ErhaiPillSmall style:ErhaiPillStyleAccentSolid];
    _lidSleepBtn.symbolName = @"moon.zzz.fill";
    _lidSleepBtn.text = L(@"cc.policy.lidSleep");
    _lidSleepBtn.frame = NSMakeRect(segX, 32.0, segW, 24.0);
    _lidSleepBtn.accessibilityIdentifier = @"panel.lid.sleep";
    _lidSleepBtn.onAction = ^{ [weakSelf selectLidSleepOnBattery:YES]; };
    [_tabletPolicyCard addSubview:_lidSleepBtn];

    _lidScreenOffBtn = [[ErhaiPillView alloc] initWithSize:ErhaiPillSmall style:ErhaiPillStyleNeutral];
    _lidScreenOffBtn.symbolName = @"display";
    _lidScreenOffBtn.text = L(@"cc.policy.lidScreenOff");
    _lidScreenOffBtn.frame = NSMakeRect(segX + segW + 6.0, 32.0, seg2W, 24.0);
    _lidScreenOffBtn.accessibilityIdentifier = @"panel.lid.displayOff";
    _lidScreenOffBtn.onAction = ^{ [weakSelf selectLidSleepOnBattery:NO]; };
    [_tabletPolicyCard addSubview:_lidScreenOffBtn];

    _lidDescLabel = addLabel(_tabletPolicyCard, captionFont(), [NSColor secondaryLabelColor],
                             NSTextAlignmentLeft, NSMakeRect(kInset, 59.0, contentW, 14.0));

    [_tabletPolicyCard addSubview:[[ErhaiHairlineView alloc] initWithFrame:NSMakeRect(kInset, 78.0, contentW, 1.0)]];

    // Row 2: Power key short press (screen off & lock with 3s wake anti-mistouch vs immediate sleep)
    _keyTitleLabel = addLabel(_tabletPolicyCard, textFont(11.5, NSFontWeightMedium), [NSColor labelColor],
                              NSTextAlignmentLeft, NSMakeRect(kInset, 88.0, segX - kInset - 4.0, 16.0));
    _keyTitleLabel.stringValue = L(@"cc.policy.powerKey");

    _keyLockBtn = [[ErhaiPillView alloc] initWithSize:ErhaiPillSmall style:ErhaiPillStyleAccentSolid];
    _keyLockBtn.symbolName = @"lock.fill";
    _keyLockBtn.text = L(@"cc.policy.keyLock");
    _keyLockBtn.frame = NSMakeRect(segX, 84.0, segW, 24.0);
    _keyLockBtn.accessibilityIdentifier = @"panel.key.displayOff";
    _keyLockBtn.onAction = ^{ [weakSelf selectPowerKeyDisplayOff:YES]; };
    [_tabletPolicyCard addSubview:_keyLockBtn];

    _keySleepBtn = [[ErhaiPillView alloc] initWithSize:ErhaiPillSmall style:ErhaiPillStyleNeutral];
    _keySleepBtn.symbolName = @"moon.fill";
    _keySleepBtn.text = L(@"cc.policy.keySleep");
    _keySleepBtn.frame = NSMakeRect(segX + segW + 6.0, 84.0, seg2W, 24.0);
    _keySleepBtn.accessibilityIdentifier = @"panel.key.sleep";
    _keySleepBtn.onAction = ^{ [weakSelf selectPowerKeyDisplayOff:NO]; };
    [_tabletPolicyCard addSubview:_keySleepBtn];

    _keyDescLabel = addLabel(_tabletPolicyCard, captionFont(), [NSColor secondaryLabelColor],
                             NSTextAlignmentLeft, NSMakeRect(kInset, 111.0, contentW - 70.0, 14.0));

    _lockPrefsBtn = [[ErhaiPillView alloc] initWithSize:ErhaiPillSmall style:ErhaiPillStyleBlueSoft];
    _lockPrefsBtn.text = L(@"cc.policy.lockPrefs");
    _lockPrefsBtn.accessibilityIdentifier = @"panel.lockSettings";
    _lockPrefsBtn.onAction = ^{
        ErhaiStatusPopoverController *s = weakSelf;
        if (!s) return;
        if ([s.delegate respondsToSelector:@selector(popoverRequestOpenLockScreenSettings)]) {
            [s.delegate popoverRequestOpenLockScreenSettings];
        }
    };
    [_tabletPolicyCard addSubview:_lockPrefsBtn];

    [_tabletPolicyCard addSubview:[[ErhaiHairlineView alloc] initWithFrame:NSMakeRect(kInset, 130.0, contentW, 1.0)]];

    // Row 3: Ambient light automatic brightness (replaces standalone PianoTabletSettings brightness group)
    _brightTitleLabel = addLabel(_tabletPolicyCard, textFont(11.5, NSFontWeightMedium), [NSColor labelColor],
                                 NSTextAlignmentLeft, NSMakeRect(kInset, 140.0, segX - kInset - 4.0, 16.0));
    _brightTitleLabel.stringValue = L(@"cc.policy.brightness");

    _brightAutoBtn = [[ErhaiPillView alloc] initWithSize:ErhaiPillSmall style:ErhaiPillStyleAccentSolid];
    _brightAutoBtn.symbolName = @"sun.max.fill";
    _brightAutoBtn.text = L(@"cc.policy.brightAuto");
    _brightAutoBtn.frame = NSMakeRect(segX, 136.0, segW, 24.0);
    _brightAutoBtn.accessibilityIdentifier = @"panel.brightness.auto";
    _brightAutoBtn.onAction = ^{ [weakSelf selectAutoBrightness:YES]; };
    [_tabletPolicyCard addSubview:_brightAutoBtn];

    _brightManualBtn = [[ErhaiPillView alloc] initWithSize:ErhaiPillSmall style:ErhaiPillStyleNeutral];
    _brightManualBtn.symbolName = @"slider.horizontal.3";
    _brightManualBtn.text = L(@"cc.policy.brightManual");
    _brightManualBtn.frame = NSMakeRect(segX + segW + 6.0, 136.0, seg2W, 24.0);
    _brightManualBtn.accessibilityIdentifier = @"panel.brightness.manual";
    _brightManualBtn.onAction = ^{ [weakSelf selectAutoBrightness:NO]; };
    [_tabletPolicyCard addSubview:_brightManualBtn];

    [_dashboardGroup addSubview:_tabletPolicyCard];
}

- (void)buildPacksDrawer {
    __weak typeof(self) weakSelf = self;
    _packsDrawer = [[ErhaiBentoCardView alloc] initWithFrame:NSZeroRect];
    _packsDrawer.drawerStyle = YES;
    CGFloat w = kInnerWidth - 2 * kInset;

    _sysPackTitle = addLabel(_packsDrawer, textFont(11.5, NSFontWeightSemibold), [NSColor labelColor], NSTextAlignmentLeft,
                             NSMakeRect(kInset, 10.0, w - 84.0, 15.0));
    _sysPackTitle.stringValue = L(@"cc.packs.system");
    _sysPackSub = addLabel(_packsDrawer, captionFont(), [NSColor secondaryLabelColor], NSTextAlignmentLeft,
                           NSMakeRect(kInset, 25.0, w - 84.0, 14.0));
    _sysPackBtn = [[ErhaiPillView alloc] initWithSize:ErhaiPillSmall style:ErhaiPillStyleAccentSolid];
    _sysPackBtn.accessibilityIdentifier = @"packs.system";
    _sysPackBtn.onAction = ^{
        ErhaiStatusPopoverController *s = weakSelf;
        if (!s) return;
        BOOL hasUpdate = [s hasPlatformUpdate];
        if (hasUpdate && [s.delegate respondsToSelector:@selector(popoverRequestMaintUpgrade)]) {
            [s.delegate popoverRequestMaintUpgrade];
        } else if ([s.delegate respondsToSelector:@selector(popoverRequestCheckUpdates)]) {
            [s.delegate popoverRequestCheckUpdates];
        }
    };
    [_packsDrawer addSubview:_sysPackBtn];

    ErhaiHairlineView *sep1 = [[ErhaiHairlineView alloc] initWithFrame:NSMakeRect(kInset, 45.0, w, 1.0)];
    [_packsDrawer addSubview:sep1];

    _metalPackTitle = addLabel(_packsDrawer, textFont(11.5, NSFontWeightSemibold), [NSColor labelColor], NSTextAlignmentLeft,
                               NSMakeRect(kInset, 52.0, w - 92.0, 15.0));
    _metalPackTitle.stringValue = L(@"cc.packs.metal");
    _metalPackSub = addLabel(_packsDrawer, captionFont(), [NSColor secondaryLabelColor], NSTextAlignmentLeft,
                             NSMakeRect(kInset, 67.0, w - 92.0, 14.0));
    _metalPackBtn = [[ErhaiPillView alloc] initWithSize:ErhaiPillSmall style:ErhaiPillStyleAccentSubtle];
    _metalPackBtn.accessibilityIdentifier = @"packs.metal";
    _metalPackBtn.onAction = ^{ [weakSelf copyPackCommand:kPackMetalCmd isMetal:YES]; };
    [_packsDrawer addSubview:_metalPackBtn];

    ErhaiHairlineView *sep2 = [[ErhaiHairlineView alloc] initWithFrame:NSMakeRect(kInset, 87.0, w, 1.0)];
    [_packsDrawer addSubview:sep2];

    _inferPackTitle = addLabel(_packsDrawer, textFont(11.5, NSFontWeightSemibold), [NSColor labelColor], NSTextAlignmentLeft,
                               NSMakeRect(kInset, 94.0, w - 92.0, 15.0));
    _inferPackTitle.stringValue = L(@"cc.packs.infer");
    _inferPackSub = addLabel(_packsDrawer, captionFont(), [NSColor secondaryLabelColor], NSTextAlignmentLeft,
                             NSMakeRect(kInset, 109.0, w - 92.0, 14.0));
    _inferPackBtn = [[ErhaiPillView alloc] initWithSize:ErhaiPillSmall style:ErhaiPillStyleAccentSubtle];
    _inferPackBtn.accessibilityIdentifier = @"packs.inference";
    _inferPackBtn.onAction = ^{ [weakSelf copyPackCommand:kPackInferCmd isMetal:NO]; };
    [_packsDrawer addSubview:_inferPackBtn];

    NSTextField *cmdHint = addLabel(_packsDrawer, monoFont(9.0, NSFontWeightRegular), [NSColor tertiaryLabelColor],
                                    NSTextAlignmentLeft, NSMakeRect(kInset, 129.0, w, 13.0));
    cmdHint.stringValue = @"sudo piano-update install --pack directmetal | directinfer";

    [_dashboardGroup addSubview:_packsDrawer];
}

- (void)buildTelemetryDrawer {
    __weak typeof(self) weakSelf = self;
    _telemetryDrawer = [[ErhaiBentoCardView alloc] initWithFrame:NSZeroRect];
    _telemetryDrawer.drawerStyle = YES;
    _geekKeys = [NSMutableArray array];
    _geekVals = [NSMutableArray array];

    // 8 compact monospace rows in a 2-column grid (16 cells total)
    NSArray<NSString *> *labels = @[
        @"CPU c0", @"CPU c1",
        @"GPU", @"Temps",
        @"VBUS/IBUS", @"Cell",
        @"Mem/Swap", @"Net",
    ];
    for (NSString *lbl in labels) {
        NSTextField *k = makeLabel(monoFont(9.5, NSFontWeightRegular), [NSColor tertiaryLabelColor], NSTextAlignmentLeft);
        k.stringValue = lbl;
        NSTextField *v = makeLabel(monoFont(9.5, NSFontWeightMedium), [NSColor labelColor], NSTextAlignmentRight);
        v.stringValue = @"--";
        [_telemetryDrawer addSubview:k];
        [_telemetryDrawer addSubview:v];
        [_geekKeys addObject:k];
        [_geekVals addObject:v];
    }

    _policyField = makeLabel(monoFont(9.0, NSFontWeightRegular), [NSColor secondaryLabelColor], NSTextAlignmentLeft);
    _policyField.lineBreakMode = NSLineBreakByWordWrapping;
    _policyField.maximumNumberOfLines = 0;
    [(NSTextFieldCell *)_policyField.cell setWraps:YES];
    [_telemetryDrawer addSubview:_policyField];

    // Keep _historyView hosted inside the telemetry drawer so panel_events.m's
    // c.historyView.superview.hidden invariant holds identically.
    _historyCard = [[ErhaiBentoCardView alloc] initWithFrame:NSZeroRect];
    _historyCard.hidden = YES;
    if (_historyView) [_historyCard addSubview:_historyView];
    [_telemetryDrawer addSubview:_historyCard];

    _copyDiagBtn = [[ErhaiPillView alloc] initWithSize:ErhaiPillButton style:ErhaiPillStyleNeutral];
    _copyDiagBtn.symbolName = @"doc.on.doc";
    _copyDiagBtn.text = L(@"cc.diag.copy");
    _copyDiagBtn.accessibilityIdentifier = @"telemetry.copy";
    _copyDiagBtn.onAction = ^{ [weakSelf copyRedactedDiagnostics]; };
    [_telemetryDrawer addSubview:_copyDiagBtn];

    [_dashboardGroup addSubview:_telemetryDrawer];
}

- (void)buildBrandSection {
    __weak typeof(self) weakSelf = self;
    _aboutDrawer = [[ErhaiBentoCardView alloc] initWithFrame:NSZeroRect];
    _aboutDrawer.drawerStyle = YES;

    ErhaiCircularImageView *ava = [[ErhaiCircularImageView alloc] initWithFrame:NSMakeRect(kInset, 12.0, 40.0, 40.0)];
    ava.circle = YES;
    ava.image = loadBundlePNG(@"xiaohongshu-avatar");
    [_aboutDrawer addSubview:ava];

    ErhaiPillView *xhs = [[ErhaiPillView alloc] initWithSize:ErhaiPillSmall style:ErhaiPillStyleXHS];
    xhs.text = L(@"cc.brand.xhs");
    CGFloat xhsW = MAX(42.0, xhs.fittedWidth - 2.0);
    xhs.frame = NSMakeRect(60.0, 14.0, xhsW, 16.0);
    [_aboutDrawer addSubview:xhs];

    NSTextField *brandName = addLabel(_aboutDrawer, textFont(11.5, NSFontWeightBold), [NSColor labelColor],
                                      NSTextAlignmentLeft, NSMakeRect(NSMaxX(xhs.frame) + 5.0, 14.0, 120.0, 16.0));
    brandName.stringValue = L(@"cc.brand.name");

    NSTextField *xhsID = addLabel(_aboutDrawer, captionFont(), [NSColor secondaryLabelColor],
                                  NSTextAlignmentLeft, NSMakeRect(60.0, 32.0, 180.0, 14.0));
    xhsID.stringValue = L(@"cc.brand.id");

    NSTextField *copyLine = addLabel(_aboutDrawer, textFont(10.0, NSFontWeightSemibold), [NSColor labelColor],
                                     NSTextAlignmentLeft, NSMakeRect(kInset, 58.0, 236.0, 14.0));
    copyLine.stringValue = L(@"cc.brand.copyright");

    ErhaiPillView *repoBtn = [[ErhaiPillView alloc] initWithSize:ErhaiPillSmall style:ErhaiPillStyleBlueSoft];
    repoBtn.text = @"github.com/lenzhang/UniXNU-xiaomipad8pro";
    repoBtn.frame = NSMakeRect(kInset, 76.0, 234.0, 18.0);
    repoBtn.accessibilityIdentifier = @"about.project";
    repoBtn.onAction = ^{
        NSURL *url = [NSURL URLWithString:kRepoURLString];
        if ([weakSelf.delegate respondsToSelector:@selector(popoverRequestOpenURL:)]) {
            [weakSelf.delegate popoverRequestOpenURL:url];
        } else if (url) {
            [[NSWorkspace sharedWorkspace] openURL:url];
        }
    };
    [_aboutDrawer addSubview:repoBtn];

    NSTextField *thanks = addLabel(_aboutDrawer, textFont(9.5, NSFontWeightRegular), [NSColor secondaryLabelColor],
                                   NSTextAlignmentLeft, NSMakeRect(kInset, 98.0, 236.0, 14.0));
    thanks.stringValue = L(@"cc.brand.thanks");

    ErhaiCircularImageView *qr = [[ErhaiCircularImageView alloc] initWithFrame:NSMakeRect(kInnerWidth - kInset - 66.0, 14.0, 66.0, 66.0)];
    qr.whiteBackdrop = YES;
    qr.cornerRadius = 7.0;
    qr.image = loadBundlePNG(@"follow-xiaohongshu");
    [_aboutDrawer addSubview:qr];
    [_dashboardGroup addSubview:_aboutDrawer];

    _brandFooter = [[ErhaiBrandFooterView alloc] initWithFrame:NSMakeRect(0, 0, kInnerWidth, kBrandBarHeight)];
    _brandFooter.accessibilityIdentifier = @"panel.brand";
    _brandFooter.onAction = ^{ [weakSelf toggleDrawer:ErhaiDrawerAbout]; };
    [_dashboardGroup addSubview:_brandFooter];
}

#pragma mark - Customize Mode

- (CGFloat)addFlagBoxes:(const ErhaiFlagBox *)boxes count:(NSUInteger)count to:(NSView *)card {
    CGFloat columnW = (kInnerWidth - 2 * kInset - 6.0) / 2.0;
    for (NSUInteger i = 0; i < count; ++i) {
        BOOL last = i + 1 == count;
        NSButton *box = [NSButton checkboxWithTitle:L(boxes[i].label) target:self action:@selector(onFlagBox:)];
        box.font = bodyFont();
        box.tag = (NSInteger)boxes[i].flag;
        box.accessibilityIdentifier = boxes[i].label;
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
    _segNetStyle.accessibilityIdentifier = @"cust.netStyle";
    _barPrefCard.frame = NSMakeRect(0, 0, kInnerWidth, y + 38.0);

    _panelPrefCard = [self addPrefCard:@"cust.panel.section"];
    y = [self addFlagBoxes:kPanelBoxes count:sizeof(kPanelBoxes) / sizeof(kPanelBoxes[0]) to:_panelPrefCard];
    _panelPrefCard.frame = NSMakeRect(0, 0, kInnerWidth, y + 6.0);
    [_panelPrefCard viewWithTag:ErhaiFlagPanelBootSwitch].hidden = !_model.hasBootSwitch;

    _controlsPrefCard = [self addPrefCard:@"cust.controls.section"];
    addLabel(_controlsPrefCard, captionFont(), [NSColor tertiaryLabelColor],
             NSTextAlignmentCenter, NSMakeRect(kInnerWidth - 160.0, 10.0, 70.0, 14.0)).stringValue = L(@"cust.controls.panel");
    addLabel(_controlsPrefCard, captionFont(), [NSColor tertiaryLabelColor],
             NSTextAlignmentCenter, NSMakeRect(kInnerWidth - 84.0, 10.0, 70.0, 14.0)).stringValue = L(@"cust.controls.bar");
    _chkControlPanel = [NSMutableArray array];
    _chkControlBar = [NSMutableArray array];
    y = 30.0;
    for (NSUInteger i = 0; i < _model.controls.count; ++i) {
        addLabel(_controlsPrefCard, bodyFont(), [NSColor labelColor], NSTextAlignmentLeft,
                 NSMakeRect(kInset, y, kInnerWidth - 176.0, 18.0)).stringValue = _model.controls[i].label;
        for (NSUInteger bar = 0; bar < 2; ++bar) {
            NSButton *box = [NSButton checkboxWithTitle:@"" target:self action:@selector(onPlaceControl:)];
            box.tag = (NSInteger)i;
            box.accessibilityIdentifier = [NSString stringWithFormat:@"cust.place.%@.%@", bar ? @"bar" : @"panel", _model.controls[i].identifier];
            box.accessibilityLabel = [NSString stringWithFormat:@"%@, %@", _model.controls[i].label, bar ? L(@"cust.controls.bar") : L(@"cust.controls.panel")];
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
    _segRefresh.accessibilityIdentifier = @"cust.refresh";
    y = 64.0;
    if (_model.showsLaunchAtLogin) {
        _chkLaunchAtLogin = [NSButton checkboxWithTitle:L(@"cust.launchAtLogin") target:self
                                                 action:@selector(onLaunchAtLogin:)];
        _chkLaunchAtLogin.font = bodyFont();
        _chkLaunchAtLogin.accessibilityIdentifier = @"cust.launchAtLogin";
        _chkLaunchAtLogin.frame = NSMakeRect(kInset, 62.0, kInnerWidth - 2 * kInset, 18.0);
        [_refreshCard addSubview:_chkLaunchAtLogin];
        y = 88.0;
    }
    _refreshCard.frame = NSMakeRect(0, 0, kInnerWidth, y);

    _resetBtn = [[ErhaiPillView alloc] initWithSize:ErhaiPillButton style:ErhaiPillStyleCard];
    _resetBtn.text = L(@"cust.reset");
    _resetBtn.accessibilityIdentifier = @"cust.reset";
    _resetBtn.onAction = ^{ [weakSelf.delegate popoverDidResetPrefs]; };
    [_customizeGroup addSubview:_resetBtn];
    _doneBtn = [[ErhaiPillView alloc] initWithSize:ErhaiPillButton style:ErhaiPillStyleAccentSolid];
    _doneBtn.text = L(@"cust.done");
    _doneBtn.accessibilityIdentifier = @"cust.done";
    _doneBtn.onAction = ^{ weakSelf.customizeMode = NO; };
    [_customizeGroup addSubview:_doneBtn];
}

- (void)setLaunchAtLogin:(BOOL)launchAtLogin {
    _launchAtLogin = launchAtLogin;
    _chkLaunchAtLogin.state = launchAtLogin ? NSControlStateValueOn : NSControlStateValueOff;
}

#pragma mark - Actions

- (void)toggleDrawer:(ErhaiDrawerMode)mode {
    _drawer = (_drawer == mode) ? ErhaiDrawerNone : mode;
    _expanded = (_drawer == ErhaiDrawerTelemetry);
    if (_drawer != ErhaiDrawerTelemetry) _diagCopied = NO;
    if (_drawer != ErhaiDrawerPacks) { _metalCopied = NO; _inferCopied = NO; }
    if (self.isViewLoaded) {
        [self refreshPacksDrawer];
        [self relayout];
        if (_expanded && !_customizeMode) [self.delegate popoverNeedsDetails];
    }
}

- (void)applyTorchLevel:(int)ma {
    _piano.torchLevelMa = ma;
    [self refreshQuickTiles];
    [self relayout];
    if ([self.delegate respondsToSelector:@selector(popoverRequestSetTorchLevel:)]) {
        [self.delegate popoverRequestSetTorchLevel:ma];
    }
}

- (void)selectLidSleepOnBattery:(BOOL)sleepOnBattery {
    if (!_piano.powerSettingsAvailable) return;
    _piano.lidSleepOnBattery = sleepOnBattery;
    _piano.powerSettingsError = nil;
    [self refreshTabletPolicyCard];
    if ([self.delegate respondsToSelector:@selector(popoverRequestSetLidSleepOnBattery:)]) {
        [self.delegate popoverRequestSetLidSleepOnBattery:sleepOnBattery];
    }
}

- (void)selectPowerKeyDisplayOff:(BOOL)displayOff {
    if (!_piano.powerSettingsAvailable) return;
    _piano.powerKeyDisplayOff = displayOff;
    _piano.powerSettingsError = nil;
    [self refreshTabletPolicyCard];
    if ([self.delegate respondsToSelector:@selector(popoverRequestSetPowerKeyDisplayOff:)]) {
        [self.delegate popoverRequestSetPowerKeyDisplayOff:displayOff];
    }
}

- (void)selectAutoBrightness:(BOOL)enabled {
    if (!_piano.powerSettingsAvailable) return;
    _piano.autoBrightnessOn = enabled;
    _piano.powerSettingsError = nil;
    [self refreshTabletPolicyCard];
    if ([self.delegate respondsToSelector:@selector(popoverRequestSetAutoBrightness:)]) {
        [self.delegate popoverRequestSetAutoBrightness:enabled];
    }
}

- (void)triggerBootID:(NSString *)identifier {
    for (ErhaiBootTarget *target in _bootTargets) {
        if ([target.identifier isEqualToString:identifier]) {
            [self.delegate popoverRequestBoot:target];
            return;
        }
    }
}

- (void)copyPackCommand:(NSString *)cmd isMetal:(BOOL)isMetal {
    NSPasteboard *pb = [NSPasteboard generalPasteboard];
    [pb clearContents];
    [pb setString:cmd forType:NSPasteboardTypeString];
    if (isMetal) _metalCopied = YES;
    else _inferCopied = YES;
    [self refreshPacksDrawer];
}

- (void)copyRedactedDiagnostics {
    NSMutableString *buf = [NSMutableString string];
    [buf appendFormat:@"Device: Xiaomi Pad 8 Pro (piano)\n"];
    [buf appendFormat:@"System: %@\n", _model.macOSLabel ?: @"macOS"];
    [buf appendFormat:@"Platform: %@\n", ErhaiVersionLabel(_model.platformVersion, _model.platformCommit)];
    if (_model.kernelVersion) [buf appendFormat:@"KernelRelease: %@\n", ErhaiVersionLabel(_model.kernelVersion, nil)];
    if (_model.kernelRelease) [buf appendFormat:@"Kernel: XNU %@\n", _model.kernelRelease];
    if (_lastPower.valid) {
        [buf appendFormat:@"Power: %d%% %@ (%@) Input=%.1fW Sys=%.1fW VBUS=%umV IBUS=%umA\n",
         _lastPower.percent,
         _lastPower.online ? @"AC" : @"Battery",
         ErhaiSignedWatts(_lastPower.batteryW),
         _lastPower.inputW,
         _lastPower.loadW,
         _lastPower.inputMv,
         _lastPower.inputMa];
    }
    if (_piano.clusterSummaries.count) {
        [buf appendFormat:@"CPU: %@\n", [_piano.clusterSummaries componentsJoinedByString:@"  "]];
    } else if (_lastCpu.valid) {
        [buf appendFormat:@"CPU: %.0f%%\n", _lastCpu.totalPercent];
    }
    if (_piano.gpuValid) {
        [buf appendFormat:@"GPU: %.0f MHz L%d cap=%.0f MHz why=%@ temp=%.1fC\n",
         _piano.gpuMhz, _piano.gpuLevel, _piano.gpuCapMhz, _piano.gpuWhy ?: @"-", _piano.gpuTempC];
    }
    if (_piano.skinTempValid) [buf appendFormat:@"SkinTemp: %.1fC\n", _piano.skinTempC];
    if (_piano.battTempValid) [buf appendFormat:@"BattTemp: %.1fC\n", _piano.battTempC];
    if (_piano.displayRefreshValid) [buf appendFormat:@"Display: %.0f Hz\n", _piano.displayRefreshHz];
    if (_lastMem.valid) {
        [buf appendFormat:@"Memory: %@ / %@ GB (%@)\n",
         ErhaiGiB(_lastMem.usedBytes), ErhaiGiB(_lastMem.totalBytes),
         pressureText(_lastDetails.pressureValid ? _lastDetails.pressureLevel : 1)];
    }
    if (_piano.directMetalDetail) [buf appendFormat:@"DirectMetal: %@\n", _piano.directMetalDetail];
    if (_piano.directInferDetail) [buf appendFormat:@"DirectInfer: %@\n", _piano.directInferDetail];
    if (_piano.keyboardLinkFailed) [buf appendString:@"KeyboardLink: FAILED\n"];
    if (_piano.powerSettingsAvailable) {
        [buf appendFormat:@"TabletPolicy: LidBattery=%@ PowerKey=%@ AutoBrightness=%@ AutoDeepSleep=%@\n",
         _piano.lidSleepOnBattery ? @"sleep" : @"displayOff",
         _piano.powerKeyDisplayOff ? @"displayOff" : @"sleep",
         _piano.autoBrightnessOn ? @"on" : @"off",
         _piano.autoDeepSleepOn ? @"on" : @"off"];
    }
    if (_piano.policyText.length) [buf appendFormat:@"Policy: %@\n", _piano.policyText];

    NSString *redacted = ErhaiRedactDiagnostics(buf);
    NSPasteboard *pb = [NSPasteboard generalPasteboard];
    [pb clearContents];
    [pb setString:redacted forType:NSPasteboardTypeString];
    _diagCopied = YES;
    _copyDiagBtn.text = L(@"cc.diag.copied");
    _copyDiagBtn.style = ErhaiPillStyleGreenSoft;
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

#pragma mark - State Setters & Layout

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
    _drawer = expanded ? ErhaiDrawerTelemetry : (_drawer == ErhaiDrawerTelemetry ? ErhaiDrawerNone : _drawer);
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
    _availableHeight = floor(MIN(NSMinY(anchor), NSMaxY(visible)) - NSMinY(visible)
                             - NSStatusBar.systemStatusBar.thickness);
    if (self.isViewLoaded) [self relayout];
}

- (void)viewDidLayout {
    [super viewDidLayout];
    _scroll.frame = NSMakeRect(0, kContentTop, kPopoverWidth, MAX(0, NSHeight(_container.bounds) - kContentTop));
}

static CGFloat layoutHosted(NSView *view) {
    if (!view) return 0.0;
    CGFloat width = kInnerWidth - 2 * kInset;
    [view setFrameSize:NSMakeSize(width, NSHeight(view.frame))];
    CGFloat h = ceil(view.fittingSize.height);
    view.frame = NSMakeRect(kInset, kInset, width, h);
    return h + 2 * kInset;
}

static CGFloat layoutHostedFullWidth(NSView *view) {
    if (!view) return 0.0;
    CGFloat width = kInnerWidth;
    [view setFrameSize:NSMakeSize(width, NSHeight(view.frame))];
    CGFloat h = ceil(view.fittingSize.height);
    view.frame = NSMakeRect(0.0, 0.0, width, h);
    return h;
}

- (void)setControlCenterView:(NSView *)controlCenterView {
    if (_controlCenterView == controlCenterView) return;
    [_controlCenterView removeFromSuperview];
    _controlCenterView = controlCenterView;
    if (_controlCenterBox && controlCenterView) {
        [_controlCenterBox addSubview:controlCenterView];
    }
    if (self.isViewLoaded) [self relayout];
}

- (BOOL)hasPlatformUpdate {
    return (_updateState == ErhaiUpdateStateAvailable && _latestVersion.length > 0) ||
           _piano.updateAvailableText.length > 0;
}

- (NSString *)availableVersionLabel {
    if (_latestVersion.length > 0) return ErhaiVersionLabel(_latestVersion, nil);
    NSString *first = [_piano.updateAvailableText componentsSeparatedByString:@" "].firstObject;
    return first.length ? ([first hasPrefix:@"v"] ? first : [@"v" stringByAppendingString:first]) : @"";
}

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

- (CGFloat)layoutAlertBanner {
    BOOL showUpdate = [self hasPlatformUpdate];
    BOOL warm = thermalLevel(_lastThermal) >= 2 || (_piano.skinTempValid && _piano.skinTempC >= 43.0);
    BOOL kbFail = _piano.keyboardLinkFailed;
    if (!showUpdate && !warm && !kbFail) return 0.0;

    if (showUpdate) {
        _alertBanner.warning = NO;
        _alertBanner.titleField.stringValue = [NSString stringWithFormat:L(@"cc.banner.updateTitle"), [self availableVersionLabel]];
        _alertBanner.subField.stringValue = L(@"cc.banner.updateSub");
        _alertBanner.actionBtn.text = L(@"cc.banner.upgradeBtn");
    } else {
        _alertBanner.warning = YES;
        if (kbFail) {
            _alertBanner.titleField.stringValue = L(@"cc.banner.kbTitle");
        } else {
            NSString *temp = _piano.skinTempValid ? ErhaiTemp(_piano.skinTempC) : @"";
            _alertBanner.titleField.stringValue = [NSString stringWithFormat:L(@"cc.banner.thermalTitle"), temp];
        }
        _alertBanner.subField.stringValue = L(@"cc.banner.alertSub");
        _alertBanner.actionBtn.text = L(@"cc.banner.telemetryBtn");
    }
    _alertBanner.frame = NSMakeRect(0, 0, kInnerWidth, 48.0);
    [_alertBanner layoutSubtree];
    return 48.0;
}

- (CGFloat)layoutPowerCard {
    CGFloat right = kInnerWidth - kInset;
    CGFloat badgeW = MAX(56.0, MIN(_powerWattBadge.fittedWidth, 110.0));
    _powerWattBadge.frame = NSMakeRect(right - badgeW, 8.0, badgeW, 20.0);
    _powerTitleLabel.frame = NSMakeRect(32.0, 10.0, NSMinX(_powerWattBadge.frame) - 38.0, 16.0);
    return 80.0;
}

- (CGFloat)layoutPerfCard {
    CGFloat right = kInnerWidth - kInset;
    CGFloat pillW = MAX(70.0, MIN(_thermalPill.fittedWidth, 128.0));
    _thermalPill.frame = NSMakeRect(right - pillW, 8.0, pillW, 20.0);
    _perfTitleLabel.frame = NSMakeRect(32.0, 10.0, NSMinX(_thermalPill.frame) - 38.0, 16.0);
    return 58.0;
}

- (CGFloat)layoutTabletPolicyCard {
    if (!_store.prefs.flags[ErhaiFlagPanelPower]) return 0.0;
    CGFloat right = kInnerWidth - kInset;
    CGFloat badgeW = MAX(56.0, MIN(_policyBadgePill.fittedWidth, 118.0));
    _policyBadgePill.frame = NSMakeRect(right - badgeW, 8.0, badgeW, 20.0);
    _policyTitleLabel.frame = NSMakeRect(32.0, 10.0, NSMinX(_policyBadgePill.frame) - 38.0, 16.0);

    CGFloat lockW = MAX(58.0, MIN(_lockPrefsBtn.fittedWidth, 92.0));
    _lockPrefsBtn.frame = NSMakeRect(right - lockW, 109.0, lockW, 17.0);
    _keyDescLabel.frame = NSMakeRect(kInset, 111.0, MAX(60.0, NSMinX(_lockPrefsBtn.frame) - kInset - 6.0), 14.0);
    return 170.0;
}

- (CGFloat)layoutBootStrip {
    BOOL pending = _pendingText.length > 0;
    CGFloat width = kInnerWidth - 2 * kInset;
    CGFloat btnY = pending ? 50.0 : 26.0;
    _pendingBanner.hidden = !pending;
    if (pending) {
        _pendingLabel.stringValue = [NSString stringWithFormat:L(@"panel.switch.pending"), _pendingText];
        CGFloat cancelW = MAX(48.0, _pendingCancelPill.fittedWidth);
        _pendingCancelPill.frame = NSMakeRect(width - cancelW, 1.0, cancelW, 20.0);
        _pendingLabel.frame = NSMakeRect(0, 3.0, width - cancelW - 6.0, 16.0);
    }
    _bootHintLabel.hidden = pending;
    _bootHintLabel.stringValue = _bootStatus ?: @"";

    CGFloat gap = 6.0;
    CGFloat cellW = floor((width - 3 * gap) / 4.0);
    CGFloat lastW = width - 3 * (cellW + gap);
    _bootHyperBtn.frame = NSMakeRect(kInset, btnY, cellW, 26.0);
    _bootUbuntuBtn.frame = NSMakeRect(kInset + (cellW + gap), btnY, cellW, 26.0);
    _bootMacBtn.frame = NSMakeRect(kInset + 2 * (cellW + gap), btnY, cellW, 26.0);
    _bootFastbootBtn.frame = NSMakeRect(kInset + 3 * (cellW + gap), btnY, lastW, 26.0);
    _bootUpgradeBtn.frame = NSMakeRect(kInset, btnY + 32.0, width, 28.0);
    return pending ? kBootStripPendingHeight : kBootStripHeight;
}

- (CGFloat)layoutPacksDrawer {
    if (_drawer != ErhaiDrawerPacks) return 0.0;
    CGFloat right = kInnerWidth - kInset;
    CGFloat b1W = MAX(58.0, _sysPackBtn.fittedWidth);
    _sysPackBtn.frame = NSMakeRect(right - b1W, 16.0, b1W, 22.0);
    CGFloat b2W = MAX(68.0, _metalPackBtn.fittedWidth);
    _metalPackBtn.frame = NSMakeRect(right - b2W, 58.0, b2W, 22.0);
    CGFloat b3W = MAX(68.0, _inferPackBtn.fittedWidth);
    _inferPackBtn.frame = NSMakeRect(right - b3W, 100.0, b3W, 22.0);
    return 148.0;
}

- (CGFloat)layoutTelemetryDrawer {
    if (_drawer != ErhaiDrawerTelemetry) {
        _historyCard.hidden = YES;
        return 0.0;
    }
    CGFloat w = kInnerWidth - 2 * kInset;
    CGFloat colW = floor((w - 12.0) / 2.0);
    CGFloat y = 10.0;
    for (NSUInteger i = 0; i < _geekKeys.count; ++i) {
        NSUInteger row = i / 2, col = i % 2;
        CGFloat x = kInset + col * (colW + 12.0);
        CGFloat ry = y + row * 17.0;
        CGFloat kw = MIN(labelWidth(_geekKeys[i], _geekKeys[i].stringValue), 62.0);
        _geekKeys[i].frame = NSMakeRect(x, ry, kw, 14.0);
        _geekVals[i].frame = NSMakeRect(x + kw + 2.0, ry, MAX(20.0, colW - kw - 2.0), 14.0);
    }
    y += ((_geekKeys.count + 1) / 2) * 17.0 + 4.0;

    if (_piano.policyText.length) {
        _policyField.hidden = NO;
        _policyField.stringValue = _piano.policyText;
        CGFloat ph = ceil([_policyField.cell cellSizeForBounds:NSMakeRect(0, 0, w, CGFLOAT_MAX)].height);
        _policyField.frame = NSMakeRect(kInset, y, w, ph);
        y += ph + 8.0;
    } else {
        _policyField.hidden = YES;
    }

    if (_historyView) {
        _historyCard.hidden = NO;
        CGFloat hh = layoutHosted(_historyView);
        _historyCard.frame = NSMakeRect(0, y, kInnerWidth, hh);
        y += hh + 8.0;
    } else {
        _historyCard.hidden = YES;
    }

    _copyDiagBtn.frame = NSMakeRect(kInset, y, w, 26.0);
    return y + 26.0 + 10.0;
}

- (CGFloat)layoutDashboard {
    BOOL hasGlassGrid = (_controlCenterView != nil);
    BOOL showTorchBar = !hasGlassGrid && _piano.torchAvailable && _piano.torchLevelMa > 0;
    _packsToggleBtn.style = (_drawer == ErhaiDrawerPacks) ? ErhaiPillStyleDarkActive : ErhaiPillStyleCard;
    _telemetryToggleBtn.style = (_drawer == ErhaiDrawerTelemetry) ? ErhaiPillStyleDarkActive : ErhaiPillStyleCard;
    _packsToggleBtn.badgeDot = [self hasPlatformUpdate] || _toolUpdateAvailable;
    _brandFooter.chevronField.stringValue = (_drawer == ErhaiDrawerAbout) ? @"▾" : @"▴";

    NSArray<NSView *> *cards = @[
        _alertBanner,
        _controlCenterBox,
        _tileGrid,
        _torchBar,
        _powerCard,
        _perfCard,
        _tabletPolicyCard,
        _switchCard,
        _actionsCard,
        _drawerToggleRow,
        _packsDrawer,
        _telemetryDrawer,
        _aboutDrawer,
        _brandFooter,
    ];
    CGFloat glassGridH = hasGlassGrid ? layoutHostedFullWidth(_controlCenterView) : 0.0;
    CGFloat tileGridH = hasGlassGrid ? 0.0 : (kTileHeightCC * 2 + kGap);
    CGFloat heights[] = {
        [self layoutAlertBanner],
        glassGridH,
        tileGridH,
        showTorchBar ? kTorchBarHeight : 0.0,
        [self layoutPowerCard],
        [self layoutPerfCard],
        [self layoutTabletPolicyCard],
        [self layoutBootStrip],
        layoutHosted(_actionsView),
        kDrawerToggleHeight,
        [self layoutPacksDrawer],
        [self layoutTelemetryDrawer],
        (_drawer == ErhaiDrawerAbout) ? 120.0 : 0.0,
        kBrandBarHeight,
    };

    CGFloat y = 0.0;
    for (NSUInteger i = 0; i < cards.count; ++i) {
        cards[i].hidden = heights[i] <= 0.0;
        if (cards[i].hidden) continue;
        cards[i].frame = NSMakeRect(0, panelStack(&y, heights[i]), kInnerWidth, heights[i]);
    }
    return y;
}

- (ErhaiDetail)detailsNeeded {
    if (_customizeMode) return 0;
    ErhaiPrefs prefs = _store.prefs;
    ErhaiDetail d = 0;
    if (prefs.flags[ErhaiFlagPanelCompute]) {
        d |= ErhaiDetailMemory;
        if (_expanded) d |= ErhaiDetailClusters | ErhaiDetailLoad;
    }
    if (_expanded) {
        d |= ErhaiDetailHardware;
        if (prefs.flags[ErhaiFlagPanelNetwork]) d |= ErhaiDetailAddresses;
    }
    return d;
}

#pragma mark - Refresh Methods

- (void)refreshVersionPill {
    BOOL hasNew = [self hasPlatformUpdate];
    if (hasNew) {
        _versionPill.text = [NSString stringWithFormat:L(@"cc.version.available"), [self availableVersionLabel]];
        _versionPill.style = ErhaiPillStyleBlueSoft;
        _versionPill.hidden = NO;
    } else if (erhai_version_skew(_model.kernelVersion.UTF8String, _model.platformVersion.UTF8String) != 0) {
        _versionPill.text = ErhaiSystemVersionLabel(_model.kernelVersion, _model.platformVersion, nil);
        _versionPill.style = ErhaiPillStyleAmberSoft;
        _versionPill.hidden = NO;
    } else if (_model.platformVersion.length) {
        _versionPill.text = [NSString stringWithFormat:L(@"cc.version.upToDate"), ErhaiVersionLabel(_model.platformVersion, nil)];
        _versionPill.style = ErhaiPillStyleGreenSoft;
        _versionPill.hidden = NO;
    } else {
        _versionPill.hidden = YES;
    }
}

- (void)refreshQuickTiles {
    ErhaiControl *rotate = [self controlWithID:@"auto-rotate"];
    BOOL rotOn = rotate ? rotate.state == ErhaiControlOn : NO;
    _rotateTile.enabled = rotate != nil;
    _rotateTile.active = rotOn;
    _rotateTile.subText = L(rotOn ? @"cc.tile.rotateOn" : @"cc.tile.rotateOff");

    _limitTile.enabled = _piano.chargeLimitAvailable;
    _limitTile.active = _piano.chargeLimitAvailable && _piano.chargeLimitOn;
    _limitTile.subText = !_piano.chargeLimitAvailable
        ? L(@"cc.tile.limitUnavailable")
        : L(_piano.chargeLimitOn ? @"cc.tile.limitOn" : @"cc.tile.limitOff");

    int torchMa = _piano.torchAvailable ? _piano.torchLevelMa : 0;
    BOOL torchOn = _piano.torchAvailable && torchMa > 0;
    _torchTile.enabled = _piano.torchAvailable;
    _torchTile.active = torchOn;
    _torchTile.symbolName = torchOn ? @"flashlight.on.fill" : @"flashlight.off.fill";
    if (!_piano.torchAvailable) _torchTile.subText = L(@"cc.tile.torchUnavailable");
    else if (torchMa <= 0) _torchTile.subText = L(@"cc.tile.torchOff");
    else if (torchMa < 200) _torchTile.subText = L(@"cc.tile.torchLow");
    else if (torchMa < 400) _torchTile.subText = L(@"cc.tile.torchMed");
    else _torchTile.subText = L(@"cc.tile.torchHigh");

    _torchLowBtn.style = (torchMa > 0 && torchMa < 200) ? ErhaiPillStyleAmberSoft : ErhaiPillStylePlain;
    _torchMedBtn.style = (torchMa >= 200 && torchMa < 400) ? ErhaiPillStyleAmberSoft : ErhaiPillStylePlain;
    _torchHighBtn.style = (torchMa >= 400) ? ErhaiPillStyleAmberSoft : ErhaiPillStylePlain;

    ErhaiControl *awake = [self controlWithID:@"keep-awake"];
    BOOL awakeOn = awake ? awake.state == ErhaiControlOn : NO;
    _awakeTile.enabled = awake != nil;
    _awakeTile.active = awakeOn;
    _awakeTile.symbolName = awakeOn ? @"cup.and.saucer.fill" : @"cup.and.saucer";
    _awakeTile.subText = L(awakeOn ? @"cc.tile.awakeOn" : @"cc.tile.awakeOff");
}

- (void)refreshTabletPolicyCard {
    BOOL ready = _piano.powerSettingsAvailable;
    BOOL lidSleep = _piano.lidSleepOnBattery;
    BOOL keyLock = _piano.powerKeyDisplayOff;
    BOOL autoBright = _piano.autoBrightnessOn;

    if (!ready) {
        _policyBadgePill.text = L(@"cc.policy.offline");
        _policyBadgePill.style = ErhaiPillStylePlain;
    } else if (_piano.powerSettingsError.length > 0) {
        _policyBadgePill.text = L(@"cc.policy.error");
        _policyBadgePill.style = ErhaiPillStyleRedSoft;
    } else if (!_piano.powerSettingsKernelOk) {
        _policyBadgePill.text = L(@"cc.policy.saved");
        _policyBadgePill.style = ErhaiPillStyleAmberSoft;
    } else {
        _policyBadgePill.text = L(@"cc.policy.active");
        _policyBadgePill.style = ErhaiPillStyleGreenSoft;
    }

    _lidSleepBtn.enabled = ready;
    _lidScreenOffBtn.enabled = ready;
    _lidSleepBtn.style = lidSleep ? ErhaiPillStyleAccentSolid : ErhaiPillStyleNeutral;
    _lidScreenOffBtn.style = !lidSleep ? ErhaiPillStyleAccentSolid : ErhaiPillStyleNeutral;
    if (_piano.powerSettingsError.length > 0) {
        setText(_lidDescLabel, _piano.powerSettingsError);
        _lidDescLabel.textColor = softRedFg();
    } else {
        setText(_lidDescLabel, L(lidSleep ? @"cc.policy.lidSleepDesc" : @"cc.policy.lidScreenOffDesc"));
        _lidDescLabel.textColor = [NSColor secondaryLabelColor];
    }

    _keyLockBtn.enabled = ready;
    _keySleepBtn.enabled = ready;
    _keyLockBtn.style = keyLock ? ErhaiPillStyleAccentSolid : ErhaiPillStyleNeutral;
    _keySleepBtn.style = !keyLock ? ErhaiPillStyleAccentSolid : ErhaiPillStyleNeutral;
    setText(_keyDescLabel, L(keyLock ? @"cc.policy.keyLockDesc" : @"cc.policy.keySleepDesc"));

    _brightAutoBtn.enabled = ready;
    _brightManualBtn.enabled = ready;
    _brightAutoBtn.style = autoBright ? ErhaiPillStyleAccentSolid : ErhaiPillStyleNeutral;
    _brightManualBtn.style = !autoBright ? ErhaiPillStyleAccentSolid : ErhaiPillStyleNeutral;
}

- (void)refreshPacksDrawer {
    BOOL hasNew = [self hasPlatformUpdate];
    NSString *curVer = ErhaiSystemVersionLabel(_model.kernelVersion, _model.platformVersion, nil);
    if (hasNew) {
        _sysPackSub.stringValue = [NSString stringWithFormat:@"%@ → %@", curVer, [self availableVersionLabel]];
        _sysPackBtn.text = L(@"cc.packs.upgrade");
        _sysPackBtn.style = ErhaiPillStyleAccentSolid;
    } else {
        _sysPackSub.stringValue = [NSString stringWithFormat:@"%@ · %@", curVer, _model.macOSLabel ?: @"macOS"];
        _sysPackBtn.text = L(@"cc.packs.check");
        _sysPackBtn.style = ErhaiPillStyleAccentSubtle;
    }

    _metalPackSub.stringValue = _piano.directMetalDetail ?: L(@"cc.packs.latest");
    _metalPackBtn.text = _metalCopied ? L(@"cc.packs.copied") : L(@"cc.packs.copyCmd");
    _metalPackBtn.style = _metalCopied ? ErhaiPillStyleGreenSoft : ErhaiPillStyleAccentSubtle;

    _inferPackSub.stringValue = _piano.directInferDetail ?: L(@"cc.packs.latest");
    _inferPackBtn.text = _inferCopied ? L(@"cc.packs.copied") : L(@"cc.packs.copyCmd");
    _inferPackBtn.style = _inferCopied ? ErhaiPillStyleGreenSoft : ErhaiPillStyleAccentSubtle;
}

- (void)syncBootButtons {
    BOOL hasAndroid = NO, hasUbuntu = NO, hasMac = NO, hasFastboot = NO;
    for (ErhaiBootTarget *t in _bootTargets) {
        if ([t.identifier isEqualToString:@"android"]) hasAndroid = YES;
        if ([t.identifier isEqualToString:@"ubuntu"]) hasUbuntu = YES;
        if ([t.identifier isEqualToString:@"macos"]) hasMac = YES;
        if ([t.identifier isEqualToString:@"fastboot"]) hasFastboot = YES;
    }
    _bootHyperBtn.enabled = hasAndroid;
    _bootUbuntuBtn.enabled = hasUbuntu;
    _bootMacBtn.enabled = hasMac;
    _bootFastbootBtn.enabled = hasFastboot;
    _bootUpgradeBtn.enabled = YES;
}

- (void)updateControls {
    if (!self.isViewLoaded) return;
    [self refreshQuickTiles];
}

- (void)setToolUpdateAvailable:(BOOL)available {
    _toolUpdateAvailable = available;
    if (self.isViewLoaded) {
        _moreBtn.badge = available || [self hasPlatformUpdate];
        _packsToggleBtn.badgeDot = available || [self hasPlatformUpdate];
    }
}

- (void)updatePlatformRelease:(ErhaiUpdateState)state latestVersion:(NSString *)latestVersion {
    _updateState = state;
    _latestVersion = [latestVersion copy];
    if (!self.isViewLoaded) return;
    _moreBtn.badge = _toolUpdateAvailable || [self hasPlatformUpdate];
    [self refreshVersionPill];
    [self refreshPacksDrawer];
    [self relayout];
}

- (void)updateBootTargets:(NSArray<ErhaiBootTarget *> *)targets pendingLabel:(NSString *)pendingLabel {
    _bootTargets = [targets copy];
    _pendingText = [pendingLabel copy];
    if (!self.isViewLoaded) return;
    [self syncBootButtons];
    [self relayout];
}

- (void)updatePianoState:(PianoLiveState *)state {
    _piano = state ?: [PianoLiveState new];
    if (!self.isViewLoaded) return;
    [self refreshQuickTiles];
    [self refreshTabletPolicyCard];
    [self refreshVersionPill];
    [self refreshPacksDrawer];
    [self relayout];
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
    (void)cpuHistory; (void)cpuCount; (void)rxHistory; (void)txHistory; (void)netCount;
    _lastCpu = cpu;
    _lastMem = mem;
    _lastNet = net;
    _lastDetails = details;
    _lastPower = power;
    _lastThermal = thermalState;
    if (!self.isViewLoaded) return;

    [self refreshPowerCard:power];
    [self refreshPerfCard:cpu details:details thermalState:thermalState];
    [self refreshTelemetryGrid:cpu mem:mem details:details net:net power:power];
    [self refreshVersionPill];
    [self relayout];
}

- (void)refreshPowerCard:(ErhaiPowerSample)power {
    if (!power.valid) {
        setText(_powerPctLabel, @"--");
        _powerWattBadge.text = @"--";
        _powerWattBadge.style = ErhaiPillStylePlain;
        [_powerBarView setPrimary:0.0];
        _powerBarView.markerFraction = 0.0;
        setText(_powerStatusLabel, L(@"cc.power.unavailable"));
        return;
    }

    double bw = power.batteryW;
    NSString *wattStr = ErhaiSignedWatts(bw);
    _powerWattBadge.text = wattStr;

    BOOL heldBypass = power.online && (_piano.chargeLimitHeld || (fabs(bw) < 0.05 && _piano.chargeLimitOn));
    if (heldBypass && fabs(bw) < 0.05) {
        _powerWattBadge.style = ErhaiPillStyleBlueSoft;
    } else if (bw >= 0.05) {
        _powerWattBadge.style = ErhaiPillStyleGreenSoft;
    } else if (bw <= -8.0) {
        _powerWattBadge.style = ErhaiPillStyleRedSoft;
    } else if (bw <= -0.05) {
        _powerWattBadge.style = ErhaiPillStyleAmberSoft;
    } else {
        _powerWattBadge.style = ErhaiPillStyleBlueSoft;
    }

    NSColor *barColor = [NSColor systemGreenColor];
    NSString *symbol = @"battery.100percent";
    if (heldBypass) {
        symbol = @"powerplug.fill";
        barColor = [NSColor systemBlueColor];
    } else if (power.online && power.charging) {
        symbol = @"battery.100percent.bolt";
        barColor = [NSColor systemGreenColor];
    } else if (power.percent < 20) {
        symbol = @"battery.25percent";
        barColor = [NSColor systemRedColor];
    } else if (power.percent < 50) {
        symbol = @"battery.50percent";
        barColor = [NSColor systemOrangeColor];
    }
    setSymbol(_powerSymbolView, symbol, 12.5);
    _powerSymbolView.contentTintColor = barColor;
    _powerBarView.barColor = barColor;
    _powerBarView.markerFraction = _piano.chargeLimitOn ? 0.80 : 0.0;
    [_powerBarView setPrimary:power.percent / 100.0];
    setText(_powerPctLabel, [NSString stringWithFormat:@"%d%%", power.percent]);

    NSString *status;
    if (heldBypass) {
        status = power.inputW > 0.05
            ? [NSString stringWithFormat:L(@"cc.power.bypassWithInput"), ErhaiWattsPrecise(power.inputW, NO)]
            : L(@"cc.power.bypass");
    } else if (power.online && power.charging) {
        NSString *path = _piano.chargePath.length ? _piano.chargePath
                       : (power.adapterDescription[0] ? @(power.adapterDescription) : L(@"panel.power.fastTag"));
        NSString *eta = ErhaiTimeLeft(power.timeToFullMin, YES);
        status = eta
            ? [NSString stringWithFormat:L(@"cc.power.chargingEta"), path, ErhaiWattsPrecise(power.inputW, NO), eta]
            : [NSString stringWithFormat:L(@"cc.power.charging"), path, ErhaiWattsPrecise(power.inputW, NO)];
    } else if (power.online) {
        status = [NSString stringWithFormat:L(@"cc.power.external"), ErhaiWattsPrecise(power.inputW, NO)];
    } else {
        NSString *eta = ErhaiTimeLeft(power.timeToEmptyMin, NO);
        double drawW = power.loadW > 0.0 ? power.loadW : fabs(bw);
        status = eta
            ? [NSString stringWithFormat:L(@"cc.power.batteryDrawEta"), ErhaiWattsPrecise(drawW, NO), eta]
            : [NSString stringWithFormat:L(@"cc.power.batteryDraw"), ErhaiWattsPrecise(drawW, NO)];
    }
    setText(_powerStatusLabel, status);
}

- (void)refreshPerfCard:(ErhaiCpuSample)cpu details:(ErhaiPanelDetails)details
           thermalState:(NSProcessInfoThermalState)thermalState {
    double tempC = _piano.skinTempValid ? _piano.skinTempC
                 : (details.skinTempValid ? details.skinTempC
                 : (_piano.battTempValid ? _piano.battTempC : 0.0));
    BOOL hasTemp = _piano.skinTempValid || details.skinTempValid || _piano.battTempValid;
    NSString *tempStr = hasTemp ? ErhaiTemp(tempC) : @"--";
    int tl = thermalLevel(thermalState);
    if ((hasTemp && tempC >= 46.0) || tl >= 4) {
        _thermalPill.style = ErhaiPillStyleRedSoft;
        _thermalPill.text = [NSString stringWithFormat:L(@"cc.perf.hot"), tempStr];
    } else if ((hasTemp && tempC >= 40.0) || tl >= 2) {
        _thermalPill.style = ErhaiPillStyleAmberSoft;
        _thermalPill.text = [NSString stringWithFormat:L(@"cc.perf.warm"), tempStr];
    } else {
        _thermalPill.style = ErhaiPillStyleGreenSoft;
        _thermalPill.text = [NSString stringWithFormat:L(@"cc.perf.healthy"), tempStr];
    }

    NSString *cpuText;
    if (_piano.cpuPrimeMhz > 0 && _piano.cpuPerfMhz > 0) {   // GHz: the label has room for two short numbers
        cpuText = [NSString stringWithFormat:@"%@/%@ GHz", ErhaiGHz(_piano.cpuPrimeMhz), ErhaiGHz(_piano.cpuPerfMhz)];
    } else if (_piano.cpuPerfMhz > 0) {
        cpuText = [ErhaiGHz(_piano.cpuPerfMhz) stringByAppendingString:@" GHz"];
    } else if (cpu.valid) {
        cpuText = ErhaiPercent(cpu.totalPercent);
    } else {
        cpuText = @"--";
    }
    setText(_perfCpuLabel, [NSString stringWithFormat:L(@"cc.perf.cpu"), cpuText]);

    NSString *gpuText = _piano.gpuValid ? [NSString stringWithFormat:@"%.0f MHz", _piano.gpuMhz]
                      : (details.gpuFreqValid ? [NSString stringWithFormat:@"%.0f MHz", details.gpuMaxMhz] : @"--");
    setText(_perfGpuLabel, [NSString stringWithFormat:L(@"cc.perf.gpu"), gpuText]);

    double hz = _piano.panelHz >= 1.0 ? _piano.panelHz
              : (_piano.displayRefreshValid ? _piano.displayRefreshHz : details.displayRefreshHz);
    _perfDisplayLabel.hidden = hz < 1.0;   // no reading, no item
    if (hz >= 1.0) setText(_perfDisplayLabel, [NSString stringWithFormat:L(@"cc.perf.display"), ErhaiHz(hz)]);
}

- (void)refreshTelemetryGrid:(ErhaiCpuSample)cpu mem:(ErhaiMemSample)mem details:(ErhaiPanelDetails)details
                         net:(ErhaiNetSample)net power:(ErhaiPowerSample)power {
    if (_geekVals.count < 8) return;
    NSString *c0 = _piano.clusterSummaries.count > 0 ? _piano.clusterSummaries[0]
                 : (cpu.valid ? ErhaiPercent(cpu.totalPercent) : @"--");
    NSString *c1 = _piano.clusterSummaries.count > 1 ? _piano.clusterSummaries[1]
                 : (details.loadValid ? ErhaiLoad(details.load) : @"--");
    NSString *gpu = _piano.gpuValid
        ? [NSString stringWithFormat:@"%.0f L%d/%@ %@", _piano.gpuMhz, _piano.gpuLevel,
           ErhaiMHz(_piano.gpuCapMhz), _piano.gpuWhy.length ? _piano.gpuWhy : @"-"]
        : @"--";
    NSMutableArray<NSString *> *temps = [NSMutableArray array];
    if (_piano.skinTempValid) [temps addObject:[@"S" stringByAppendingString:ErhaiTemp(_piano.skinTempC)]];
    if (_piano.gpuTempValid) [temps addObject:[@"G" stringByAppendingString:ErhaiTemp(_piano.gpuTempC)]];
    if (_piano.battTempValid) [temps addObject:[@"B" stringByAppendingString:ErhaiTemp(_piano.battTempC)]];
    NSString *vbus = power.inputMv ? [NSString stringWithFormat:@"%.1fV/%.2fA", power.inputMv / 1000.0, power.inputMa / 1000.0] : @"--";
    NSString *cell = power.voltageMv ? [NSString stringWithFormat:@"%.2fV/%+.0fmA", power.voltageMv / 1000.0, (double)power.amperageMa] : @"--";
    NSString *memStr = mem.valid
        ? [NSString stringWithFormat:@"%@/%@G %@", ErhaiGiB(mem.usedBytes), ErhaiGiB(mem.totalBytes),
           details.swapValid ? ErhaiBytes(details.swapUsedBytes) : @"0M"]
        : @"--";
    NSString *netStr = net.valid
        ? [NSString stringWithFormat:@"↓%@ ↑%@", ErhaiRate(net.rxBytesPerSec), ErhaiRate(net.txBytesPerSec)]
        : @"--";

    NSArray<NSString *> *vals = @[c0, c1, gpu, temps.count ? [temps componentsJoinedByString:@" "] : @"--",
                                  vbus, cell, memStr, netStr];
    for (NSUInteger i = 0; i < vals.count; ++i) setText(_geekVals[i], vals[i]);
    if (!_diagCopied) _copyDiagBtn.text = L(@"cc.diag.copy");
}

@end
