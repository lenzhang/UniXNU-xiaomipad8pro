/* SPDX-License-Identifier: MIT */
// Shared by the desktop Direct census and render_trace_host's Metal reference.
// Apple-generated distance/gradient bytes and images must go to an external output directory.
#import <CoreText/CoreText.h>
#import <objc/message.h>
#include <algorithm>
#include <cmath>
#include <cstring>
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

static CGImageRef clockRoundedGlyphImage(size_t w, size_t h) {
    // Rounded bold "12:00" matching macOS 27.3 LUIBigClockFont (.SFAdaptiveSoftNumeric-Regular weight 640).
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef c = CGBitmapContextCreate(nullptr, w, h, 8, w * 4, cs, kCGImageAlphaPremultipliedLast);
    CGColorSpaceRelease(cs);
    clockRequire(c != nullptr, "clock rounded glyph bitmap allocation");
    CTFontRef font = nullptr;
    NSURL *url = [NSURL fileURLWithPath:@"/System/Library/Fonts/SFNSRounded.ttf"];
    CFArrayRef descs = CTFontManagerCreateFontDescriptorsFromURL((__bridge CFURLRef)url);
    if (descs && CFArrayGetCount(descs) > 0) {
        CTFontDescriptorRef baseDesc = (CTFontDescriptorRef)CFArrayGetValueAtIndex(descs, 0);
        NSDictionary *varAttrs = @{ (__bridge id)kCTFontVariationAttribute: @{ @(0x77676874u): @(700.0) } };
        CTFontDescriptorRef varDesc = CTFontDescriptorCreateCopyWithAttributes(baseDesc, (__bridge CFDictionaryRef)varAttrs);
        font = CTFontCreateWithFontDescriptor(varDesc ? varDesc : baseDesc, 210.0, nullptr);
        if (varDesc) CFRelease(varDesc);
    }
    if (descs) CFRelease(descs);
    if (!font) {
        CTFontRef sys = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, 210.0, nullptr);
        CTFontDescriptorRef sd = CTFontCopyFontDescriptor(sys);
        CTFontDescriptorRef bd = CTFontDescriptorCreateCopyWithAttributes(sd, (__bridge CFDictionaryRef)@{
            (__bridge id)kCTFontTraitsAttribute: @{ (__bridge id)kCTFontWeightTrait: @(0.56) }
        });
        font = CTFontCreateWithFontDescriptor(bd ? bd : sd, 210.0, nullptr);
        if (bd) CFRelease(bd);
        CFRelease(sd);
        CFRelease(sys);
    }
    clockRequire(font != nullptr, "clock font creation");
    CGColorRef white = CGColorCreateGenericRGB(1, 1, 1, 1);
    NSDictionary *attrs = @{(__bridge id)kCTFontAttributeName: (__bridge id)font,
                            (__bridge id)kCTForegroundColorAttributeName: (__bridge id)white};
    NSAttributedString *text = [[NSAttributedString alloc] initWithString:@"12:00" attributes:attrs];
    CTLineRef line = CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)text);
    CGRect bounds = CTLineGetBoundsWithOptions(line, kCTLineBoundsUseGlyphPathBounds);
    CGContextSetTextPosition(c, (w - bounds.size.width) / 2.0 - bounds.origin.x,
                             (h - bounds.size.height) / 2.0 - bounds.origin.y);
    CTLineDraw(line, c);
    CGImageRef result = CGBitmapContextCreateImage(c);
    CFRelease(line); CFRelease(font); CGColorRelease(white); CGContextRelease(c);
    clockRequire(result != nullptr, "clock rounded glyph image");
    return result;
}

static CGImageRef clockBackdropPhotoImage(size_t w, size_t h) {
    // Deterministic photo-like sunset sky + clouds + distant ridge + sea reflection (no external assets).
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef c = CGBitmapContextCreate(nullptr, w, h, 8, w * 4, cs, kCGImageAlphaPremultipliedLast);
    CGColorSpaceRelease(cs);
    clockRequire(c != nullptr, "clock backdrop bitmap allocation");
    uint8_t *px = (uint8_t *)CGBitmapContextGetData(c);
    for (size_t y = 0; y < h; ++y) {
        double fy = (double)y / (double)(h - 1);
        for (size_t x = 0; x < w; ++x) {
            double fx = (double)x / (double)(w - 1);
            double skyR = 0.34 + 0.50 * std::pow(std::min(1.0, fy * 1.45), 1.1) + 0.14 * (1.0 - fx) * fy;
            double skyG = 0.42 + 0.25 * std::pow(std::min(1.0, fy * 1.4), 1.2) - 0.06 * fx * (1.0 - fy);
            double skyB = 0.68 - 0.26 * std::pow(std::min(1.0, fy * 1.35), 1.1) + 0.10 * fx * (1.0 - fy);
            double c1 = std::sin(fx * 9.5 + fy * 3.5) * std::cos(fy * 11.0 - fx * 4.0);
            double c2 = std::sin(fx * 21.0 - fy * 8.0 + 1.2) * 0.45;
            double cloudBand = std::exp(-std::pow((fy - 0.38) / 0.22, 2.0));
            double cloud = (c1 + c2) * 0.095 * cloudBand;
            double r = skyR + cloud * 1.1;
            double g = skyG + cloud * 0.8;
            double b = skyB + cloud * 0.5;
            double glow = std::exp(-std::pow((fx - 0.62) / 0.12, 2.0) - std::pow((fy - 0.42) / 0.16, 2.0));
            r += 0.18 * glow; g += 0.10 * glow; b -= 0.05 * glow;
            double ridge = 0.68 - 0.08 * std::exp(-std::pow((fx - 0.24) / 0.18, 2.0))
                                - 0.09 * std::exp(-std::pow((fx - 0.78) / 0.14, 2.0))
                                + 0.018 * std::sin(fx * 19.0);
            if (fy > ridge) {
                double t = std::min(1.0, (fy - ridge) * 45.0);
                bool water = (fy > 0.78);
                double mr = water ? (0.34 + 0.22 * glow + 0.03 * std::sin(fx * 38.0) * std::cos(fy * 60.0)) : (0.24 + 0.08 * (1.0 - fy));
                double mg = water ? (0.29 + 0.14 * glow + 0.025 * std::sin(fx * 38.0) * std::cos(fy * 60.0)) : (0.18 + 0.05 * (1.0 - fy));
                double mb = water ? (0.38 - 0.02 * glow + 0.03 * std::sin(fx * 38.0) * std::cos(fy * 60.0)) : (0.24 + 0.06 * (1.0 - fy));
                r = r * (1.0 - t) + mr * t;
                g = g * (1.0 - t) + mg * t;
                b = b * (1.0 - t) + mb * t;
            }
            auto clamp8 = [](double v) -> uint8_t {
                if (v < 0.0) v = 0.0;
                if (v > 1.0) v = 1.0;
                return (uint8_t)std::lrint(v * 255.0);
            };
            uint8_t *p = px + (y * w + x) * 4;
            p[0] = clamp8(r); p[1] = clamp8(g); p[2] = clamp8(b); p[3] = 255;
        }
    }
    CGImageRef result = CGBitmapContextCreateImage(c);
    CGContextRelease(c);
    clockRequire(result != nullptr, "clock backdrop photo image");
    return result;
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
    if ([variant isEqualToString:@"clock"]) {
        // Real macOS 27.3 login clock consumer chain:
        //   CABackdropLayer (sub-rect) + CAFilter("glassBackground") + CASDFLayer(CASDFOutputEffect)
        //   + CASDFElementLayer(mode="contents") + CASDFLayer(CASDFKeyFillHighlightEffect, compositingFilter="plusL").
        for (NSString *name in @[@"CABackdropLayer", @"CAFilter", @"CASDFOutputEffect", @"CASDFKeyFillHighlightEffect"])
            clockRequire(NSClassFromString(name) != Nil, "required real clock glass class unavailable");
        CGImageRef photo = clockBackdropPhotoImage((size_t)root.bounds.size.width, (size_t)root.bounds.size.height);
        CALayer *bg = [CALayer layer];
        bg.frame = root.bounds;
        bg.contents = (__bridge id)photo;
        [root setSublayers:@[bg]];
        CGImageRelease(photo);

        constexpr size_t gw = 720, gh = 280;
        CGImageRef cglyph = clockRoundedGlyphImage(gw, gh);
        id creq = [NSClassFromString(@"CASDFGeneratorRequest") new];
        [creq setValue:@30.0 forKey:@"maximumDistance"];
        [creq setValue:@(-30.0) forKey:@"zeroValueDistance"];
        [creq setValue:@(30.0) forKey:@"oneValueDistance"];
        [creq setValue:@YES forKey:@"includeGradient"];
        [creq setValue:@3.0 forKey:@"gradientSmoothing"];
        [creq setValue:@0.0 forKey:@"padding"];
        id cgen = [NSClassFromString(@"CASDFGenerator") new];
        CGImageRef cfield = [cgen generateSDFWithRequest:creq forImage:cglyph];
        clockRequire(cfield != nullptr, "clock SDF generation failed");

        CGRect clockRect = CGRectMake((root.bounds.size.width - gw) / 2.0,
                                      (root.bounds.size.height - gh) / 2.0 + 40.0, gw, gh);
        CALayer *bd = [NSClassFromString(@"CABackdropLayer") layer];
        bd.frame = clockRect;
        [bd setValue:@YES forKey:@"enabled"];
        [bd setValue:@1.0 forKey:@"scale"];
        [bd setValue:@YES forKey:@"sourceSublayerDefinesBounds"];

        CALayer *sdfOut = [NSClassFromString(@"CASDFLayer") layer];
        sdfOut.name = @"sdf_source";
        sdfOut.frame = bd.bounds;
        id outEff = [NSClassFromString(@"CASDFOutputEffect") new];
        [outEff setValue:@(-30.0) forKey:@"minimum"];
        [outEff setValue:@(30.0) forKey:@"maximum"];
        [sdfOut setValue:outEff forKey:@"effect"];

        CALayer *elem = [NSClassFromString(@"CASDFElementLayer") layer];
        elem.frame = sdfOut.bounds;
        [elem setValue:@"contents" forKey:@"mode"];
        [elem setValue:@(-30.0) forKey:@"contentsZeroValueDistance"];
        [elem setValue:@(30.0) forKey:@"contentsOneValueDistance"];
        elem.contents = (__bridge id)cfield;
        elem.contentsScale = 1.0;
        [sdfOut addSublayer:elem];
        [bd addSublayer:sdfOut];

        id gf = ((id (*)(id, SEL, id))objc_msgSend)(NSClassFromString(@"CAFilter"),
                                                    sel_registerName("filterWithType:"), @"glassBackground");
        clockRequire(gf != nil, "CAFilter glassBackground unavailable");
        [gf setValue:@"sdf_source" forKey:@"inputSourceSublayerName"];
        [gf setValue:@12.0 forKey:@"inputBlurRadius"];
        [gf setValue:@0.0 forKey:@"inputBlurDistance0"];
        [gf setValue:@(-4.0) forKey:@"inputBlurDistance1"];
        [gf setValue:@(-12.0) forKey:@"inputBlurDistance2"];
        [gf setValue:@(-24.0) forKey:@"inputBlurDistance3"];
        [gf setValue:@0.30 forKey:@"inputBlurOpacity0"];
        [gf setValue:@0.70 forKey:@"inputBlurOpacity1"];
        [gf setValue:@0.90 forKey:@"inputBlurOpacity2"];
        [gf setValue:@1.00 forKey:@"inputBlurOpacity3"];
        [gf setValue:@(-18.0) forKey:@"inputInnerRefractionAmount"];
        [gf setValue:@16.0 forKey:@"inputInnerRefractionHeight"];
        [gf setValue:@(-6.0) forKey:@"inputOuterRefractionAmount"];
        [gf setValue:@8.0 forKey:@"inputOuterRefractionHeight"];
        [gf setValue:@1.0 forKey:@"inputRefractionOpacity"];
        [gf setValue:@6.0 forKey:@"inputBleedBlurRadius"];
        [gf setValue:@0.35 forKey:@"inputBleedAmount"];
        [gf setValue:@10.0 forKey:@"inputBleedHeight"];
        [gf setValue:@0.25 forKey:@"inputBleedOpacity"];
        CGColorRef whiteFill = CGColorCreateGenericRGB(1.0, 1.0, 1.0, 0.36);
        CGColorRef shadowCol = CGColorCreateGenericRGB(0.0, 0.0, 0.0, 0.25);
        [gf setValue:(__bridge id)whiteFill forKey:@"inputFaceColorMatrixFillColor"];
        [gf setValue:@1.0 forKey:@"inputFaceOpacity"];
        [gf setValue:@0.18 forKey:@"inputFaceColorMatrixBlack"];
        [gf setValue:@1.04 forKey:@"inputFaceColorMatrixWhite"];
        [gf setValue:@1.18 forKey:@"inputFaceColorMatrixSaturation"];
        [gf setValue:@0.65 forKey:@"inputKeyFillHighlightAmount"];
        [gf setValue:@(0.785) forKey:@"inputKeyFillHighlightAngle"];
        [gf setValue:@12.0 forKey:@"inputKeyFillHighlightHeight"];
        [gf setValue:@1.8 forKey:@"inputKeyFillHighlightSpread"];
        [gf setValue:@1.8 forKey:@"inputKeyFillHighlightSpreadSDR"];
        [gf setValue:@0.5 forKey:@"inputKeyFillHighlightColorBias"];
        [gf setValue:(__bridge id)shadowCol forKey:@"inputShadowColorMatrixFillColor"];
        [gf setValue:@0.22 forKey:@"inputShadowOpacity"];
        [gf setValue:@0.28 forKey:@"inputShadowAmount"];
        [gf setValue:@10.0 forKey:@"inputShadowHeight"];
        [gf setValue:@14.0 forKey:@"inputShadowRadius"];
        [gf setValue:@10.0 forKey:@"inputShadowBlurRadius"];
        [gf setValue:[NSValue valueWithPoint:NSMakePoint(0, -6)] forKey:@"inputShadowOffset"];
        [gf setValue:@YES forKey:@"inputClamp"];
        [gf setValue:@YES forKey:@"inputClampPreserveHue"];
        bd.filters = @[gf];
        [root addSublayer:bd];

        CALayer *hlLayer = [NSClassFromString(@"CASDFLayer") layer];
        hlLayer.frame = clockRect;
        id hlEff = [NSClassFromString(@"CASDFKeyFillHighlightEffect") new];
        CGColorRef keyCol = CGColorCreateGenericRGB(1.0, 1.0, 1.0, 0.55);
        CGColorRef fillCol = CGColorCreateGenericRGB(1.0, 1.0, 1.0, 0.25);
        [hlEff setValue:(__bridge id)keyCol forKey:@"keyColor"];
        [hlEff setValue:(__bridge id)fillCol forKey:@"fillColor"];
        [hlEff setValue:@(0.785) forKey:@"keyAngle"];
        [hlEff setValue:@(-2.356) forKey:@"fillAngle"];
        [hlEff setValue:@9.0 forKey:@"keyHeight"];
        [hlEff setValue:@9.0 forKey:@"fillHeight"];
        [hlEff setValue:@0.55 forKey:@"keyAmount"];
        [hlEff setValue:@0.28 forKey:@"fillAmount"];
        [hlEff setValue:@2.2 forKey:@"keySpread"];
        [hlEff setValue:@2.2 forKey:@"fillSpread"];
        [hlLayer setValue:hlEff forKey:@"effect"];
        hlLayer.compositingFilter = @"plusL";
        CALayer *elem2 = [NSClassFromString(@"CASDFElementLayer") layer];
        elem2.frame = hlLayer.bounds;
        [elem2 setValue:@"contents" forKey:@"mode"];
        [elem2 setValue:@(-30.0) forKey:@"contentsZeroValueDistance"];
        [elem2 setValue:@(30.0) forKey:@"contentsOneValueDistance"];
        elem2.contents = (__bridge id)cfield;
        elem2.contentsScale = 1.0;
        [hlLayer addSublayer:elem2];
        [root addSublayer:hlLayer];
        CGColorRelease(whiteFill); CGColorRelease(shadowCol);
        CGColorRelease(keyCol); CGColorRelease(fillCol);

        printf("glass_text variant=clock glyph=12:00 field=%zux%zu bpc=%zu bpp=%zu zero=-30 one=30 effects=2\n",
               CGImageGetWidth(cfield), CGImageGetHeight(cfield), CGImageGetBitsPerComponent(cfield),
               CGImageGetBitsPerPixel(cfield));
        if (out) {
            clockRequire(clockWriteImage(cglyph, [out stringByAppendingPathComponent:@"glyph.png"]), "export glyph");
            CFDataRef bytes = CGDataProviderCopyData(CGImageGetDataProvider(cfield));
            clockRequire(bytes != nullptr, "read generated field bytes");
            bool ok = [(__bridge NSData *)bytes writeToFile:[out stringByAppendingPathComponent:@"field.raw"] atomically:YES];
            CFRelease(bytes);
            clockRequire(ok, "export field bytes");
        }
        CGImageRelease(cglyph);
        return;
    }
    NSArray *effects = clockEffects(variant);
    for (id effect in effects) {
        CALayer *sdf = [NSClassFromString(@"CASDFLayer") layer];
        sdf.frame = root.bounds;
        [sdf setValue:effect forKey:@"effect"];
        CALayer *element = [NSClassFromString(@"CASDFElementLayer") layer];
        element.frame = CGRectMake((root.bounds.size.width - 640) / 2,
                                   (root.bounds.size.height - 240) / 2, 640, 240);
        // kCASDFElementLayerModeContents = "contents" (not "distanceField", which falls back to "bounds" white box).
        [element setValue:@"contents" forKey:@"mode"];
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
    // Flip vertically for PNG so CARenderer's bottom-left origin renders right-side up in viewers.
    NSMutableData *flipped = [NSMutableData dataWithLength:w * h * 4];
    const uint8_t *src = (const uint8_t *)IOSurfaceGetBaseAddress(surface);
    uint8_t *dst = (uint8_t *)flipped.mutableBytes;
    for (size_t y = 0; y < h; ++y)
        std::memcpy(dst + y * w * 4, src + (h - 1 - y) * row, w * 4);
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef c = CGBitmapContextCreate(dst, w, h, 8, w * 4, cs,
                                          kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst);
    CGColorSpaceRelease(cs);
    CGImageRef img = c ? CGBitmapContextCreateImage(c) : nullptr;
    bool ok = clockWriteImage(img, [out stringByAppendingPathComponent:@"result.png"]);
    NSMutableData *packed = [NSMutableData dataWithCapacity:w * h * 4];
    for (size_t y = 0; y < h; ++y)
        [packed appendBytes:src + y * row length:w * 4];
    ok = [packed writeToFile:[out stringByAppendingPathComponent:@"result.bgra"] atomically:YES] && ok;
    if (img) CGImageRelease(img);
    if (c) CGContextRelease(c);
    IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, nullptr);
    return ok;
}
