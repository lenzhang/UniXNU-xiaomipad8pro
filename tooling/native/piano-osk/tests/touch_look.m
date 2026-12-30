// SPDX-License-Identifier: BSD-2-Clause-Patent
// The touch keyboard's look, off screen: Core Animation draws the board's own layers into a texture. No window comes on this Mac's
// screen, no keyboard device is made, no setting is read but the layouts that are there. Only the blur is a stand-in: the window
// server makes the real one from what is behind the window. Arguments: which of the four, 0 to 3 (landscape and
// portrait, each light and dark), and a folder where the pictures stay.
#import <Carbon/Carbon.h>
#import <CoreImage/CoreImage.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import "../TouchBoard.h"
#import "../TouchLayout.h"
#undef assert
#define assert(e) ((e) ? (void)0 : (fprintf(stderr, "touch_look.m:%d: %s\n", __LINE__, #e), exit(1)))

static const CGFloat kScale = 2;
static NSData *layoutNamed(NSString *name) {
    NSArray *all = CFBridgingRelease(TISCreateInputSourceList((__bridge CFDictionaryRef)@{(__bridge id)kTISPropertyInputSourceID: name}, true));
    return all.count ? (__bridge NSData *)TISGetInputSourceProperty((__bridge TISInputSourceRef)all[0], kTISPropertyUnicodeKeyLayoutData) : nil;
}

static unsigned keyOf(unsigned usage) {
    for (unsigned key = 0; key < kTouchKeyCount; ++key)
        if (kTouchKeys[key].usage == usage) return key;
    assert(!"no such key");
    return 0;
}

// Something to have behind the keyboard: a desktop with a text window.
static CGImageRef behind(NSSize size, BOOL dark) CF_RETURNS_RETAINED {
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef c = CGBitmapContextCreate(NULL, (size_t)(size.width * kScale), (size_t)(size.height * kScale), 8, 0, space,
                                           (uint32_t)kCGImageAlphaPremultipliedFirst | (uint32_t)kCGBitmapByteOrder32Host);
    CGContextScaleCTM(c, kScale, kScale);
    NSGraphicsContext.currentContext = [NSGraphicsContext graphicsContextWithCGContext:c flipped:NO];
    [[[NSGradient alloc] initWithColors:dark ? @[NSColor.systemIndigoColor, NSColor.blackColor, NSColor.systemTealColor]
                                             : @[NSColor.systemTealColor, NSColor.systemOrangeColor, NSColor.systemPinkColor]]
        drawInRect:(NSRect){NSZeroPoint, size} angle:35];
    const NSRect page = NSMakeRect(size.width * 0.12, size.height * 0.08, size.width * 0.76, size.height * 0.84);
    [[NSColor colorWithWhite:dark ? 0.13 : 1 alpha:1] setFill];
    [[NSBezierPath bezierPathWithRoundedRect:page xRadius:12 yRadius:12] fill];
    NSDictionary *how = @{NSFontAttributeName: [NSFont systemFontOfSize:17],
                          NSForegroundColorAttributeName: [NSColor colorWithWhite:dark ? 0.9 : 0.1 alpha:1]};
    for (int line = 0; line < 40; ++line)
        [@"The quick brown fox jumps over the lazy dog, and the dog sleeps on." drawAtPoint:NSMakePoint(NSMinX(page) + 30, NSMaxY(page) - 60 - 26 * line)
                                                                            withAttributes:how];
    CGImageRef image = CGBitmapContextCreateImage(c);
    CGContextRelease(c);
    CGColorSpaceRelease(space);
    return image;
}

static NSBitmapImageRep *render(CALayer *root, NSSize size) {
    id<MTLDevice> gpu = MTLCreateSystemDefaultDevice();
    assert(gpu);
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
        width:(NSUInteger)(size.width * kScale) height:(NSUInteger)(size.height * kScale) mipmapped:NO];
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    d.storageMode = MTLStorageModeShared;
    id<MTLTexture> target = [gpu newTextureWithDescriptor:d];
    id<MTLCommandQueue> queue = [gpu newCommandQueue];
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CARenderer *renderer = [CARenderer rendererWithMTLTexture:target options:@{kCARendererColorSpace: (__bridge id)space, kCARendererMetalCommandQueue: queue}];
    renderer.bounds = CGRectMake(0, 0, d.width, d.height);
    renderer.layer = root;
    [CATransaction flush];
    [renderer beginFrameAtTime:CACurrentMediaTime() timeStamp:NULL];
    [renderer addUpdateRect:renderer.bounds];
    [renderer render];
    [renderer endFrame];
    id<MTLCommandBuffer> last = [queue commandBuffer];
    [last commit];
    [last waitUntilCompleted];
    NSBitmapImageRep *picture = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:NULL pixelsWide:(NSInteger)d.width pixelsHigh:(NSInteger)d.height
        bitsPerSample:8 samplesPerPixel:4 hasAlpha:YES isPlanar:NO colorSpaceName:NSDeviceRGBColorSpace bitmapFormat:0
          bytesPerRow:(NSInteger)d.width * 4 bitsPerPixel:32];
    // The renderer puts the bottom row first.
    for (NSUInteger y = 0; y < d.height; ++y)
        [target getBytes:picture.bitmapData + (d.height - 1 - y) * d.width * 4 bytesPerRow:d.width * 4
              fromRegion:MTLRegionMake2D(0, y, d.width, 1) mipmapLevel:0];
    for (NSUInteger i = 0; i < d.width * d.height; ++i) {
        unsigned char *p = picture.bitmapData + 4 * i, blue = p[0];
        p[0] = p[2], p[2] = blue, p[3] = 255;
    }
    picture.size = size;
    CGColorSpaceRelease(space);
    return picture;
}

// The board at the foot of a screen, as the window server would put it together.
static NSBitmapImageRep *screenWith(TouchBoard *board, NSSize screen, BOOL dark) {
    CGImageRef picture = behind(screen, dark);
    CIImage *sharp = [CIImage imageWithCGImage:picture];
    CIImage *soft = [[sharp imageByClampingToExtent] imageByApplyingGaussianBlurWithSigma:30 * kScale];
    const NSSize size = board.bounds.size;
    CGImageRef blurred = [[CIContext context] createCGImage:soft fromRect:CGRectMake(0, 0, size.width * kScale, size.height * kScale)];
    CALayer *root = [CALayer layer], *desk = [CALayer layer], *blur = [CALayer layer], *keys = board.layer;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    root.frame = CGRectMake(0, 0, screen.width * kScale, screen.height * kScale);
    desk.frame = root.bounds;
    desk.contents = (__bridge id)picture;
    blur.frame = CGRectMake(0, 0, size.width * kScale, size.height * kScale);
    blur.contents = (__bridge id)blurred;
    keys.anchorPoint = CGPointZero;
    keys.position = CGPointZero;
    keys.transform = CATransform3DMakeScale(kScale, kScale, 1);
    [root addSublayer:desk], [root addSublayer:blur], [root addSublayer:keys];
    [CATransaction commit];
    NSBitmapImageRep *all = render(root, screen);
    [keys removeFromSuperlayer];
    CGImageRelease(picture), CGImageRelease(blurred);
    return all;
}

static CGFloat gray(NSBitmapImageRep *b, CGFloat x, CGFloat fromTop) {
    const unsigned char *p = b.bitmapData + b.bytesPerRow * (NSInteger)(fromTop * kScale) + 4 * (NSInteger)(x * kScale);
    return (p[0] + p[1] + p[2]) / 765.0;
}

static void testPanel(void) {
    TouchBoard *board = [[TouchBoard alloc] initWithFrame:NSZeroRect];
    NSPanel *panel = touchPanel(board);
    assert(!panel.canBecomeKeyWindow && !panel.canBecomeMainWindow && !panel.visible);
    assert(panel.canBecomeVisibleWithoutLogin && panel.windowNumber > 0);
    assert(panel.styleMask & NSWindowStyleMaskNonactivatingPanel);
    // In a recording like every other window.
    assert(panel.sharingType == [[NSPanel alloc] initWithContentRect:NSZeroRect styleMask:0 backing:NSBackingStoreBuffered defer:YES].sharingType);
    assert(!panel.opaque && !panel.hasShadow);
    // One backdrop, and it is the board's.
    assert(panel.contentView.subviews.count == 1);
    NSVisualEffectView *backdrop = panel.contentView.subviews[0];
    assert([backdrop isKindOfClass:NSVisualEffectView.class] && backdrop.blendingMode == NSVisualEffectBlendingModeBehindWindow &&
           backdrop.state == NSVisualEffectStateActive);
    assert(board.superview == backdrop && !board.subviews.count);
    [panel setFrame:NSMakeRect(0, 0, 1600, 427) display:NO];
    assert(NSEqualSizes(board.frame.size, NSMakeSize(1600, 427)) && !panel.visible);
}

static void collect(CALayer *layer, NSMutableArray *into) {
    [into addObject:layer];
    for (CALayer *l in layer.sublayers) collect(l, into);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        [NSApplication sharedApplication];
        NSApp.activationPolicy = NSApplicationActivationPolicyProhibited;
        testPanel();
        NSData *layout = layoutNamed(@"com.apple.keylayout.ABC");
        assert(layout);
        NSArray *plain = touchLegends(layout, 0), *shifted = touchLegends(layout, shiftKey);
        NSArray *upper = touchUpperLegends(layout, 0), *none = touchUpperLegends(layout, shiftKey);
        assert([plain[keyOf(0x04)] isEqual:@"a"] && [shifted[keyOf(0x04)] isEqual:@"A"] && [upper[keyOf(0x04)] isEqual:@""]);
        assert([upper[keyOf(0x1e)] isEqual:@"!"] && [none[keyOf(0x1e)] isEqual:@""]);

        const struct { NSString *name; NSSize size; } screens[] = {{@"landscape", {1600, 1068}}, {@"portrait", {1068, 1600}}};
        for (int s = 0; s < 2; ++s)
            for (int dark = 0; dark < 2; ++dark) @autoreleasepool {
                if (argc > 1 && atoi(argv[1]) != 2 * s + dark) continue;
                const NSSize screen = screens[s].size;
                const float w = (float)screen.width, h = touch_height(w, (float)screen.height);
                TouchBoard *board = [[TouchBoard alloc] initWithFrame:NSMakeRect(0, 0, w, h)];
                board.appearance = [NSAppearance appearanceNamed:dark ? NSAppearanceNameDarkAqua : NSAppearanceNameAqua];
                [board showLegends:plain upper:upper];
                NSMutableDictionary *pictures = [NSMutableDictionary new];
                TouchHands hands = {0};
                [board showHands:&hands capsLock:NO];
                NSBitmapImageRep *rest = pictures[@"rest"] = screenWith(board, screen, dark);

                const CGFloat top = screen.height - h;
                for (unsigned key = 0; key < kTouchKeyCount; ++key) {
                    // Every key has a cap, and all but the space bar a legend that stands out from it.
                    const TouchRect r = touch_rect(key, kTouchWhole, w, h);
                    const CGFloat cap = gray(rest, r.x + r.w / 2, top + r.y + r.h * 0.09);
                    CGFloat most = 0;
                    for (CGFloat y = r.y + r.h * 0.1; y < r.y + r.h * 0.9; y += 0.5)
                        for (CGFloat x = r.x + r.h * 0.1; x < r.x + r.w - r.h * 0.1; x += 0.5) most = MAX(most, fabs(gray(rest, x, top + y) - cap));
                    if (kTouchKeys[key].usage == kTouchSpace) assert(most < 0.02);
                    else if (most < 0.35) fprintf(stderr, "key %#x %.2f\n", kTouchKeys[key].usage, most), assert(!"a legend that can be read");
                    const BOOL word = kTouchKeys[key].name && kTouchKeys[key].usage != kTouchSpace;
                    assert(dark ? cap < (word ? 0.35 : 0.5) : cap > (word ? 0.65 : 0.97));
                }

                // A letter, shift and the return key down. No layer is made for it, and none has an animation left.
                NSMutableArray *before = [NSMutableArray new], *after = [NSMutableArray new];
                collect(board.layer, before);
                touch_press(&hands, keyOf(0xe1), 0, 0, false);
                touch_press(&hands, keyOf(0x09), 0, 0, false);
                touch_press(&hands, keyOf(0x28), 0, 0, false);
                [board showLegends:shifted upper:none];
                [board showHands:&hands capsLock:NO];
                NSBitmapImageRep *down = pictures[@"down"] = screenWith(board, screen, dark);
                const TouchRect f = touch_rect(keyOf(0x09), kTouchWhole, w, h);
                assert(fabs(gray(down, f.x + f.w / 2, top + f.y + f.h * 0.09) - gray(rest, f.x + f.w / 2, top + f.y + f.h * 0.09)) > 0.08);
                collect(board.layer, after);
                assert([before isEqual:after]);
                for (CALayer *l in after) assert(!l.animationKeys.count && !l.shadowOpacity && !l.mask && !l.filters && !l.backgroundFilters);
                touch_let_go(&hands);

                // The forms of an e.
                [board showLegends:plain upper:upper];
                touch_press(&hands, keyOf(0x08), 0, 0, true);
                NSArray *forms = touchForms(@"e", touchStrokes(layout, NO));
                touch_held(&hands, (unsigned)forms.count);
                const TouchRect second = touch_form_rect(hands.key, 2, hands.count, kTouchWhole, w, h);
                touch_move(&hands, hands.key, kTouchWhole, second.x + 5, second.y + 5, w, h);
                assert(hands.chosen == 2);
                [board showHands:&hands capsLock:NO];
                [board showForms:forms];
                NSBitmapImageRep *held = pictures[@"forms"] = screenWith(board, screen, dark);
                assert(fabs(gray(held, second.x + second.w / 2, top + second.y + 8) - gray(rest, second.x + second.w / 2, top + second.y + 8)) > 0.05);
                touch_let_go(&hands);
                [board showHands:&hands capsLock:NO];
                [board showForms:nil];

                touch_press(&hands, keyOf(kTouchSpace), 0, 0, true);
                touch_held(&hands, 0);
                [board showHands:&hands capsLock:NO];
                pictures[@"trackpad"] = screenWith(board, screen, dark);
                touch_let_go(&hands);
                [board showHands:&hands capsLock:NO];
                // Back to what it was, to the pixel.
                NSBitmapImageRep *again = screenWith(board, screen, dark);
                assert(!memcmp(again.bitmapData, rest.bitmapData, (size_t)(rest.bytesPerRow * rest.pixelsHigh)));

                // In landscape, both split halves render every key of their own side and leave zero ghost layers for the other side's.
                if (s == 0) {
                    const float splitH = touch_height((float)screen.height, (float)screen.height);
                    for (TouchPart part = kTouchLeftHalf; part <= kTouchRightHalf; ++part) {
                        const float partW = (float)screen.height * kTouchPartQuarters[part] / kTouchRowQuarters;
                        TouchBoard *half = [[TouchBoard alloc] initWithFrame:NSMakeRect(0, 0, partW, splitH)];
                        half.part = part;
                        half.appearance = board.appearance;
                        [half showLegends:plain upper:upper];
                        [half showHands:&hands capsLock:NO];
                        NSBitmapImageRep *halfRest = screenWith(half, screen, dark);
                        const CGFloat halfTop = screen.height - splitH;
                        for (unsigned key = 0; key < kTouchKeyCount; ++key) {
                            const TouchRect r = touch_rect(key, part, partW, splitH);
                            if (!r.w) continue;
                            const CGFloat cap = gray(halfRest, r.x + r.w / 2, halfTop + r.y + r.h * 0.09);
                            const BOOL word = kTouchKeys[key].name && kTouchKeys[key].usage != kTouchSpace;
                            assert(dark ? cap < (word ? 0.35 : 0.5) : cap > (word ? 0.65 : 0.97));
                        }
                    }
                }

                // Floating Mini Keyboard (~410 pt wide) with top-corner flick legends, bottom drag bar and CapChosen flick preview.
                if (s == 0) {
                    const TouchRect miniSz = touch_mini_size((float)screen.width, (float)screen.height);
                    TouchBoard *mini = [[TouchBoard alloc] initWithFrame:NSMakeRect(0, 0, miniSz.w, miniSz.h)];
                    mini.floating = YES;
                    mini.appearance = board.appearance;
                    NSDictionary *strokes = touchStrokes(layout, NO);
                    [mini showLegends:plain upper:upper];
                    [mini showFlickLegends:touchFlickLegends(layout, 0, strokes)];
                    TouchHands miniHands = {0};
                    [mini showHands:&miniHands capsLock:NO];
                    NSBitmapImageRep *miniRest = pictures[@"mini"] = screenWith(mini, screen, dark);
                    const CGFloat miniTop = screen.height - miniSz.h;
                    const float miniKeysH = [mini keysHeight];
                    for (unsigned key = 0; key < kTouchKeyCount; ++key) {
                        const TouchRect r = touch_rect(key, kTouchWhole, miniSz.w, miniKeysH);
                        const CGFloat cap = gray(miniRest, r.x + r.w / 2, miniTop + r.y + r.h * 0.09);
                        const BOOL word = kTouchKeys[key].name && kTouchKeys[key].usage != kTouchSpace;
                        assert(dark ? cap < (word ? 0.35 : 0.5) : cap > (word ? 0.65 : 0.97));
                    }
                    // Bottom drag bar grabber pill stands out from the bar background.
                    const CGFloat barBg = gray(miniRest, 40, screen.height - kTouchMiniBarHeight * 0.5);
                    const CGFloat barPill = gray(miniRest, miniSz.w * 0.5, screen.height - kTouchMiniBarHeight * 0.5);
                    assert(fabs(barPill - barBg) > 0.04);

                    // Downward flick on Q highlights the key with CapChosen and zero extra layers or animations.
                    NSMutableArray *miniBefore = [NSMutableArray new], *miniAfter = [NSMutableArray new];
                    collect(mini.layer, miniBefore);
                    const unsigned qKey = keyOf(0x14);
                    touch_press(&miniHands, qKey, 20, 20, true);
                    touch_arm_flick(&miniHands, true);
                    touch_move(&miniHands, qKey, kTouchWhole, 20, 44, miniSz.w, miniKeysH);
                    assert(miniHands.kind == TOUCH_FLICK);
                    [mini showHands:&miniHands capsLock:NO];
                    NSBitmapImageRep *miniFlick = pictures[@"mini-flick"] = screenWith(mini, screen, dark);
                    const TouchRect qr = touch_rect(qKey, kTouchWhole, miniSz.w, miniKeysH);
                    assert(fabs(gray(miniFlick, qr.x + qr.w / 2, miniTop + qr.y + qr.h * 0.09) -
                                gray(miniRest, qr.x + qr.w / 2, miniTop + qr.y + qr.h * 0.09)) > 0.08);
                    collect(mini.layer, miniAfter);
                    assert([miniBefore isEqual:miniAfter]);
                    for (CALayer *l in miniAfter) assert(!l.animationKeys.count && !l.shadowOpacity && !l.mask && !l.filters && !l.backgroundFilters);
                }

                if (argc > 2)
                    for (NSString *what in pictures) {
                        NSString *file = [NSString stringWithFormat:@"%s/%@-%@-%@.png", argv[2], screens[s].name, dark ? @"dark" : @"light", what];
                        assert([[pictures[what] representationUsingType:NSBitmapImageFileTypePNG properties:@{}] writeToFile:file atomically:YES]);
                    }
            }
        puts("touch look PASS");
    }
    return 0;
}
