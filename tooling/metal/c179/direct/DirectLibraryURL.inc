/* SPDX-License-Identifier: MIT */
// Reading the file behind a Metal library URL the way Apple's device does.
//
// -[_MTLDevice newLibraryWithURL:error:] (Metal, macOS 27.3) takes the URL's fileSystemRepresentation
// as a path: a URL without a scheme is a file path to it, and only a URL with no file-system
// representation is refused ("Invalid file url", MTLLibraryErrorDomain, MTLLibraryErrorFileNotFound).
// Espresso's GPU engine (-[EspressoMetalKernelsCache lazySetup]) hands exactly such URLs,
// [NSURL URLWithString:@"/System/Library/PrivateFrameworks/Espresso.framework/.../default.metallib"].
// +[NSData dataWithContentsOfURL:] sends a scheme-less URL to the URL loading system instead, which
// fails with NSURLErrorUnsupportedURL (-1002); every candidate then failed and Core ML / Vision threw
// "Failed creating a default shader library! GPU mode won't work" on the GPU path (2026-12-22).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

static NSData* directLibraryURLBytes(NSURL* url, NSError** error)
{
    const char* path = url ? url.fileSystemRepresentation : nullptr;
    if (!path || !*path) {
        if (error)
            *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorFileNotFound
                                     userInfo:@{NSLocalizedDescriptionKey: @"Invalid file url"}];
        return nil;
    }
    return [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:path] options:0 error:error];
}
