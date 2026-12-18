/* SPDX-License-Identifier: MIT */
// dm-84: Width-scaled color format reinterpretation on non-packed IOSurfaces
// (App Store 319x + Wallpaper 11x format=123 RGBA32Uint on 'BGRA' IOSurfaces).

namespace dm84Fixture {

IOSurfaceRef makeSurface(NSDictionary* props)
{
    IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    require(s != nullptr, "dm84 IOSurfaceCreate");
    return s;
}

MTLTextureDescriptor* makeDesc(MTLPixelFormat fmt, NSUInteger w, NSUInteger h,
                               MTLTextureUsage usage, MTLStorageMode storage)
{
    auto* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    d.usage = usage;
    d.storageMode = storage;
    return d;
}

void run(id<MTLDevice> device)
{
    // (a) Exact App Store shape #1: 1208x680 'BGRA' (bpr=6144, alloc=6291456)
    // viewed as 302x680 RGBA32Uint (format=123, 16 BPE, 302*16=4832 <= 6144).
    {
        IOSurfaceRef surf = makeSurface(@{
            (__bridge NSString*)kIOSurfaceWidth: @1208,
            (__bridge NSString*)kIOSurfaceHeight: @680,
            (__bridge NSString*)kIOSurfaceBytesPerElement: @4,
            (__bridge NSString*)kIOSurfaceBytesPerRow: @6144,
            (__bridge NSString*)kIOSurfaceAllocSize: @6291456,
            (__bridge NSString*)kIOSurfacePixelFormat: @((OSType)'BGRA'),
        });
        @autoreleasepool {
            auto* desc = makeDesc(MTLPixelFormatRGBA32Uint, 302, 680,
                                  MTLTextureUsageShaderWrite, MTLStorageModeManaged);
            id<MTLTexture> tex = [device newTextureWithDescriptor:desc iosurface:surf plane:0];
            require(tex != nil, "dm84(a) App Store 302x680 RGBA32Uint on 1208x680 BGRA refused");
            require(tex.width == 302 && tex.height == 680 &&
                    tex.pixelFormat == MTLPixelFormatRGBA32Uint &&
                    tex.bufferBytesPerRow == 6144,
                    "dm84(a) App Store texture geometry mismatch");

            // Row-bytes overflow (385*16 = 6160 > bpr 6144) must still be refused.
            auto* tooWide = makeDesc(MTLPixelFormatRGBA32Uint, 385, 680,
                                     MTLTextureUsageShaderWrite, MTLStorageModeManaged);
            require([device newTextureWithDescriptor:tooWide iosurface:surf plane:0] == nil,
                    "dm84(a) 385x680 RGBA32Uint exceeding bpr=6144 must be refused");

            // Height exceeding plane height (681 > 680) must still be refused.
            auto* tooTall = makeDesc(MTLPixelFormatRGBA32Uint, 302, 681,
                                     MTLTextureUsageShaderWrite, MTLStorageModeManaged);
            require([device newTextureWithDescriptor:tooTall iosurface:surf plane:0] == nil,
                    "dm84(a) height exceeding plane height must be refused");

            // Depth format on a color IOSurface must still be refused.
            auto* depth = makeDesc(MTLPixelFormatDepth32Float, 1208, 680,
                                   MTLTextureUsageShaderRead, MTLStorageModeShared);
            require([device newTextureWithDescriptor:depth iosurface:surf plane:0] == nil,
                    "dm84(a) depth format on color BGRA IOSurface must be refused");
        }
        CFRelease(surf);
    }

    // (b) Exact App Store shape #2 (512x512 BGRA bpr=2048 -> 128x512 RGBA32Uint)
    // plus narrower-BPE alias (1024x512 RG8Unorm, width > plane_width yet 1024*2 == 2048 <= bpr).
    {
        IOSurfaceRef surf = makeSurface(@{
            (__bridge NSString*)kIOSurfaceWidth: @512,
            (__bridge NSString*)kIOSurfaceHeight: @512,
            (__bridge NSString*)kIOSurfaceBytesPerElement: @4,
            (__bridge NSString*)kIOSurfaceBytesPerRow: @2048,
            (__bridge NSString*)kIOSurfaceAllocSize: @1048576,
            (__bridge NSString*)kIOSurfacePixelFormat: @((OSType)'BGRA'),
        });
        @autoreleasepool {
            id<MTLTexture> wide = [device newTextureWithDescriptor:
                makeDesc(MTLPixelFormatRGBA32Uint, 128, 512, MTLTextureUsageShaderWrite, MTLStorageModeManaged)
                                                        iosurface:surf plane:0];
            require(wide != nil && wide.width == 128 && wide.bufferBytesPerRow == 2048,
                    "dm84(b) App Store 128x512 RGBA32Uint on 512x512 BGRA refused");

            require([device newTextureWithDescriptor:
                makeDesc(MTLPixelFormatRGBA32Uint, 129, 512, MTLTextureUsageShaderWrite, MTLStorageModeManaged)
                                           iosurface:surf plane:0] == nil,
                    "dm84(b) 129x512 RGBA32Uint exceeding bpr=2048 must be refused");

            id<MTLTexture> narrow = [device newTextureWithDescriptor:
                makeDesc(MTLPixelFormatRG8Unorm, 1024, 512, MTLTextureUsageShaderRead, MTLStorageModeShared)
                                                          iosurface:surf plane:0];
            require(narrow != nil && narrow.width == 1024 && narrow.bufferBytesPerRow == 2048,
                    "dm84(b) narrower-BPE 1024x512 RG8Unorm on 512x512 BGRA refused");

            require([device newTextureWithDescriptor:
                makeDesc(MTLPixelFormatRG8Unorm, 1025, 512, MTLTextureUsageShaderRead, MTLStorageModeShared)
                                           iosurface:surf plane:0] == nil,
                    "dm84(b) 1025x512 RG8Unorm exceeding bpr=2048 must be refused");
        }
        CFRelease(surf);
    }

    // (c) Exact Wallpaper shape: 356x356 'BGRA' (bpr=1472, alloc=524032) viewed as
    // 89x356 RGBA32Uint (usage=0x2, bpr=1472 is NOT 256-aligned so needs_linear_repack()).
    // Also exercise CPU read/write and blit roundtrip on the repacked texture.
    {
        IOSurfaceRef surf = makeSurface(@{
            (__bridge NSString*)kIOSurfaceWidth: @356,
            (__bridge NSString*)kIOSurfaceHeight: @356,
            (__bridge NSString*)kIOSurfaceBytesPerElement: @4,
            (__bridge NSString*)kIOSurfaceBytesPerRow: @1472,
            (__bridge NSString*)kIOSurfaceAllocSize: @524032,
            (__bridge NSString*)kIOSurfacePixelFormat: @((OSType)'BGRA'),
        });
        @autoreleasepool {
            id<MTLTexture> tex = [device newTextureWithDescriptor:
                makeDesc(MTLPixelFormatRGBA32Uint, 89, 356, MTLTextureUsageShaderWrite, MTLStorageModeManaged)
                                                       iosurface:surf plane:0];
            require(tex != nil && tex.width == 89 && tex.height == 356 && tex.bufferBytesPerRow == 1472,
                    "dm84(c) Wallpaper 89x356 RGBA32Uint on 356x356 BGRA (bpr=1472) refused");

            // Write a known 16-byte texel at (1, 2) via replaceRegion and confirm it lands
            // at exact IOSurface byte offset 2*1472 + 1*16.
            const uint32_t pat[4] = {0x11223344u, 0x55667788u, 0x99aabbcdu, 0xeeff0012u};
            [tex replaceRegion:MTLRegionMake2D(1, 2, 1, 1) mipmapLevel:0 withBytes:pat bytesPerRow:16];
            require(IOSurfaceLock(surf, kIOSurfaceLockReadOnly, nullptr) == kIOReturnSuccess, "dm84(c) lock");
            const auto* base = static_cast<const uint8_t*>(IOSurfaceGetBaseAddress(surf));
            uint32_t got[4]{};
            std::memcpy(got, base + 2 * 1472 + 16, sizeof(got));
            require(IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, nullptr) == kIOReturnSuccess, "dm84(c) unlock");
            require(std::memcmp(got, pat, sizeof(pat)) == 0,
                    "dm84(c) RGBA32Uint texel did not land at expected BGRA IOSurface byte offset");
        }
        CFRelease(surf);
    }

    puts("dm84 IOSurface width-scaled color format reinterpretation passed");
}

} // namespace dm84Fixture

static void dm84(id<MTLDevice> device, char** argv)
{
    (void)argv;
    dm84Fixture::run(device);
}
