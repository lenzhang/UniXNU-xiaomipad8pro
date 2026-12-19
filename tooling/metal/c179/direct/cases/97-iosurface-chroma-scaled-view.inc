/* SPDX-License-Identifier: MIT */
// dm-97: a packed-video chroma plane seen through a wider colour element.
// A decoder stores an interleaved chroma plane two pairs per element: a 4-byte
// colour view whose width is the plane width scaled by the element ratio (960
// pairs of 2 bytes -> 480 elements of 4 bytes on the same 1920-byte rows).
// The view is accepted when its bytes-per-element is an integer multiple of
// the plane's and it stays inside the plane's width, height and allocation.

namespace dm97Fixture {

// The bytes the backing buffer of a Direct texture owns.
uint64_t backingLength(id<MTLTexture> texture)
{
    id backing = ((id (*)(id, SEL))objc_msgSend)((id)texture, @selector(buffer));
    require(backing != nil, "dm97 Direct texture lost its backing buffer");
    return ((size_t (*)(id, SEL))objc_msgSend)(backing, @selector(length));
}

NSDictionary* plane(unsigned w, unsigned h, unsigned bpe, unsigned bpr, unsigned offset, unsigned size)
{
    return @{(__bridge NSString*)kIOSurfacePlaneWidth: @(w),
             (__bridge NSString*)kIOSurfacePlaneHeight: @(h),
             (__bridge NSString*)kIOSurfacePlaneBytesPerElement: @(bpe),
             (__bridge NSString*)kIOSurfacePlaneBytesPerRow: @(bpr),
             (__bridge NSString*)kIOSurfacePlaneOffset: @(offset),
             (__bridge NSString*)kIOSurfacePlaneSize: @(size)};
}

IOSurfaceRef makeSurface(NSDictionary* properties, size_t planes)
{
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
    require(surface && IOSurfaceGetPlaneCount(surface) == planes && IOSurfaceGetBaseAddress(surface),
            "dm97 IOSurfaceCreate");
    return surface;
}

MTLTextureDescriptor* descriptor(MTLPixelFormat format, unsigned w, unsigned h,
                                 MTLTextureUsage usage, MTLStorageMode storage)
{
    auto* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:w height:h mipmapped:NO];
    d.usage = usage;
    d.storageMode = storage;
    return d;
}

// A 1920x1080 two-plane picture as the field reported it: luma rows of 1920
// bytes, then the interleaved chroma plane at offset 2212352 on the same rows.
constexpr unsigned lumaWidth = 1920, lumaHeight = 1080, chromaWidth = 960, chromaHeight = 540, pitch = 1920;
constexpr size_t lumaBytes = size_t(pitch) * lumaHeight;
constexpr size_t chromaOffset = 2212352;
constexpr size_t chromaBytes = size_t(pitch) * chromaHeight;
constexpr size_t allocation = 3322144;

IOSurfaceRef picture()
{
    return makeSurface(@{
        (__bridge NSString*)kIOSurfaceWidth: @(lumaWidth),
        (__bridge NSString*)kIOSurfaceHeight: @(lumaHeight),
        (__bridge NSString*)kIOSurfacePixelFormat: @((OSType)'420v'),
        (__bridge NSString*)kIOSurfaceAllocSize: @(allocation),
        (__bridge NSString*)kIOSurfacePlaneInfo:
            @[plane(lumaWidth, lumaHeight, 1, pitch, 0, unsigned(lumaBytes)),
              plane(chromaWidth, chromaHeight, 2, pitch, unsigned(chromaOffset), unsigned(chromaBytes))],
    }, 2);
}

// The accepted shape: the view's geometry, the plane it owns, and a full write
// through it that replaces the chroma rows and nothing else.
void acceptedShape(id<MTLDevice> device)
{
    const auto cache = [(id)device directIOSurfaceImportCacheCount];
    auto surface = picture();
    auto* bytes = static_cast<uint8_t*>(IOSurfaceGetBaseAddress(surface));
    std::memset(bytes, 0x5a, allocation);
    @autoreleasepool {
        id<MTLTexture> view = [device newTextureWithDescriptor:
            descriptor(MTLPixelFormatRGBA8Uint, 480, 540, MTLTextureUsageShaderWrite, MTLStorageModeManaged)
                                   iosurface:surface plane:1];
        require(view != nil, "dm97(a) a 4-byte colour view at the scaled width 480 over the 960-pair chroma plane was refused");
        require(view.width == 480 && view.height == 540 && view.pixelFormat == MTLPixelFormatRGBA8Uint &&
                view.bufferOffset == chromaOffset && view.bufferBytesPerRow == pitch,
                "dm97(a) the scaled view keeps the plane's origin and rows");
        const auto owned = [(id)view renderSurface:0 slice:0];
        require(owned.memory.offset == chromaOffset && owned.memory.length == chromaBytes &&
                owned.layer_bytes == chromaBytes && owned.row_pitch == pitch && !owned.flags.buffer,
                "dm97(a) the scaled view owns exactly the chroma plane");
        require(backingLength(view) == chromaOffset + chromaBytes,
                "dm97(a) the scaled view claims neither the luma plane nor the allocation tail");
        require([(id)device directIOSurfaceImportCacheCount] == cache + 1, "dm97(a) one import for the surface");

        std::vector<uint8_t> image(chromaBytes);
        for (size_t i = 0; i < image.size(); ++i)
            image[i] = uint8_t(i * 7 + 1);
        [view replaceRegion:MTLRegionMake2D(0, 0, 480, 540) mipmapLevel:0 withBytes:image.data() bytesPerRow:pitch];
        require(std::memcmp(bytes + chromaOffset, image.data(), chromaBytes) == 0,
                "dm97(a) the write did not land on the chroma rows with the plane's pitch");
        const auto untouched = [](uint8_t b) { return b == 0x5a; };
        require(std::all_of(bytes, bytes + chromaOffset, untouched), "dm97(a) the write touched the luma plane");
        require(std::all_of(bytes + chromaOffset + chromaBytes, bytes + allocation, untouched),
                "dm97(a) the write touched the bytes past the chroma plane");
    }
    CFRelease(surface);
}

void run(id<MTLDevice> device)
{
    const auto write = [](MTLPixelFormat format, unsigned w, unsigned h) {
        return descriptor(format, w, h, MTLTextureUsageShaderWrite, MTLStorageModeManaged);
    };
    const auto four = MTLPixelFormatRGBA8Uint;

    // (a) The accepted shape, from the field geometry.
    acceptedShape(device);

    // (b) The width is the scaled one. On the picture 481 is one element past it.
    {
        auto surface = picture();
        require([device newTextureWithDescriptor:write(four, 481, 540) iosurface:surface plane:1] == nil,
                "dm97(b) one element past the scaled width must be refused");
        CFRelease(surface);
    }
    {
        // 64 pairs of 2 bytes on padded 256-byte rows, for every 8-bit packing:
        // the unscaled 64-element 4-byte row still fits the pitch, so only the
        // scaled width bounds it.
        const OSType codes[] = {'420v', '420f', 'NV12'};
        for (const auto code : codes) {
            auto surface = makeSurface(@{
                (__bridge NSString*)kIOSurfaceWidth: @128, (__bridge NSString*)kIOSurfaceHeight: @64,
                (__bridge NSString*)kIOSurfacePixelFormat: @(code), (__bridge NSString*)kIOSurfaceAllocSize: @65536,
                (__bridge NSString*)kIOSurfacePlaneInfo:
                    @[plane(128, 64, 1, 256, 0, 16384), plane(64, 32, 2, 256, 32768, 8192)]}, 2);
            @autoreleasepool {
                require([device newTextureWithDescriptor:write(four, 64, 32) iosurface:surface plane:1] == nil,
                        "dm97(b) the unscaled width must be refused even where its row fits the padded pitch");
                require([device newTextureWithDescriptor:write(four, 33, 32) iosurface:surface plane:1] == nil,
                        "dm97(b) one element past the scaled width on a padded pitch must be refused");
                id<MTLTexture> view = [device newTextureWithDescriptor:write(four, 32, 32) iosurface:surface plane:1];
                require(view != nil && view.width == 32 && view.bufferOffset == 32768 && view.bufferBytesPerRow == 256,
                        "dm97(b) the 32-element view over the 64-pair plane was refused");
                const auto owned = [(id)view renderSurface:0 slice:0];
                require(owned.memory.offset == 32768 && owned.memory.length == 8192 && backingLength(view) == 40960,
                        "dm97(b) the scaled view on a padded pitch owns exactly the chroma plane");
            }
            CFRelease(surface);
        }
    }

    // (c) The height is the plane's.
    {
        auto surface = picture();
        require([device newTextureWithDescriptor:write(four, 480, 541) iosurface:surface plane:1] == nil,
                "dm97(c) a row past the chroma plane height must be refused");
        CFRelease(surface);
    }

    // (d) The allocation bounds the view. The chroma plane's last row ends at
    // the allocation: a full write-sized view ends exactly there, and neither
    // one element more in that row nor one row more is accepted.
    {
        constexpr size_t end = 32768 + 256 * 31 + 128;
        auto surface = makeSurface(@{
            (__bridge NSString*)kIOSurfaceWidth: @128, (__bridge NSString*)kIOSurfaceHeight: @64,
            (__bridge NSString*)kIOSurfacePixelFormat: @((OSType)'420v'), (__bridge NSString*)kIOSurfaceAllocSize: @(end),
            (__bridge NSString*)kIOSurfacePlaneInfo:
                @[plane(128, 64, 1, 256, 0, 16384), plane(64, 32, 2, 256, 32768, unsigned(end - 32768))]}, 2);
        @autoreleasepool {
            id<MTLTexture> view = [device newTextureWithDescriptor:write(four, 32, 32) iosurface:surface plane:1];
            require(view != nil, "dm97(d) the view that ends exactly at the allocation was refused");
            const auto owned = [(id)view renderSurface:0 slice:0];
            require(backingLength(view) == end && owned.memory.offset == 32768 &&
                    owned.memory.length == end - 32768 && owned.memory.offset + owned.memory.length == end,
                    "dm97(d) the view claims bytes past the allocation");
            require([device newTextureWithDescriptor:write(four, 33, 32) iosurface:surface plane:1] == nil,
                    "dm97(d) one element past the allocation end must be refused");
            require([device newTextureWithDescriptor:write(four, 32, 33) iosurface:surface plane:1] == nil,
                    "dm97(d) one row past the allocation end must be refused");
        }
        CFRelease(surface);
    }
    {
        auto surface = picture();
        @autoreleasepool {
            id<MTLTexture> view = [device newTextureWithDescriptor:write(four, 480, 539) iosurface:surface plane:1];
            require(view != nil && backingLength(view) == chromaOffset + chromaBytes,
                    "dm97(d) the view that stops one row short was refused or claims past the plane");
            const auto owned = [(id)view renderSurface:0 slice:0];
            require(owned.memory.length == pitch * 539, "dm97(d) the view owns the rows it covers");
        }
        CFRelease(surface);
    }

    // (e) The rule is by bytes-per-element, not a format list: every colour
    // element at the width its ratio scales the plane to.
    {
        auto surface = picture();
        @autoreleasepool {
            const MTLPixelFormat fourByte[] = {MTLPixelFormatRGBA8Unorm, MTLPixelFormatBGRA8Unorm, MTLPixelFormatR32Uint,
                                               MTLPixelFormatR32Float, MTLPixelFormatRG16Unorm,
                                               MTLPixelFormatRGBA8Unorm_sRGB, MTLPixelFormatRGB10A2Unorm,
                                               MTLPixelFormatRG11B10Float};
            for (const auto format : fourByte) {
                id<MTLTexture> view = [device newTextureWithDescriptor:write(format, 480, 540) iosurface:surface plane:1];
                require(view != nil && view.bufferOffset == chromaOffset && view.bufferBytesPerRow == pitch,
                        "dm97(e) a 4-byte colour element at the scaled width was refused");
            }
            const MTLPixelFormat eightByte[] = {MTLPixelFormatRGBA16Uint, MTLPixelFormatRG32Uint, MTLPixelFormatRGBA16Float};
            for (const auto format : eightByte) {
                id<MTLTexture> view = [device newTextureWithDescriptor:write(format, 240, 540) iosurface:surface plane:1];
                require(view != nil && view.bufferOffset == chromaOffset && view.bufferBytesPerRow == pitch,
                        "dm97(e) an 8-byte colour element at the scaled width was refused");
                require([device newTextureWithDescriptor:write(format, 241, 540) iosurface:surface plane:1] == nil,
                        "dm97(e) an 8-byte colour element one past the scaled width must be refused");
            }
            id<MTLTexture> wide = [device newTextureWithDescriptor:write(MTLPixelFormatRGBA32Uint, 120, 540)
                                                          iosurface:surface plane:1];
            require(wide != nil && wide.bufferOffset == chromaOffset,
                    "dm97(e) a 16-byte colour element at the scaled width was refused");
            require([device newTextureWithDescriptor:write(MTLPixelFormatRGBA32Uint, 121, 540) iosurface:surface plane:1] == nil,
                    "dm97(e) a 16-byte colour element one past the scaled width must be refused");

            // What the rule does not admit is unchanged: a 1-byte element is
            // not a multiple of the 2-byte pair, and depth is not colour.
            require([device newTextureWithDescriptor:write(MTLPixelFormatR8Unorm, 960, 540) iosurface:surface plane:1] == nil,
                    "dm97(e) a 1-byte element over the 2-byte chroma pair must be refused");
            require([device newTextureWithDescriptor:write(MTLPixelFormatDepth32Float, 480, 540) iosurface:surface plane:1] == nil,
                    "dm97(e) a depth element over the chroma plane must be refused");
            id<MTLTexture> exact = [device newTextureWithDescriptor:write(MTLPixelFormatRG8Unorm, 960, 540)
                                                          iosurface:surface plane:1];
            require(exact != nil && exact.bufferOffset == chromaOffset && exact.bufferBytesPerRow == pitch,
                    "dm97(e) the plane's own element must still be accepted");
        }
        CFRelease(surface);
    }

    // (f) The ratio is against the plane's own element: an 8-byte element over
    // the 4-byte chroma pair of a 10-bit picture.
    {
        auto surface = makeSurface(@{
            (__bridge NSString*)kIOSurfaceWidth: @128, (__bridge NSString*)kIOSurfaceHeight: @64,
            (__bridge NSString*)kIOSurfacePixelFormat: @((OSType)'P010'), (__bridge NSString*)kIOSurfaceAllocSize: @24576,
            (__bridge NSString*)kIOSurfacePlaneInfo:
                @[plane(128, 64, 2, 256, 0, 16384), plane(64, 32, 4, 256, 16384, 8192)]}, 2);
        @autoreleasepool {
            id<MTLTexture> view = [device newTextureWithDescriptor:write(MTLPixelFormatRG32Uint, 32, 32)
                                                                 iosurface:surface plane:1];
            require(view != nil && view.bufferOffset == 16384 && view.bufferBytesPerRow == 256,
                    "dm97(f) an 8-byte element at the scaled width over the 4-byte chroma pair was refused");
            require([device newTextureWithDescriptor:write(MTLPixelFormatRG32Uint, 33, 32) iosurface:surface plane:1] == nil,
                    "dm97(f) an 8-byte element one past the scaled width over the 4-byte chroma pair must be refused");
        }
        CFRelease(surface);
    }

    puts("dm97 chroma-plane views through a wider colour element: accepted at the scaled width, bounded by width, height and allocation");
}

} // namespace dm97Fixture

static void dm97(id<MTLDevice> device, char** argv)
{
    (void)argv;
    dm97Fixture::run(device);
}
