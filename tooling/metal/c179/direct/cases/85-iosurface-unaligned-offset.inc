/* SPDX-License-Identifier: MIT */
// dm-85: Non-64B-aligned multi-plane IOSurface offset staging
// (Photos 4x '444f' plane=1 1347x842 RG8Unorm bpr=2704 offset=1145120 alloc=3421888).

namespace dm85Fixture {

void run(id<MTLDevice> device, id<MTLLibrary> graphics)
{
    const size_t yPitch = 1360;
    const size_t uvPitch = 2704;
    const size_t h = 842;
    const size_t uvOffset = yPitch * h;  // 1,145,120 (% 64 == 32)
    const size_t uvSize = uvPitch * h;   // 2,276,768
    const size_t totalAlloc = uvOffset + uvSize;  // 3,421,888 exact
    require(uvOffset == 1145120 && totalAlloc == 3421888, "dm85 Photos 444f plane math");

    auto properties = @{
        (__bridge NSString*)kIOSurfaceWidth: @1347,
        (__bridge NSString*)kIOSurfaceHeight: @(h),
        (__bridge NSString*)kIOSurfacePixelFormat: @((OSType)'444f'),
        (__bridge NSString*)kIOSurfacePlaneInfo: @[
            @{
                (__bridge NSString*)kIOSurfacePlaneWidth: @1347,
                (__bridge NSString*)kIOSurfacePlaneHeight: @(h),
                (__bridge NSString*)kIOSurfacePlaneBytesPerElement: @1,
                (__bridge NSString*)kIOSurfacePlaneBytesPerRow: @(yPitch),
                (__bridge NSString*)kIOSurfacePlaneSize: @(uvOffset),
                (__bridge NSString*)kIOSurfacePlaneOffset: @0,
            },
            @{
                (__bridge NSString*)kIOSurfacePlaneWidth: @1347,
                (__bridge NSString*)kIOSurfacePlaneHeight: @(h),
                (__bridge NSString*)kIOSurfacePlaneBytesPerElement: @2,
                (__bridge NSString*)kIOSurfacePlaneBytesPerRow: @(uvPitch),
                (__bridge NSString*)kIOSurfacePlaneSize: @(uvSize),
                (__bridge NSString*)kIOSurfacePlaneOffset: @(uvOffset),
            },
        ],
    };
    IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
    require(surf != nullptr && IOSurfaceGetPlaneCount(surf) == 2, "dm85 444f IOSurfaceCreate");

    // Seed distinctive bytes on plane 0 and plane 1.
    require(IOSurfaceLock(surf, 0, nullptr) == kIOReturnSuccess, "dm85 lock init");
    auto* base = static_cast<uint8_t*>(IOSurfaceGetBaseAddress(surf));
    const ptrdiff_t realOffset = static_cast<const uint8_t*>(IOSurfaceGetBaseAddressOfPlane(surf, 1)) - base;
    require(realOffset == ptrdiff_t(uvOffset), "dm85 plane 1 offset must stay 1145120 (% 64 == 32)");
    std::memset(base, 0x33, uvOffset);
    auto* p1 = base + uvOffset;
    for (size_t row = 0; row < h; ++row) {
        std::memset(p1 + row * uvPitch, 0x55, uvPitch);
        p1[row * uvPitch + 0] = uint8_t(row & 0xffu);
        p1[row * uvPitch + 1] = uint8_t((row >> 8) & 0xffu);
        p1[row * uvPitch + 1346 * 2 + 0] = 0xaau;
        p1[row * uvPitch + 1346 * 2 + 1] = 0xbbu;
    }
    require(IOSurfaceUnlock(surf, 0, nullptr) == kIOReturnSuccess, "dm85 unlock init");

    @autoreleasepool {
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG8Unorm
                                                                        width:1347 height:h mipmapped:NO];
        desc.usage = MTLTextureUsageShaderRead;
        desc.storageMode = MTLStorageModeManaged;
        id<MTLTexture> chroma = [device newTextureWithDescriptor:desc iosurface:surf plane:1];
        require(chroma != nil, "dm85 Photos 444f plane 1 RG8Unorm import refused");
        require(chroma.width == 1347 && chroma.height == h &&
                chroma.bufferOffset == uvOffset && chroma.bufferBytesPerRow == uvPitch,
                "dm85 plane 1 geometry mismatch");

        // CPU readback of the last logical texel must match the seeded 0xaa, 0xbb.
        uint8_t tail[2]{};
        [chroma getBytes:tail bytesPerRow:2 fromRegion:MTLRegionMake2D(1346, h - 1, 1, 1) mipmapLevel:0];
        require(tail[0] == 0xaau && tail[1] == 0xbbu, "dm85 getBytes last logical texel mismatch");

        // Sample the unaligned-offset plane in a render pass (triggers linear repack into
        // a 64B-aligned offset=0 shadow without faulting or touching plane 0).
        auto* rtDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                          width:16 height:16 mipmapped:NO];
        rtDesc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        rtDesc.storageMode = MTLStorageModeShared;
        id<MTLTexture> target = [device newTextureWithDescriptor:rtDesc];
        require(target != nil, "dm85 render target");
        auto pipeline = renderPipeline(device, graphics, MTLPixelFormatBGRA8Unorm, false, false, false);
        auto queue = [device newCommandQueue];
        auto cb = [queue commandBuffer];
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        auto enc = [cb renderCommandEncoderWithDescriptor:pass];
        require(enc != nil, "dm85 render encoder");
        [enc setRenderPipelineState:pipeline];
        [enc setFragmentTexture:chroma atIndex:0];
        [enc setVertexBuffer:[device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared]
                      offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        finish(cb);

        // Also test rendering INTO an unaligned-offset plane (exercises stage_edges IOVA alignment guard).
        auto* rtChromaDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG8Unorm
                                                                                width:16 height:16 mipmapped:NO];
        rtChromaDesc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        rtChromaDesc.storageMode = MTLStorageModeShared;
        id<MTLTexture> chromaRt = [device newTextureWithDescriptor:rtChromaDesc iosurface:surf plane:1];
        require(chromaRt != nil, "dm85 unaligned-offset render target import refused");
        auto cb2 = [queue commandBuffer];
        auto pass2 = [MTLRenderPassDescriptor renderPassDescriptor];
        pass2.colorAttachments[0].texture = chromaRt;
        pass2.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass2.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass2.colorAttachments[0].clearColor = MTLClearColorMake(0.5, 0.25, 0.0, 1.0);
        auto enc2 = [cb2 renderCommandEncoderWithDescriptor:pass2];
        require(enc2 != nil, "dm85 render encoder on unaligned-offset target");
        [enc2 endEncoding];
        finish(cb2);

        // Confirm plane 0 sentinel bytes remained untouched.
        require(IOSurfaceLock(surf, kIOSurfaceLockReadOnly, nullptr) == kIOReturnSuccess, "dm85 lock verify");
        const auto* checkBase = static_cast<const uint8_t*>(IOSurfaceGetBaseAddress(surf));
        require(checkBase[uvOffset - 1] == 0x33, "dm85 unaligned-offset plane 1 render touched plane 0 sentinel");
        require(IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, nullptr) == kIOReturnSuccess, "dm85 unlock verify");
    }
    CFRelease(surf);
    puts("dm85 Photos 444f unaligned-offset linear repack passed");
}

} // namespace dm85Fixture

static void dm85(id<MTLDevice> device, char** argv)
{
    id<MTLLibrary> graphics = library(device, argv[2]);
    dm85Fixture::run(device, graphics);
}
