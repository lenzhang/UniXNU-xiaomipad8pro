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

            // Incompatible copyClass (8-BPE RGBA16Float on 4-BPE BGRA) must still be refused.
            auto* badFmt = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                                             width:1024 height:768 mipmapped:NO];
            badFmt.storageMode = MTLStorageModeShared;
            require([device newTextureWithDescriptor:badFmt iosurface:surf plane:0] == nil,
                    "dm92(a) incompatible 8-BPE format on 4-BPE BGRA IOSurface must be refused");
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

} // namespace dm92Fixture

static void dm92(id<MTLDevice> device, char** argv)
{
    id<MTLLibrary> graphics = library(device, argv[2]);
    dm92Fixture::iosurfaceCases(device, graphics);
}
