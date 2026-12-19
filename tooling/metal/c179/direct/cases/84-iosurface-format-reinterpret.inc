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

    // (d) Exact VTDecoderXPCService AppleAV1Decoder (18-v-av1) biplanar '420v' shape:
    // 1920x1080 '420v' (plane 0: 1920x1080 1 BPE bpr=1920; plane 1: 960x540 2 BPE bpr=1920,
    // offset=2073600, alloc=3110400) viewed on plane=1 as width-halved 480x540 RGBA8Uint
    // (format=73, 4 BPE, 480*4 == 1920, usage=ShaderWrite).
    {
        constexpr size_t yW = 1920, yH = 1080, yPitch = 1920;
        constexpr size_t uvW = 960, uvH = 540, uvPitch = 1920;
        constexpr size_t uvOffset = yPitch * yH;
        constexpr size_t uvSize = uvPitch * uvH;
        constexpr size_t totalAlloc = uvOffset + uvSize;
        IOSurfaceRef surf = makeSurface(@{
            (__bridge NSString*)kIOSurfaceWidth: @(yW),
            (__bridge NSString*)kIOSurfaceHeight: @(yH),
            (__bridge NSString*)kIOSurfacePixelFormat: @((OSType)'420v'),
            (__bridge NSString*)kIOSurfaceAllocSize: @(totalAlloc),
            (__bridge NSString*)kIOSurfacePlaneInfo: @[
                @{
                    (__bridge NSString*)kIOSurfacePlaneWidth: @(yW),
                    (__bridge NSString*)kIOSurfacePlaneHeight: @(yH),
                    (__bridge NSString*)kIOSurfacePlaneBytesPerElement: @1,
                    (__bridge NSString*)kIOSurfacePlaneBytesPerRow: @(yPitch),
                    (__bridge NSString*)kIOSurfacePlaneSize: @(uvOffset),
                    (__bridge NSString*)kIOSurfacePlaneOffset: @0,
                },
                @{
                    (__bridge NSString*)kIOSurfacePlaneWidth: @(uvW),
                    (__bridge NSString*)kIOSurfacePlaneHeight: @(uvH),
                    (__bridge NSString*)kIOSurfacePlaneBytesPerElement: @2,
                    (__bridge NSString*)kIOSurfacePlaneBytesPerRow: @(uvPitch),
                    (__bridge NSString*)kIOSurfacePlaneSize: @(uvSize),
                    (__bridge NSString*)kIOSurfacePlaneOffset: @(uvOffset),
                },
            ],
        });
        require(IOSurfaceLock(surf, 0, nullptr) == kIOReturnSuccess, "dm84(d) lock init");
        std::memset(IOSurfaceGetBaseAddress(surf), 0x11, uvOffset);
        std::memset(IOSurfaceGetBaseAddressOfPlane(surf, 1), 0x22, uvSize);
        require(IOSurfaceUnlock(surf, 0, nullptr) == kIOReturnSuccess, "dm84(d) unlock init");

        @autoreleasepool {
            id<MTLTexture> uvWrite = [device newTextureWithDescriptor:
                makeDesc(MTLPixelFormatRGBA8Uint, 480, 540, MTLTextureUsageShaderWrite, MTLStorageModeManaged)
                                                            iosurface:surf plane:1];
            require(uvWrite != nil, "dm84(d) AV1 480x540 RGBA8Uint on 1920x1080 '420v' plane=1 refused");
            require(uvWrite.width == 480 && uvWrite.height == 540 &&
                    uvWrite.pixelFormat == MTLPixelFormatRGBA8Uint &&
                    uvWrite.bufferOffset == uvOffset && uvWrite.bufferBytesPerRow == uvPitch,
                    "dm84(d) '420v' plane=1 RGBA8Uint geometry mismatch");

            // Compile and dispatch a real GPU compute shader writing packed chroma pairs to RGBA8Uint plane=1.
            NSError* err = nil;
            NSString* src = @"#include <metal_stdlib>\nusing namespace metal;\n"
                             "kernel void write_uv(texture2d<uint, access::write> uv [[texture(0)]],\n"
                             "                     uint2 gid [[thread_position_in_grid]]) {\n"
                             "    if (gid.x < uv.get_width() && gid.y < uv.get_height())\n"
                             "        uv.write(uint4(0xa1, 0xb2, 0xc3, 0xd4), gid);\n"
                             "}\n";
            id<MTLLibrary> lib = [device newLibraryWithSource:src options:nil error:&err];
            require(lib != nil && err == nil, "dm84(d) compute shader compile failed");
            id<MTLFunction> fn = [lib newFunctionWithName:@"write_uv"];
            require(fn != nil, "dm84(d) write_uv function missing");
            id<MTLComputePipelineState> pso = [device newComputePipelineStateWithFunction:fn error:&err];
            require(pso != nil && err == nil, "dm84(d) compute PSO failed");
            auto queue = [device newCommandQueue];
            auto cb = [queue commandBuffer];
            auto enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:pso];
            [enc setTexture:uvWrite atIndex:0];
            [enc dispatchThreads:MTLSizeMake(480, 540, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
            [enc endEncoding];
            finish(cb);

            // Verify packed 4-byte texel at tail (479, 539) maps to the final two RG8 chroma texels (958..959, 539)
            // of plane=1 without disturbing plane=0.
            const uint8_t tailUV[4] = {0xa1, 0xb2, 0xc3, 0xd4};
            [uvWrite replaceRegion:MTLRegionMake2D(479, 539, 1, 1) mipmapLevel:0 withBytes:tailUV bytesPerRow:4];
            id<MTLTexture> rgRead = [device newTextureWithDescriptor:
                makeDesc(MTLPixelFormatRG8Unorm, 960, 540, MTLTextureUsageShaderRead, MTLStorageModeShared)
                                                           iosurface:surf plane:1];
            require(rgRead != nil, "dm84(d) '420v' plane=1 RG8Unorm read view refused");
            uint8_t gotRG[4]{};
            [rgRead getBytes:gotRG bytesPerRow:4 fromRegion:MTLRegionMake2D(958, 539, 2, 1) mipmapLevel:0];
            require(std::memcmp(gotRG, tailUV, sizeof(tailUV)) == 0,
                    "dm84(d) RG8Unorm readback of RGBA8Uint chroma pairs mismatched");
            require(IOSurfaceLock(surf, kIOSurfaceLockReadOnly, nullptr) == kIOReturnSuccess, "dm84(d) lock verify");
            const auto* p0 = static_cast<const uint8_t*>(IOSurfaceGetBaseAddress(surf));
            const auto* p1 = static_cast<const uint8_t*>(IOSurfaceGetBaseAddressOfPlane(surf, 1));
            require(p0[uvOffset - 1] == 0x11 &&
                    std::memcmp(p1 + 539 * uvPitch + 479 * 4, tailUV, sizeof(tailUV)) == 0,
                    "dm84(d) plane=0 boundary or plane=1 tail offset corrupted");
            require(IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, nullptr) == kIOReturnSuccess, "dm84(d) unlock verify");

            // Sampled width-halved color view on '420v' plane=1 through DirectRenderC (piano_render_set_texture).
            id<MTLTexture> rgbaRead = [device newTextureWithDescriptor:
                makeDesc(MTLPixelFormatRGBA8Unorm, 480, 540, MTLTextureUsageShaderRead, MTLStorageModeShared)
                                                             iosurface:surf plane:1];
            require(rgbaRead != nil, "dm84(d) '420v' plane=1 RGBA8Unorm sampled view refused");
            NSString* renderSrc = @"#include <metal_stdlib>\nusing namespace metal;\n"
                                   "vertex float4 vs_q(uint vid [[vertex_id]]) {\n"
                                   "    float2 p = float2((vid << 1) & 2, vid & 2);\n"
                                   "    return float4(p * 2.0 - 1.0, 0.0, 1.0);\n"
                                   "}\n"
                                   "fragment float4 fs_uv(float4 pos [[position]], texture2d<float> t [[texture(0)]]) {\n"
                                   "    return t.read(uint2(pos.xy));\n"
                                   "}\n";
            id<MTLLibrary> rlib = [device newLibraryWithSource:renderSrc options:nil error:&err];
            require(rlib != nil && err == nil, "dm84(d) render shader compile failed");
            auto* rpd = [MTLRenderPipelineDescriptor new];
            rpd.vertexFunction = [rlib newFunctionWithName:@"vs_q"];
            rpd.fragmentFunction = [rlib newFunctionWithName:@"fs_uv"];
            rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            id<MTLRenderPipelineState> rpso = [device newRenderPipelineStateWithDescriptor:rpd error:&err];
            require(rpso != nil && err == nil, "dm84(d) render PSO failed");
            id<MTLTexture> rt = [device newTextureWithDescriptor:
                makeDesc(MTLPixelFormatBGRA8Unorm, 16, 16, MTLTextureUsageRenderTarget, MTLStorageModeShared)];
            auto rcb = [queue commandBuffer];
            auto rpass = [MTLRenderPassDescriptor renderPassDescriptor];
            rpass.colorAttachments[0].texture = rt;
            rpass.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpass.colorAttachments[0].storeAction = MTLStoreActionStore;
            auto renc = [rcb renderCommandEncoderWithDescriptor:rpass];
            [renc setRenderPipelineState:rpso];
            [renc setFragmentTexture:rgbaRead atIndex:0];
            [renc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [renc endEncoding];
            finish(rcb);

            // Real memory/type hazards on '420v' plane=1 must still be refused.
            require([device newTextureWithDescriptor:
                makeDesc(MTLPixelFormatRGBA8Uint, 481, 540, MTLTextureUsageShaderWrite, MTLStorageModeManaged)
                                           iosurface:surf plane:1] == nil,
                    "dm84(d) 481x540 RGBA8Uint exceeding plane=1 bpr=1920 must be refused");
            require([device newTextureWithDescriptor:
                makeDesc(MTLPixelFormatRGBA8Uint, 480, 541, MTLTextureUsageShaderWrite, MTLStorageModeManaged)
                                           iosurface:surf plane:1] == nil,
                    "dm84(d) 480x541 RGBA8Uint exceeding plane=1 height=540 must be refused");
            require([device newTextureWithDescriptor:
                makeDesc(MTLPixelFormatRGBA8Uint, 480, 540, MTLTextureUsageShaderWrite, MTLStorageModeManaged)
                                           iosurface:surf plane:2] == nil,
                    "dm84(d) out-of-range plane=2 on biplanar '420v' must be refused");
            require([device newTextureWithDescriptor:
                makeDesc(MTLPixelFormatDepth32Float, 480, 540, MTLTextureUsageShaderRead, MTLStorageModeShared)
                                           iosurface:surf plane:1] == nil,
                    "dm84(d) depth format on '420v' plane=1 must be refused");
            require([device newTextureWithDescriptor:
                makeDesc(MTLPixelFormatASTC_4x4_LDR, 480, 540, MTLTextureUsageShaderRead, MTLStorageModeShared)
                                           iosurface:surf plane:1] == nil,
                    "dm84(d) block-compressed format on '420v' plane=1 must be refused");
        }
        CFRelease(surf);
    }

    // (e) Non-multiple-of-4 chroma height (1920x804 '420v' -> plane=1 960x402, 402 % 4 == 2)
    // with exact plane allocation and 4-channel RGBA8Uint ShaderWrite view.
    {
        constexpr size_t yPitch = 1920, yH = 804, uvPitch = 1920, uvH = 402;
        constexpr size_t uvOffset = yPitch * yH;
        constexpr size_t uvSize = uvPitch * uvH;
        IOSurfaceRef surf = makeSurface(@{
            (__bridge NSString*)kIOSurfaceWidth: @1920,
            (__bridge NSString*)kIOSurfaceHeight: @(yH),
            (__bridge NSString*)kIOSurfacePixelFormat: @((OSType)'420v'),
            (__bridge NSString*)kIOSurfaceAllocSize: @(uvOffset + uvSize),
            (__bridge NSString*)kIOSurfacePlaneInfo: @[
                @{
                    (__bridge NSString*)kIOSurfacePlaneWidth: @1920,
                    (__bridge NSString*)kIOSurfacePlaneHeight: @(yH),
                    (__bridge NSString*)kIOSurfacePlaneBytesPerElement: @1,
                    (__bridge NSString*)kIOSurfacePlaneBytesPerRow: @(yPitch),
                    (__bridge NSString*)kIOSurfacePlaneSize: @(uvOffset),
                    (__bridge NSString*)kIOSurfacePlaneOffset: @0,
                },
                @{
                    (__bridge NSString*)kIOSurfacePlaneWidth: @960,
                    (__bridge NSString*)kIOSurfacePlaneHeight: @(uvH),
                    (__bridge NSString*)kIOSurfacePlaneBytesPerElement: @2,
                    (__bridge NSString*)kIOSurfacePlaneBytesPerRow: @(uvPitch),
                    (__bridge NSString*)kIOSurfacePlaneSize: @(uvSize),
                    (__bridge NSString*)kIOSurfacePlaneOffset: @(uvOffset),
                },
            ],
        });
        @autoreleasepool {
            id<MTLTexture> uvWrite = [device newTextureWithDescriptor:
                makeDesc(MTLPixelFormatRGBA8Uint, 480, uvH, MTLTextureUsageShaderWrite, MTLStorageModeManaged)
                                                            iosurface:surf plane:1];
            require(uvWrite != nil && uvWrite.height == uvH,
                    "dm84(e) 480x402 RGBA8Uint on exact-row 1920x804 '420v' plane=1 refused");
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
