// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2027, Leo Zhang.
// middle-line [W H HZ]: a picture on the whole built-in panel that shows whether its two halves fit together (W-572). One pixel of the
// picture is one pixel of the desktop. With W H HZ the display runs in that mode (W x H pixels) meanwhile.
// 30 s: 10 s at rest, 10 s moving sideways by one pixel a refresh, 10 s moving down by four. Each part is announced on stdout.
//   clang -fobjc-arc -O2 -Wall -Wextra -Werror middle-line.m -framework AppKit -framework QuartzCore -o middle-line
#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>
#include <signal.h>

static const int kRest = 0, kSideways = 1, kDown = 2, kPartSeconds = 10;
static const size_t kPeriod = 240;   // the lines repeat after this many pixels both ways, so a move can go on without end

static CGError use(CGDisplayModeRef mode)
{
    CGDisplayConfigRef c;
    CGError e = CGBeginDisplayConfiguration(&c);
    if (!e) e = CGConfigureDisplayWithDisplayMode(c, CGMainDisplayID(), mode, NULL);
    return e ? e : CGCompleteDisplayConfiguration(c, kCGConfigureForAppOnly);   // macOS takes it back when this program ends, however it does
}
static CGDisplayModeRef find(size_t w, size_t h, long hz)
{
    NSArray *all = CFBridgingRelease(CGDisplayCopyAllDisplayModes(CGMainDisplayID(),
        (__bridge CFDictionaryRef)@{(__bridge id)kCGDisplayShowDuplicateLowResolutionModes: @YES}));
    for (id each in all) {
        CGDisplayModeRef m = (__bridge CGDisplayModeRef)each;
        if (CGDisplayModeGetPixelWidth(m) == w && CGDisplayModeGetPixelHeight(m) == h && CGDisplayModeGetWidth(m) < w &&
            lround(CGDisplayModeGetRefreshRate(m)) == hz)
            return CGDisplayModeRetain(m);
    }
    return NULL;
}

// Four bands, one period more than the screen on each axis.
static CGImageRef picture(size_t width, size_t height)
{
    const size_t w = width + kPeriod, h = height + kPeriod;
    CGColorSpaceRef gray = CGColorSpaceCreateDeviceGray();
    CGContextRef c = CGBitmapContextCreate(NULL, w, h, 8, 0, gray, (CGBitmapInfo)kCGImageAlphaNone);
    CGColorSpaceRelease(gray);
    if (!c) return NULL;
    uint8_t *px = CGBitmapContextGetData(c);
    const size_t row = CGBitmapContextGetBytesPerRow(c), band = height / 4;
    memset(px, 255, row * h);
    for (size_t y = 0; y < h; y++)
        for (size_t x = 0; x < w; x++) {
            const size_t b = MIN(y / band, 3u);
            const bool on = b == 0 ? x % 8 == 0                       // upright lines, one pixel in eight
                          : b == 1 ? (x * 12 + y) % (20 * 12) < 12    // steep ones: one pixel sideways in 12 rows, one in twenty
                          : b == 2 ? y % 12 == 0 || (x + y) % 60 == 0 // level ones, and some at 45 degrees
                                   : false;
            if (on) px[y * row + x] = 0;
        }
    // Small text, as a page has it, in the last band.
    [NSGraphicsContext saveGraphicsState];
    NSGraphicsContext.currentContext = [NSGraphicsContext graphicsContextWithCGContext:c flipped:NO];
    NSDictionary *look = @{NSFontAttributeName: [NSFont systemFontOfSize:24], NSForegroundColorAttributeName: NSColor.blackColor};
    NSString *words = @"屏幕中间 illimitable 永和九年 minimum ";
    NSMutableString *line = [NSMutableString string];
    while ([line sizeWithAttributes:look].width < w) [line appendString:words];
    for (CGFloat y = 6; y + 34 < (CGFloat)(h - 3 * band); y += 34) [line drawAtPoint:NSMakePoint(-y, y) withAttributes:look];
    [NSGraphicsContext restoreGraphicsState];
    CGImageRef image = CGBitmapContextCreateImage(c);
    CGContextRelease(c);
    return image;
}

@interface Show : NSObject
@property NSWindow *window;
@property CALayer *image;
@property CFTimeInterval began;
@property int part;
@property unsigned long frames;
@end
@implementation Show
- (void)step:(CADisplayLink *)link
{
    if (!self.began) self.began = link.timestamp;
    const int part = (int)((link.timestamp - self.began) / kPartSeconds);
    if (part != self.part) {
        if (self.part >= 0) printf("  %lu refreshes\n", self.frames);
        if (part > kDown) { [NSApp stop:nil]; [NSApp postEvent:[NSEvent otherEventWithType:NSEventTypeApplicationDefined location:NSZeroPoint
            modifierFlags:0 timestamp:0 windowNumber:0 context:nil subtype:0 data1:0 data2:0] atStart:YES]; [link invalidate]; return; }
        self.part = part;
        self.frames = 0;
        puts(part == kRest ? "part 1, at rest" : part == kSideways ? "part 2, sideways" : "part 3, down");
        fflush(stdout);
    }
    const CGFloat scale = self.window.backingScaleFactor;
    const size_t n = self.frames++;
    [CATransaction begin];
    CATransaction.disableActions = YES;
    // The lower left corner of a picture that is one period wider and higher than the screen: at rest its top and left edges are seen.
    CGPoint at = CGPointMake(0, -(CGFloat)kPeriod / scale);
    if (part == kSideways) at.x = -(CGFloat)(n % kPeriod) / scale;
    if (part == kDown) at.y = -(CGFloat)(4 * n % kPeriod) / scale;
    self.image.position = at;
    [CATransaction commit];
}
@end

static void stop(int sig) { (void)sig; _exit(1); }   // the mode goes back with the program
int main(int argc, char **argv)
{
    @autoreleasepool {
        if (argc != 1 && argc != 4) { fputs("usage: middle-line [W H HZ]\n", stderr); return 64; }
        NSDictionary *session = CFBridgingRelease(CGSessionCopyCurrentDictionary());
        if (!session || [session[@"CGSSessionScreenIsLocked"] boolValue]) { puts("unlock the screen first"); return 2; }
        signal(SIGINT, stop); signal(SIGTERM, stop); signal(SIGHUP, stop);
        CGDisplayModeRef before = CGDisplayCopyDisplayMode(CGMainDisplayID());
        bool changed = false;
        if (argc == 4) {
            CGDisplayModeRef mode = find((size_t)atol(argv[1]), (size_t)atol(argv[2]), atol(argv[3]));
            if (!mode) { puts("no such mode"); return 1; }
            changed = !CFEqual(mode, before);
            if (changed && use(mode)) { puts("the mode was refused"); return 1; }
            if (changed) sleep(2);
        }
        NSApplication *app = NSApplication.sharedApplication;
        app.activationPolicy = NSApplicationActivationPolicyAccessory;
        NSScreen *screen = NSScreen.screens.firstObject;
        const NSRect frame = screen.frame;
        const CGFloat scale = screen.backingScaleFactor;
        CGDisplayModeRef now = CGDisplayCopyDisplayMode(CGMainDisplayID());
        const size_t width = CGDisplayModeGetPixelWidth(now), height = CGDisplayModeGetPixelHeight(now);
        printf("%zu x %zu pixels at %.0f Hz, the middle between columns %zu and %zu\n", width, height, CGDisplayModeGetRefreshRate(now),
               width / 2 - 1, width / 2);
        NSWindow *window = [[NSWindow alloc] initWithContentRect:frame styleMask:NSWindowStyleMaskBorderless backing:NSBackingStoreBuffered defer:NO];
        window.level = CGShieldingWindowLevel();
        window.opaque = YES;
        window.backgroundColor = NSColor.whiteColor;
        window.contentView.wantsLayer = YES;
        CGImageRef image = picture(width, height);
        if (!image) return 1;
        CALayer *layer = [CALayer layer];
        layer.anchorPoint = CGPointZero;
        layer.contentsScale = scale;
        layer.magnificationFilter = layer.minificationFilter = kCAFilterNearest;
        layer.bounds = CGRectMake(0, 0, CGImageGetWidth(image) / scale, CGImageGetHeight(image) / scale);
        layer.contents = (__bridge id)image;
        [window.contentView.layer addSublayer:layer];
        // The middle, named by a mark above and below the lines, which leaves the middle itself free.
        for (int i = 0; i < 2; i++) {
            CALayer *mark = [CALayer layer];
            mark.backgroundColor = NSColor.redColor.CGColor;
            mark.frame = CGRectMake(width / 2 / scale - 6, i ? height / scale - 8 : 0, 12, 8);
            [window.contentView.layer addSublayer:mark];
        }
        [NSCursor hide];
        [window orderFrontRegardless];
        Show *show = [Show new];
        show.window = window;
        show.image = layer;
        show.part = -1;
        CADisplayLink *link = [window.contentView displayLinkWithTarget:show selector:@selector(step:)];
        link.preferredFrameRateRange = CAFrameRateRangeMake(60, 144, (float)CGDisplayModeGetRefreshRate(now));
        [link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
        [app run];
        [window orderOut:nil];
        if (changed && use(before)) { puts("the earlier mode comes back with the end of this program"); }
        return 0;
    }
}
