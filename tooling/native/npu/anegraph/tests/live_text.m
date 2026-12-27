// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-only Vision text recognition on an in-memory, synthetic text line.
// No image files, user content, client registration or helper required.
// xcrun clang -fobjc-arc live_text.m -framework Vision -framework Foundation \
//     -framework CoreGraphics -framework CoreText -o live_text
#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreText/CoreText.h>
#import <Vision/Vision.h>

int main(void) {
    @autoreleasepool {
        NSString *expected = @"PIANO VISION PROBE";
        CGColorSpaceRef gray = CGColorSpaceCreateDeviceGray();
        CGContextRef ctx = CGBitmapContextCreate(NULL, 1000, 160, 8, 0, gray, (CGBitmapInfo)kCGImageAlphaNone);
        CGColorSpaceRelease(gray);
        if (!ctx) return 2;
        CGContextSetGrayFillColor(ctx, 1, 1);
        CGContextFillRect(ctx, CGRectMake(0, 0, 1000, 160));
        CTFontRef font = CTFontCreateWithName(CFSTR("Helvetica-Bold"), 74, NULL);
        NSDictionary *attrs = @{(__bridge NSString *)kCTFontAttributeName: (__bridge id)font};
        NSAttributedString *text = [[NSAttributedString alloc] initWithString:expected attributes:attrs];
        CTLineRef line = CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)text);
        CGContextSetTextPosition(ctx, 48, 52);
        CTLineDraw(line, ctx);
        CGImageRef image = CGBitmapContextCreateImage(ctx);
        CFRelease(line);
        CFRelease(font);
        CGContextRelease(ctx);
        if (!image) return 2;
        VNRecognizeTextRequest *request = [VNRecognizeTextRequest new];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        request.usesCPUOnly = YES;
#pragma clang diagnostic pop
        request.recognitionLevel = VNRequestTextRecognitionLevelFast;
        request.recognitionLanguages = @[@"en-US"];
        request.usesLanguageCorrection = NO;
        VNImageRequestHandler *handler = [[VNImageRequestHandler alloc] initWithCGImage:image options:@{}];
        CGImageRelease(image);
        NSError *error = nil;
        if (![handler performRequests:@[request] error:&error]) {
            fprintf(stderr, "Vision error %ld\n", (long)error.code);
            return 2;
        }
        NSMutableArray *words = [NSMutableArray array];
        for (VNRecognizedTextObservation *obs in request.results) {
            VNRecognizedText *word = [obs topCandidates:1].firstObject;
            if (word) [words addObject:word.string];
        }
        NSString *result = [words componentsJoinedByString:@" "];
        printf("Vision fast revision %lu input=[%s] output=[%s]\n",
               (unsigned long)request.revision, expected.UTF8String, result.UTF8String);
        return [expected isEqualToString:result] ? 0 : 1;
    }
}
