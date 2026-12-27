/* SPDX-License-Identifier: MIT */

// Maps & Journal (VectorKit / Mac Catalyst) regression suite:
//   1. IOSurface sRGB / compatible copyClass views + derived pitch when bpr=0
//      + strict allocation bounds (never claim beyond IOSurfaceGetAllocSize).
//   2. (Extended in subsequent commits for visibilityResultBuffer, nil texture
//      logging, and Catalyst/VectorKit device selectors.)

namespace dm92Fixture {

void iosurfaceCases(id<MTLDevice> device, id<MTLLibrary> graphics)
{
    auto makeSurface = [](NSDictionary* props) -> IOSurfaceRef {
        IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)props);
        require(s != nullptr, "dm92 IOSurfaceCreate");
        return s;
    };

    // (a) Maps CAMetalLayer drawable shape: 2048x1538 single-plane BGRA
    // IOSurface (alloc = 2048*1538*4 = 12599296 exact, planes = 0),
    // MTLPixelFormatBGRA8Unorm_sRGB (81), usage=0x0, storage=managed.
    {
        IOSurfaceRef surf = makeSurface(@{
            (__bridge NSString*)kIOSurfaceWidth: @2048,
            (__bridge NSString*)kIOSurfaceHeight: @1538,
            (__bridge NSString*)kIOSurfaceBytesPerElement: @4,
            (__bridge NSString*)kIOSurfaceBytesPerRow: @8192,
            (__bridge NSString*)kIOSurfaceAllocSize: @12599296,
            (__bridge NSString*)kIOSurfacePixelFormat: @((OSType)'BGRA'),
        });
        @autoreleasepool {
            require(IOSurfaceGetPlaneCount(surf) == 0 && IOSurfaceGetAllocSize(surf) == 12599296,
                    "dm92(a) expected single-plane exact 12599296-byte BGRA surface");
            auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB
                                                                           width:2048 height:1538 mipmapped:NO];
            desc.usage = MTLTextureUsageUnknown;
            desc.storageMode = MTLStorageModeManaged;
            id<MTLTexture> tex = [device newTextureWithDescriptor:desc iosurface:surf plane:0];
            require(tex != nil, "dm92(a) CAMetalLayer 2048x1538 BGRA8Unorm_sRGB IOSurface refused");
            require(tex.width == 2048 && tex.height == 1538 &&
                    tex.pixelFormat == MTLPixelFormatBGRA8Unorm_sRGB &&
                    tex.bufferBytesPerRow == 8192,
                    "dm92(a) CAMetalLayer texture geometry mismatch");

            // Render-clear into this exact-row 1538 (non-multiple-of-4) target must succeed.
            auto queue = [device newCommandQueue];
            auto cb = [queue commandBuffer];
            auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = tex;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            pass.colorAttachments[0].clearColor = MTLClearColorMake(0.25, 0.5, 0.75, 1.0);
            auto enc = [cb renderCommandEncoderWithDescriptor:pass];
            require(enc != nil, "dm92(a) render encoder on 2048x1538 sRGB IOSurface failed");
            [enc endEncoding];
            finish(cb);

            // Oversized extent (2049x1538) must still be refused.
            auto* tooWide = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB
                                                                              width:2049 height:1538 mipmapped:NO];
            tooWide.storageMode = MTLStorageModeManaged;
            require([device newTextureWithDescriptor:tooWide iosurface:surf plane:0] == nil,
                    "dm92(a) oversized width on BGRA IOSurface must be refused");

            // Row-bytes overflow (2048 * 8 = 16384 > bpr 8192) must be refused,
            // while width-scaled 1024x768 RGBA16Float (1024 * 8 = 8192 <= bpr) fits.
            auto* badFmt = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                                             width:2048 height:1538 mipmapped:NO];
            badFmt.storageMode = MTLStorageModeShared;
            require([device newTextureWithDescriptor:badFmt iosurface:surf plane:0] == nil,
                    "dm92(a) 8-BPE format whose row bytes exceed bpr must be refused");
            auto* scaledFmt = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                                                width:1024 height:768 mipmapped:NO];
            scaledFmt.storageMode = MTLStorageModeShared;
            require([device newTextureWithDescriptor:scaledFmt iosurface:surf plane:0] != nil,
                    "dm92(a) width-scaled 1024x768 RGBA16Float fitting bpr=8192 must succeed");
        }
        CFRelease(surf);
    }

    // (b) VectorKit GGLImageCanvas::createRenderTarget IOSurfaceTexture shapes:
    // Maps 900x900 (bpr=3648, alloc=3648*912) and Journal 360x176 (bpr=1472, alloc=1472*176),
    // BGRA8Unorm_sRGB (81) on 'BGRA', plus 'RGBA' with RGBA8Unorm_sRGB (71).
    {
        struct Case { unsigned w, h, bpr, alloc; OSType fourcc; MTLPixelFormat fmt; const char* name; };
        const Case cases[] = {
            {900, 900, 3648, 3648 * 912, 'BGRA', MTLPixelFormatBGRA8Unorm_sRGB, "Maps 900x900"},
            {360, 176, 1472, 1472 * 176, 'BGRA', MTLPixelFormatBGRA8Unorm_sRGB, "Journal 360x176"},
            {64,  64,  256,  256 * 64,   'RGBA', MTLPixelFormatRGBA8Unorm_sRGB, "VectorKit RGBA sRGB"},
        };
        auto queue = [device newCommandQueue];
        for (const auto& c : cases) {
            IOSurfaceRef surf = makeSurface(@{
                (__bridge NSString*)kIOSurfaceWidth: @(c.w),
                (__bridge NSString*)kIOSurfaceHeight: @(c.h),
                (__bridge NSString*)kIOSurfaceBytesPerElement: @4,
                (__bridge NSString*)kIOSurfaceBytesPerRow: @(c.bpr),
                (__bridge NSString*)kIOSurfaceAllocSize: @(c.alloc),
                (__bridge NSString*)kIOSurfacePixelFormat: @(c.fourcc),
            });
            @autoreleasepool {
                auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:c.fmt
                                                                               width:c.w height:c.h mipmapped:NO];
                desc.usage = MTLTextureUsageRenderTarget;
                desc.storageMode = MTLStorageModeShared;
                id<MTLTexture> tex = [device newTextureWithDescriptor:desc iosurface:surf plane:0];
                require(tex != nil, c.name);
                require(tex.bufferBytesPerRow == c.bpr, "dm92(b) VectorKit surface pitch mismatch");
                auto pipeline = renderPipeline(device, graphics, c.fmt, false, false, false);
                auto cb = [queue commandBuffer];
                auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
                pass.colorAttachments[0].texture = tex;
                pass.colorAttachments[0].loadAction = MTLLoadActionClear;
                pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                auto enc = [cb renderCommandEncoderWithDescriptor:pass];
                require(enc != nil, "dm92(b) render encoder on VectorKit target failed");
                [enc setRenderPipelineState:pipeline];
                [enc setVertexBuffer:[device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared]
                              offset:0 atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding];
                finish(cb);
            }
            CFRelease(surf);
        }
    }

    // (c) IOSurface without bytesPerRow / geometry properties (allocSize-only,
    // so IOSurfaceGetBytesPerRow == 0, planes == 0): derive packed pitch while
    // keeping strict allocation bounds (64x64 fits 16384; 64x65 exceeds and fails).
    {
        IOSurfaceRef surf = makeSurface(@{
            (__bridge NSString*)kIOSurfaceAllocSize: @(64 * 64 * 4),
        });
        @autoreleasepool {
            require(IOSurfaceGetPlaneCount(surf) == 0 && IOSurfaceGetBytesPerRow(surf) == 0 &&
                    IOSurfaceGetAllocSize(surf) == 64 * 64 * 4,
                    "dm92(c) expected allocSize-only IOSurface with bpr=0");
            auto* fit = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB
                                                                          width:64 height:64 mipmapped:NO];
            fit.storageMode = MTLStorageModeShared;
            fit.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
            id<MTLTexture> tex = [device newTextureWithDescriptor:fit iosurface:surf plane:0];
            require(tex != nil, "dm92(c) allocSize-only bpr=0 surface that fits must succeed");
            require(tex.bufferBytesPerRow == 256, "dm92(c) derived row pitch must be 64*4=256");

            auto* tooTall = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB
                                                                              width:64 height:65 mipmapped:NO];
            tooTall.storageMode = MTLStorageModeShared;
            require([device newTextureWithDescriptor:tooTall iosurface:surf plane:0] == nil,
                    "dm92(c) texture exceeding allocSize on bpr=0 surface must be refused");
        }
        CFRelease(surf);
    }

    puts("dm92 IOSurface sRGB, VectorKit shapes and derived-pitch bounds passed");
}

void visibilityCases(id<MTLDevice> device, id<MTLLibrary> graphics)
{
    auto queue = [device newCommandQueue];
    auto pipeline = renderPipeline(device, graphics, MTLPixelFormatBGRA8Unorm_sRGB, false, false, false);
    auto vbuf = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    auto* texDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB
                                                                      width:64 height:64 mipmapped:NO];
    texDesc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    texDesc.storageMode = MTLStorageModeShared;
    auto target = [device newTextureWithDescriptor:texDesc];
    require(target != nil, "dm92 visibility render target");

    // (a) VectorKit unconditionally attaches an 8008-byte visibilityResultBuffer
    // to every render pass even when no occlusion queries run.
    auto visBuf = [device newBufferWithLength:8008 options:shared];
    require(visBuf != nil, "dm92 8008-byte visibilityResultBuffer");
    constexpr uint64_t kSentinel = 0xdeadbeefcafebabeULL;
    auto* slots = static_cast<uint64_t*>(visBuf.contents);
    for (size_t i = 0; i < 8008 / 8; ++i)
        slots[i] = kSentinel;

    {
        auto cb = [queue commandBuffer];
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.visibilityResultBuffer = visBuf;
        auto enc = [cb renderCommandEncoderWithDescriptor:pass];
        require(enc != nil, "dm92(a) pass with visibilityResultBuffer must be accepted");
        [enc setRenderPipelineState:pipeline];
        [enc setVertexBuffer:vbuf offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        finish(cb);
        require(slots[0] == kSentinel && slots[1] == kSentinel,
                "dm92(a) pass with disabled visibility mode must not clobber visibilityResultBuffer");
    }

    // (b) Active Boolean, Counting, and zero-draw occlusion queries at distinct
    // 8-byte offsets leave neighboring slots untouched.
    {
        auto cb = [queue commandBuffer];
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.visibilityResultBuffer = visBuf;
        auto enc = [cb renderCommandEncoderWithDescriptor:pass];
        require(enc != nil, "dm92(b) occlusion query encoder");
        [enc setRenderPipelineState:pipeline];
        [enc setVertexBuffer:vbuf offset:0 atIndex:0];

        // Slot 1 (offset 8): Boolean query with 1 passing draw -> 1.
        [enc setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:8];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];

        // Slot 2 (offset 16): Counting query with 2 passing draws -> >= 2.
        [enc setVisibilityResultMode:MTLVisibilityResultModeCounting offset:16];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];

        // Slot 3 (offset 24): Boolean query with 0 draws -> 0.
        [enc setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:24];
        [enc setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
        [enc endEncoding];
        finish(cb);

        require(slots[0] == kSentinel, "dm92(b) slot 0 untouched");
        require(slots[1] == 1, "dm92(b) boolean query expected 1");
        require(slots[2] >= 2, "dm92(b) counting query expected >= 2");
        require(slots[3] == 0, "dm92(b) zero-draw query expected 0");
        require(slots[4] == kSentinel, "dm92(b) slot 4 untouched");
    }

    // (c) Invalid visibility calls fail the command buffer cleanly.
    {
        // Enabled mode without visibilityResultBuffer.
        auto cb = [queue commandBuffer];
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        auto enc = [cb renderCommandEncoderWithDescriptor:pass];
        require(enc != nil, "dm92(c) encoder without visibility buffer");
        [enc setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:0];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        require(cb.status == MTLCommandBufferStatusError,
                "dm92(c) enabling visibility without buffer must fail CB");
    }
    {
        // Unaligned offset (4).
        auto cb = [queue commandBuffer];
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.visibilityResultBuffer = visBuf;
        auto enc = [cb renderCommandEncoderWithDescriptor:pass];
        require(enc != nil, "dm92(c) encoder for unaligned offset");
        [enc setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:4];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        require(cb.status == MTLCommandBufferStatusError,
                "dm92(c) unaligned visibility offset must fail CB");
    }
    {
        // Out-of-bounds offset (8008).
        auto cb = [queue commandBuffer];
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.visibilityResultBuffer = visBuf;
        auto enc = [cb renderCommandEncoderWithDescriptor:pass];
        require(enc != nil, "dm92(c) encoder for OOB offset");
        [enc setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:8008];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        require(cb.status == MTLCommandBufferStatusError,
                "dm92(c) OOB visibility offset must fail CB");
    }

    // (d) Apple1 must not select a render path that Direct can only refuse.
    // Every refused pass must also make its committed command buffer observably
    // fail: a recovery counter or frame rate alone can make black frames look healthy.
    require(![device supportsFamily:MTLGPUFamilyApple1],
            "dm92(d) Apple1 selects VectorKit's unsupported imageblock render path");
    auto checkRefusal = [&](MTLRenderPassDescriptor* pass, const char* expectedToken) {
        auto cb = [queue commandBuffer];
        require([cb renderCommandEncoderWithDescriptor:pass] == nil,
                "dm92(d) unsupported render pass feature must be refused");
        [cb commit];
        [cb waitUntilCompleted];
        require(cb.status == MTLCommandBufferStatusError && cb.error != nil,
                "dm92(d) refused pass must fail CB with error");
        const char* msg = cb.error.localizedDescription.UTF8String;
        require(msg && std::strstr(msg, expectedToken) != nullptr,
                expectedToken);
    };
    {
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.threadgroupMemoryLength = 64;
        checkRefusal(pass, "threadgroupMemoryLength");
    }
    {
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.imageblockSampleLength = 32;
        checkRefusal(pass, "imageblockSampleLength");
    }
    checkRefusal(nil, "null descriptor");

    puts("dm92 visibilityResultBuffer, occlusion queries and named pass refusals passed");
}

} // namespace dm92Fixture

static void dm92(id<MTLDevice> device, char** argv)
{
    id<MTLLibrary> graphics = library(device, argv[2]);
    dm92Fixture::iosurfaceCases(device, graphics);
    dm92Fixture::visibilityCases(device, graphics);
}
