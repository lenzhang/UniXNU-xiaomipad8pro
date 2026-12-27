/* SPDX-License-Identifier: MIT */
// What Core ML's Espresso asks of a device and Direct already answers (the donor's a2860bf4 did not): a library at a URL
// without a scheme, and a buffer that is an IOSurface's own memory.
namespace localImports {

// The number of failures. `metallib` is any compiled library.
unsigned run(id<MTLDevice> device, const char* metallib)
{
    using glMixed::check;
    unsigned failures = 0;
    NSError* error = nil;
    NSURL* bare = [NSURL URLWithString:@(metallib)];
    require(bare && !bare.isFileURL && !bare.scheme, "local-imports: the URL has a scheme");
    id<MTLLibrary> library = [device newLibraryWithURL:bare error:&error];
    check(library.functionNames.count > 0, "a library loads from a URL without a scheme", failures);
    error = nil;
    check(![device newLibraryWithURL:[NSURL URLWithString:@"/no/such/library.metallib"] error:&error] && error,
          "a missing file is an error", failures);

    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)@{
        (__bridge id)kIOSurfaceWidth: @384, (__bridge id)kIOSurfaceHeight: @1, (__bridge id)kIOSurfaceBytesPerElement: @4});
    require(surface != nullptr, "local-imports: surface");
    @autoreleasepool {
        id<MTLBuffer> buffer = ((id (*)(id, SEL, IOSurfaceRef))objc_msgSend)(
            device, sel_registerName("newBufferWithIOSurface:"), surface);
        const auto of = (IOSurfaceRef(*)(id, SEL))objc_msgSend;
        check(buffer && buffer.contents == IOSurfaceGetBaseAddress(surface) && buffer.length >= 384 * 4 &&
                  of(buffer, sel_registerName("iosurface")) == surface,
              "a surface's buffer is the surface's memory", failures);
    }
    CFRelease(surface);
    printf("local-imports: %u failure(s)\n", failures);
    return failures;
}

} // namespace localImports
