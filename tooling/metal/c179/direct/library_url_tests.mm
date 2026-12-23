/* SPDX-License-Identifier: MIT */
// Host test for DirectLibraryURL.inc: the Direct device reads a library URL the way Apple's device does.
// Failure shape (2026-12-22, installed Step 3.6.88): Espresso's GPU engine passes
// [NSURL URLWithString:@"/System/.../default.metallib"] (no scheme); reading it with
// +[NSData dataWithContentsOfURL:] failed with NSURLErrorUnsupportedURL, so Core ML and Vision failed on the GPU.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "DirectLibraryURL.inc"

#include <cstdio>
#include <cstdlib>
#include <unistd.h>

static int failures = 0;

static void check(bool ok, const char* what)
{
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok)
        ++failures;
}

int main()
{
    @autoreleasepool {
        NSString* dir = [NSTemporaryDirectory() stringByAppendingPathComponent:
                         [NSString stringWithFormat:@"piano-library-url-%d", getpid()]];
        [NSFileManager.defaultManager createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
        NSString* path = [dir stringByAppendingPathComponent:@"default.metallib"];
        NSString* spaced = [dir stringByAppendingPathComponent:@"with space.metallib"];
        NSData* payload = [@"MTLB library bytes" dataUsingEncoding:NSUTF8StringEncoding];
        check([payload writeToFile:path atomically:NO] && [payload writeToFile:spaced atomically:NO], "fixture files written");

        NSError* error = nil;
        NSURL* schemeless = [NSURL URLWithString:path];
        check(schemeless && !schemeless.isFileURL, "fixture: Espresso's URL form has no scheme");
        NSData* bytes = directLibraryURLBytes(schemeless, &error);
        check([bytes isEqualToData:payload] && !error, "scheme-less absolute URL reads the file (the Espresso case)");

        // The failure shape this replaces; informational, Foundation decides it.
        NSError* old = nil;
        NSData* before = [NSData dataWithContentsOfURL:schemeless options:0 error:&old];
        std::printf("note dataWithContentsOfURL on the scheme-less URL: %s (%s %ld)\n", before ? "data" : "nil",
                    old.domain.UTF8String ?: "-", (long)old.code);

        error = nil;
        check([directLibraryURLBytes([NSURL fileURLWithPath:path], &error) isEqualToData:payload] && !error, "file URL reads the file");
        error = nil;
        check([directLibraryURLBytes([NSURL fileURLWithPath:spaced], &error) isEqualToData:payload] && !error,
              "file URL with a space in the name reads the file");

        error = nil;
        NSURL* relative = [NSURL URLWithString:@"./Frameworks/Espresso.framework/Versions/A/Resources/piano-missing.metallib"];
        check(!directLibraryURLBytes(relative, &error) && error, "relative URL to a missing file: nil with an error");

        error = nil;
        check(!directLibraryURLBytes(nil, &error) && [error.domain isEqualToString:MTLLibraryErrorDomain] &&
              error.code == MTLLibraryErrorFileNotFound, "nil URL: MTLLibraryErrorDomain / FileNotFound");
        check(!directLibraryURLBytes(nil, nullptr), "nil URL without an error pointer");

        // Parity with Apple's device for the URL forms Espresso uses, where this Mac has the system library.
        NSString* espresso = [[[NSBundle bundleWithPath:@"/System/Library/PrivateFrameworks/Espresso.framework"] bundlePath]
                              stringByAppendingString:@"/Versions/Current/Resources/default.metallib"];
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (device && [NSFileManager.defaultManager fileExistsAtPath:espresso]) {
            NSURL* forms[] = {[NSURL URLWithString:espresso], [NSURL fileURLWithPath:espresso],
                              [NSURL URLWithString:@"./Frameworks/Espresso.framework/Versions/A/Resources/default.metallib"]};
            const char* names[] = {"scheme-less absolute", "file", "relative missing"};
            for (unsigned i = 0; i < 3; ++i) {
                NSError* appleError = nil;
                id<MTLLibrary> apple = [device newLibraryWithURL:forms[i] error:&appleError];
                const bool ours = directLibraryURLBytes(forms[i], nullptr) != nil;
                char what[160];
                std::snprintf(what, sizeof(what), "parity with %s for the %s URL (Apple %s, ours %s)", device.name.UTF8String,
                              names[i], apple ? "library" : "nil", ours ? "bytes" : "nil");
                check((apple != nil) == ours, what);
            }
        } else {
            std::printf("skip Apple parity: no system device or no Espresso default.metallib on this Mac\n");
        }
        [NSFileManager.defaultManager removeItemAtPath:dir error:nil];
    }
    std::printf("library-url-tests: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
