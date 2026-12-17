/* SPDX-License-Identifier: MIT */
// Shared by the desktop Direct census and render_trace_host's Metal reference.
// Apple-generated distance/gradient bytes and images must go to an external output directory.
#import <CoreText/CoreText.h>
#include <cmath>
#include <stdexcept>

@interface NSObject (ClockSDF)
+ (id)requestForEffects:(NSArray *)effects;
- (CGImageRef)generateSDFWithRequest:(id)request forImage:(CGImageRef)image;
@end

static bool clockWriteImage(CGImageRef image, NSString *path) {
    if (!image) return false;
    CGImageDestinationRef d = CGImageDestinationCreateWithURL(
        (__bridge CFURLRef)[NSURL fileURLWithPath:path], CFSTR("public.png"), 1, nullptr);
    if (!d) return false;
    CGImageDestinationAddImage(d, image, nullptr);
    bool ok = CGImageDestinationFinalize(d);
    CFRelease(d);
    return ok;
}

static void clockRequire(bool ok, const char *what) {
    if (!ok) throw std::runtime_error(what);
}

static CGImageRef clockGlyphImage() {
    // One text image, including the colon and holes; no glyph-shaped layer clipping.
    constexpr size_t w = 640, h = 240;
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef c = CGBitmapContextCreate(nullptr, w, h, 8, w * 4, cs,
                                          kCGImageAlphaPremultipliedLast);
    CGColorSpaceRelease(cs);
    clockRequire(c != nullptr, "clock glyph bitmap allocation");
    CTFontRef font = CTFontCreateWithName(CFSTR("HelveticaNeue-Medium"), 184, nullptr);
    CGColorRef white = CGColorCreateGenericRGB(1, 1, 1, 1);
    NSDictionary *attrs = @{(__bridge id)kCTFontAttributeName: (__bridge id)font,
                            (__bridge id)kCTForegroundColorAttributeName: (__bridge id)white};
    NSAttributedString *text = [[NSAttributedString alloc] initWithString:@"12:00" attributes:attrs];
    CTLineRef line = CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)text);
    double width = CTLineGetTypographicBounds(line, nullptr, nullptr, nullptr);
    CGContextSetTextPosition(c, (w - width) / 2, 48);
    CTLineDraw(line, c);
    CGImageRef result = CGBitmapContextCreateImage(c);
    CFRelease(line); CFRelease(font); CGColorRelease(white); CGContextRelease(c);
    clockRequire(result != nullptr, "clock glyph image");
    return result; // caller owns
}

static NSArray *clockEffects(NSString *variant) {
    NSArray *names;
    if ([variant isEqualToString:@"all"])
        names = @[@"CASDFShadowEffect", @"CASDFGlassDisplacementEffect", @"CASDFGlassHighlightEffect"];
    else {
        NSDictionary *classes = @{@"fill": @"CASDFFillEffect", @"displacement": @"CASDFGlassDisplacementEffect",
                                  @"highlight": @"CASDFGlassHighlightEffect", @"shadow": @"CASDFShadowEffect",
                                  @"inner-shadow": @"CASDFShadowEffect"};
        NSString *name = classes[variant];
        clockRequire(name != nil, "unknown glass text variant");
        names = @[name];
    }
    NSMutableArray *effects = [NSMutableArray array];
    for (NSString *name in names) {
        Class cls = NSClassFromString(name);
        clockRequire(cls != Nil, "required CASDF effect unavailable");
        id effect = [cls new];
        if ([variant isEqualToString:@"inner-shadow"]) {
            [effect setValue:@YES forKey:@"invert"];
            [effect setValue:@YES forKey:@"punchout"];
        }
        [effects addObject:effect];
    }
    return effects;
}

static void clockAddScene(CALayer *root, NSString *variant, NSString *out) {
    clockRequire(root.bounds.size.width >= 720 && root.bounds.size.height >= 400,
                 "glass text requires at least 720x400");
    for (NSString *name in @[@"CASDFLayer", @"CASDFElementLayer", @"CASDFGenerator", @"CASDFGeneratorRequest"])
        clockRequire(NSClassFromString(name) != Nil, "required CASDF class unavailable");
    [root setSublayers:@[]];
    CAGradientLayer *gradient = [CAGradientLayer layer];
    gradient.frame = root.bounds;
    CGColorRef a = CGColorCreateGenericRGB(.88, .53, .32, 1);
    CGColorRef b = CGColorCreateGenericRGB(.20, .43, .78, 1);
    gradient.colors = @[(__bridge id)a, (__bridge id)b];
    CGColorRelease(a); CGColorRelease(b);
    gradient.startPoint = CGPointMake(0, 1); gradient.endPoint = CGPointMake(1, 0);
    [root addSublayer:gradient];
    // Common field for every ablation: changing the effect must not change its input encoding.
    NSArray *all = clockEffects(@"all");
    id request = [NSClassFromString(@"CASDFGeneratorRequest") requestForEffects:all];
    clockRequire(request != nil, "SDF generator request unavailable");
    [request setValue:@YES forKey:@"includeGradient"];
    [request setValue:@0 forKey:@"padding"];
    double zero = [[request valueForKey:@"zeroValueDistance"] doubleValue];
    double one = [[request valueForKey:@"oneValueDistance"] doubleValue];
    clockRequire(std::isfinite(zero) && std::isfinite(one) && zero != one, "invalid SDF decode range");
    CGImageRef glyph = clockGlyphImage();
    id generator = [NSClassFromString(@"CASDFGenerator") new];
    CGImageRef field = [generator generateSDFWithRequest:request forImage:glyph];
    clockRequire(field != nullptr, "SDF glyph generation failed");
    clockRequire(CGImageGetWidth(field) == CGImageGetWidth(glyph) &&
                 CGImageGetHeight(field) == CGImageGetHeight(glyph), "unexpected SDF padding");
    NSArray *effects = clockEffects(variant);
    for (id effect in effects) {
        CALayer *sdf = [NSClassFromString(@"CASDFLayer") layer];
        sdf.frame = root.bounds;
        [sdf setValue:effect forKey:@"effect"];
        CALayer *element = [NSClassFromString(@"CASDFElementLayer") layer];
        element.frame = CGRectMake((root.bounds.size.width - 640) / 2,
                                   (root.bounds.size.height - 240) / 2, 640, 240);
        [element setValue:@"distanceField" forKey:@"mode"];
        [element setValue:@(zero) forKey:@"contentsZeroValueDistance"];
        [element setValue:@(one) forKey:@"contentsOneValueDistance"];
        element.contents = (__bridge id)field;
        element.contentsScale = 1;
        [sdf addSublayer:element];
        [root addSublayer:sdf];
    }
    printf("glass_text variant=%s glyph=12:00 field=%zux%zu bpc=%zu bpp=%zu zero=%.9g one=%.9g effects=%lu\n",
           variant.UTF8String, CGImageGetWidth(field), CGImageGetHeight(field), CGImageGetBitsPerComponent(field),
           CGImageGetBitsPerPixel(field), zero, one, (unsigned long)effects.count);
    if (out) {
        clockRequire(clockWriteImage(glyph, [out stringByAppendingPathComponent:@"glyph.png"]), "export glyph");
        // Preserve non-color field bytes exactly; a PNG color conversion is not a field oracle.
        CFDataRef bytes = CGDataProviderCopyData(CGImageGetDataProvider(field));
        clockRequire(bytes != nullptr, "read generated field bytes");
        bool ok = [(__bridge NSData *)bytes writeToFile:[out stringByAppendingPathComponent:@"field.raw"] atomically:YES];
        CFRelease(bytes);
        clockRequire(ok, "export field bytes");
        NSString *meta = [NSString stringWithFormat:@"width=%zu\nheight=%zu\nbpc=%zu\nbpp=%zu\nrow=%zu\nbitmap=%u\nzero=%.17g\none=%.17g\n",
            CGImageGetWidth(field), CGImageGetHeight(field), CGImageGetBitsPerComponent(field), CGImageGetBitsPerPixel(field),
            CGImageGetBytesPerRow(field), (unsigned)CGImageGetBitmapInfo(field), zero, one];
        clockRequire([meta writeToFile:[out stringByAppendingPathComponent:@"field.txt"] atomically:YES
                             encoding:NSUTF8StringEncoding error:nil], "export field metadata");
    }
    CGImageRelease(glyph);
    // CASDFGenerator's method is not in a create/copy family; the returned CGImage is borrowed.
}

static bool clockExportSurface(IOSurfaceRef surface, NSString *out) {
    if (!out || IOSurfaceLock(surface, kIOSurfaceLockReadOnly, nullptr) != kIOReturnSuccess) return false;
    size_t w = IOSurfaceGetWidth(surface), h = IOSurfaceGetHeight(surface), row = IOSurfaceGetBytesPerRow(surface);
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef c = CGBitmapContextCreate(IOSurfaceGetBaseAddress(surface), w, h, 8, row, cs,
                                          kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst);
    CGColorSpaceRelease(cs);
    CGImageRef img = c ? CGBitmapContextCreateImage(c) : nullptr;
    bool ok = clockWriteImage(img, [out stringByAppendingPathComponent:@"result.png"]);
    NSMutableData *packed = [NSMutableData dataWithCapacity:w * h * 4];
    for (size_t y = 0; y < h; ++y)
        [packed appendBytes:(const uint8_t *)IOSurfaceGetBaseAddress(surface) + y * row length:w * 4];
    ok = [packed writeToFile:[out stringByAppendingPathComponent:@"result.bgra"] atomically:YES] && ok;
    if (img) CGImageRelease(img);
    if (c) CGContextRelease(c);
    IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, nullptr);
    return ok;
}
