/* SPDX-License-Identifier: MIT */
// dm-188: the video (MTL 500-510, 520-530, 540-545, 550, 551, 562) and extended-range (552-555) formats that
// CoreAnimation and AVFoundation use on an Apple1-Apple3 device. The mock runs no shaders; it reports each draw's
// target and sampled addresses, which show the route a texture takes: sampled in place (one draw), or decoded into
// its companion image before the encoder and encoded back after it, plane by plane, in the same command buffer.
// The conversions themselves are compared with Apple's GPU in kernels/video_codec_tests.mm.

namespace dm188Fixture {

struct Surface {
    IOSurfaceRef ref = nullptr;
    Surface(uint32_t code, unsigned width, unsigned height, std::initializer_list<std::array<unsigned, 3>> planes,
            NSString* matrix = nil, unsigned align = 64)
    {
        NSMutableArray* info = [NSMutableArray array];
        size_t offset = 0;
        for (const auto& [w, h, bytes] : planes) {
            const size_t row = (w * bytes + align - 1) / align * align;
            [info addObject:@{(id)kIOSurfacePlaneWidth: @(w), (id)kIOSurfacePlaneHeight: @(h),
                              (id)kIOSurfacePlaneBytesPerElement: @(bytes), (id)kIOSurfacePlaneBytesPerRow: @(row),
                              (id)kIOSurfacePlaneOffset: @(offset), (id)kIOSurfacePlaneSize: @(row * h)}];
            offset += (row * h + 63) / 64 * 64;
        }
        NSMutableDictionary* all = [@{(id)kIOSurfaceWidth: @(width), (id)kIOSurfaceHeight: @(height),
                                      (id)kIOSurfacePixelFormat: @(code), (id)kIOSurfaceAllocSize: @(offset)} mutableCopy];
        if (planes.size() > 1) {
            all[(id)kIOSurfacePlaneInfo] = info;
        } else {
            all[(id)kIOSurfaceBytesPerElement] = info[0][(id)kIOSurfacePlaneBytesPerElement];
            all[(id)kIOSurfaceBytesPerRow] = info[0][(id)kIOSurfacePlaneBytesPerRow];
        }
        ref = IOSurfaceCreate((__bridge CFDictionaryRef)all);
        require(ref && IOSurfaceGetBaseAddress(ref), "dm188 IOSurface");
        if (matrix)
            IOSurfaceSetValue(ref, CFSTR("IOSurfaceYCbCrMatrix"), (__bridge CFStringRef)matrix);
    }
    ~Surface() { CFRelease(ref); }
    Surface(const Surface&) = delete;
    uint64_t plane(size_t i) const
    {
        return uint64_t(static_cast<const char*>(IOSurfaceGetBaseAddressOfPlane(ref, i)) -
                        static_cast<const char*>(IOSurfaceGetBaseAddress(ref)));
    }
};

MTLTextureDescriptor* describe(NSUInteger format, NSUInteger width, NSUInteger height, NSUInteger samples = 1)
{
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormat(format) width:width height:height mipmapped:NO];
    desc.textureType = samples > 1 ? MTLTextureType2DMultisample : MTLTextureType2D;
    desc.sampleCount = samples;
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    desc.storageMode = samples > 1 ? MTLStorageModePrivate : MTLStorageModeShared;
    return desc;
}

using Draws = std::vector<DirectHostKernelDraw>;

Draws run(id<MTLCommandQueue> queue, void (^record)(id<MTLCommandBuffer>))
{
    const auto recordKernel = symbol<decltype(&piano_phase3_host_record_kernel)>("piano_phase3_host_record_kernel");
    const auto kernelDraws = symbol<decltype(&piano_phase3_host_kernel_draws)>("piano_phase3_host_kernel_draws");
    recordKernel(true);
    auto commands = [queue commandBuffer];
    record(commands);
    finish(commands);
    Draws draws(64);
    draws.resize(std::min(draws.size(), kernelDraws(draws.data(), draws.size())));
    recordKernel(false);
    return draws;
}

void expect(bool condition, const char* what, const Draws& draws)
{
    if (condition)
        return;
    for (const auto& draw : draws)
        std::fprintf(stderr, "  target=%llx pitch=%u sampled=%u [%llx %llx] scissor=%dx%d\n", draw.target, draw.targetPitch,
                     draw.sampledCount, draw.sampled[0], draw.sampled[1], draw.scissor[2], draw.scissor[3]);
    require(false, what);
}

} // namespace dm188Fixture

static void dm188(id<MTLDevice> device, char** argv)
{
    using namespace dm188Fixture;
    auto shaders = library(device, argv[2]);
    auto queue = [device newCommandQueue];
    const auto pipeline = [&](NSUInteger format, NSUInteger samples = 1) {
        auto* desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [shaders newFunctionWithName:@"xr_vs"];
        desc.fragmentFunction = [shaders newFunctionWithName:@"xr_fs"];
        desc.rasterSampleCount = samples;
        desc.colorAttachments[0].pixelFormat = MTLPixelFormat(format);
        desc.colorAttachments[0].blendingEnabled = YES;
        desc.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        NSError* error = nil;
        id<MTLRenderPipelineState> state = [device newRenderPipelineStateWithDescriptor:desc error:&error];
        require(state, error.localizedDescription.UTF8String ?: "dm188 pipeline");
        return state;
    };
    auto sampler = [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
    auto target = [device newTextureWithDescriptor:describe(MTLPixelFormatBGRA8Unorm, 32, 32)];
    auto plain = [device newTextureWithDescriptor:describe(MTLPixelFormatRGBA8Unorm, 32, 32)];
    auto screen = pipeline(MTLPixelFormatBGRA8Unorm);
    require(sampler && target && plain, "dm188 resources");

    const auto draw = [&](id<MTLCommandBuffer> commands, id<MTLRenderPipelineState> state, id<MTLTexture> into, id<MTLTexture> from,
                          MTLLoadAction load, id<MTLTexture> resolve = nil, unsigned draws = 1) {
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = into;
        pass.colorAttachments[0].loadAction = load;
        pass.colorAttachments[0].resolveTexture = resolve;
        pass.colorAttachments[0].storeAction = resolve ? MTLStoreActionMultisampleResolve : MTLStoreActionStore;
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        require(encoder, commands.error.localizedDescription.UTF8String ?: "dm188 encoder");
        [encoder setRenderPipelineState:state];
        [encoder setFragmentSamplerState:sampler atIndex:1];
        for (unsigned i = 0; i < draws; ++i) {
            [encoder setFragmentTexture:from atIndex:3];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [encoder endEncoding];
    };
    const auto sampling = [&](id<MTLTexture> source, unsigned draws = 1) {
        return run(queue, ^(id<MTLCommandBuffer> commands) {
            draw(commands, screen, target, source, MTLLoadActionClear, nil, draws);
        });
    };

    // Which textures exist: Apple's device makes the two-plane YCbCr and RGB formats over an IOSurface only.
    for (NSUInteger format : {500, 502, 503, 505, 506, 507, 508, 509, 510, 520, 522, 523, 525, 526, 527, 528, 529, 530, 540, 541, 542, 543, 544, 545})
        require(![device newTextureWithDescriptor:describe(format, 32, 32)], "dm188 two-plane format without a surface");
    for (NSUInteger format : {501, 504, 550, 551, 552, 553, 554, 555, 562}) {
        auto texture = [device newTextureWithDescriptor:describe(format, 32, 32)];
        require(texture && texture.pixelFormat == format, "dm188 plain video or extended-range texture");
        require(((NSUInteger (*)(id, SEL))objc_msgSend)(texture, sel_registerName("colorSpaceConversionMatrix")) == 0,
                "dm188 plain texture matrix");
    }

    // Matrix-less load + store is not a codec round trip. The mock does not execute the encode shader,
    // so check the actual scheduled draws as well as the bytes (including the high bits of 504 and row guards).
    for (NSUInteger format : {501, 562, 504}) {
        constexpr NSUInteger width = 128, height = 9;
        auto* desc = describe(format, width, height);
        auto* heapDesc = [MTLHeapDescriptor new];
        heapDesc.storageMode = desc.storageMode;
        const auto place = [device heapTextureSizeAndAlignWithDescriptor:desc];
        heapDesc.size = place.size + place.align;
        auto heap = [device newHeapWithDescriptor:heapDesc];
        auto state = pipeline(format);
        for (bool inHeap : {false, true}) {
            auto texture = inHeap ? [heap newTextureWithDescriptor:desc] : [device newTextureWithDescriptor:desc];
            require(texture && bool(texture.heap) == inHeap, "dm188 matrix-less target");
            const auto region = MTLRegionMake2D(0, 0, width, height);
            const NSUInteger row = width * (format == 504 ? 4 : 2), stride = row + 7;
            for (unsigned frame = 0; frame < 2; ++frame) {
                std::vector<uint8_t> bytes(stride * height, 0xa5), back(bytes);
                for (NSUInteger y = 0; y < height; ++y)
                    for (NSUInteger x = 0; x < row; ++x)
                        bytes[stride * y + x] = uint8_t(37 * x + 13 * y + 61 * frame);
                [texture replaceRegion:region mipmapLevel:0 withBytes:bytes.data() bytesPerRow:stride];
                const auto empty = run(queue, ^(id<MTLCommandBuffer> commands) {
                    draw(commands, state, texture, plain, MTLLoadActionLoad, nil, 0);
                    draw(commands, state, texture, plain, MTLLoadActionLoad, nil, 0);
                });
                expect(empty.size() == 2 && empty[0].sampledCount && empty[0].sampled[0] != empty[0].target &&
                       empty[1].sampled[0] == empty[0].sampled[0] && empty[1].target == empty[0].target,
                       "dm188 two loads reuse one companion without encoding", empty);
                [texture getBytes:back.data() bytesPerRow:stride fromRegion:region mipmapLevel:0];
                require(bytes == back, "dm188 exact matrix-less bytes after idle stores");
            }
            const auto mixed = run(queue, ^(id<MTLCommandBuffer> commands) {
                draw(commands, state, texture, plain, MTLLoadActionLoad);
                draw(commands, state, texture, plain, MTLLoadActionLoad, nil, 0);
                draw(commands, state, texture, plain, MTLLoadActionClear, nil, 0);
            });
            // A nine-row store can target padded staging memory. Identify the encodes by their source.
            expect(mixed.size() == 5 && mixed[1].target == mixed[0].target && mixed[2].sampled[0] == mixed[0].target &&
                   mixed[3].target == mixed[0].target && mixed[4].sampled[0] == mixed[0].target,
                   "dm188 only the drawn and cleared encoders store", mixed);
        }
    }

    // No draw in either pass. The final action applies to its own slot, even alongside an untouched load.
    auto loaded = [device newTextureWithDescriptor:describe(501, 128, 9)];
    auto cleared = [device newTextureWithDescriptor:describe(562, 128, 9)];
    for (auto final : {MTLStoreActionStore, MTLStoreActionDontCare}) {
        const auto result = run(queue, ^(id<MTLCommandBuffer> commands) {
            auto* pass = [MTLRenderPassDescriptor new];
            pass.colorAttachments[0].texture = loaded;
            pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
            pass.colorAttachments[0].storeAction = MTLStoreActionUnknown;
            pass.colorAttachments[1].texture = cleared;
            pass.colorAttachments[1].loadAction = MTLLoadActionClear;
            pass.colorAttachments[1].storeAction = MTLStoreActionUnknown;
            auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
            require(encoder, "dm188 deferred colours");
            [encoder setColorStoreAction:MTLStoreActionStore atIndex:0];
            [encoder setColorStoreAction:final atIndex:1];
            [encoder endEncoding];
        });
        expect(result.size() == (final == MTLStoreActionStore ? 2u : 1u) &&
               (result.size() == 1 || (result[1].sampledCount && result[1].sampled[0] != result[0].target)),
               "dm188 only the kept clear is encoded", result);
    }

    // The matrix a descriptor leaves at 0, from the surface's fourcc and IOSurfaceYCbCrMatrix value.
    struct Matrix { uint32_t code; NSString* name; NSUInteger expected; };
    for (const auto& [code, name, expected] : {Matrix{'420v', nil, 5}, {'420f', nil, 6}, {'420v', @"ITU_R_709_2", 7},
                                               {'420f', @"ITU_R_709_2", 8}, {'420v', @"ITU_R_2020", 9}, {'420f', @"ITU_R_2020", 10},
                                               {'420v', @"SMPTE_240M_1995", 7}, {'420v', @"ITU_R_601_4", 5}}) {
        Surface surface(code, 32, 32, {{32, 32, 1}, {16, 16, 2}}, name);
        auto texture = [device newTextureWithDescriptor:describe(500, 32, 32) iosurface:surface.ref plane:0];
        require(texture && ((NSUInteger (*)(id, SEL))objc_msgSend)(texture, sel_registerName("colorSpaceConversionMatrix")) == expected,
                "dm188 surface matrix");
        require(![device newTextureWithDescriptor:describe(500, 32, 32) iosurface:surface.ref plane:1], "dm188 video texture on plane 1");
        require(![device newTextureWithDescriptor:describe(500, 32, 33) iosurface:surface.ref plane:0], "dm188 rows outside the plane");
    }

    // Where the surface says its chroma sits, taken when the texture is made: a decoder writes "Left" for H.264.
    struct Place { NSString* name; float x, y; };
    for (const auto& [name, x, y] : {Place{nil, .5f, .5f}, {@"Left", 0, .5f}, {@"TopLeft", 0, 0}, {@"Top", .5f, 0}, {@"BottomLeft", 0, 1},
                                     {@"Bottom", .5f, 1}, {@"Center", .5f, .5f}, {@"DV 4:2:0", .5f, .5f}}) {
        Surface surface('420v', 32, 32, {{32, 32, 1}, {16, 16, 2}});
        if (name) IOSurfaceSetValue(surface.ref, CFSTR("IOSurfaceChromaLocationTopField"), (__bridge CFStringRef)name);
        auto texture = [device newTextureWithDescriptor:describe(500, 32, 32) iosurface:surface.ref plane:0];
        IOSurfaceSetValue(surface.ref, CFSTR("IOSurfaceChromaLocationTopField"), CFSTR("Top"));
        const auto ivar = texture ? class_getInstanceVariable(object_getClass(texture), "_chromaSite") : nullptr;
        require(ivar, "dm188 chroma place");
        std::array<float, 2> site;
        std::memcpy(site.data(), static_cast<const char*>((__bridge void*)texture) + ivar_getOffset(ivar), sizeof site);
        require(site == std::array{x, y}, "dm188 the surface's chroma place");
    }

    // A 4:2:0 surface is decoded for every draw that samples it: Apple's device places the chroma and converts each texel
    // before the sampler filters, which the hardware's own two-plane fetch does not.
    // The mock reads on past a draw's own descriptors, so what it counts can include an earlier draw's.
    Surface nv12('420v', 32, 32, {{32, 32, 1}, {16, 16, 2}});
    auto video = [device newTextureWithDescriptor:describe(500, 32, 32) iosurface:nv12.ref plane:0];
    auto draws = sampling(video);
    expect(draws.size() == 2 && draws[0].sampledCount >= 2 && draws[0].sampled[1] == draws[0].sampled[0] + nv12.plane(1) &&
           draws[1].sampledCount && draws[1].sampled[0] == draws[0].target, "dm188 420v is sampled decoded", draws);
    const uint64_t luma = draws[0].sampled[0], screenAddress = draws[1].target;

    // Rendering into it: decode both planes for the load, draw into the companion, encode the two planes.
    auto videoPipeline = pipeline(500);
    draws = run(queue, ^(id<MTLCommandBuffer> commands) { draw(commands, videoPipeline, video, plain, MTLLoadActionLoad); });
    expect(draws.size() == 4 && draws[0].sampledCount >= 2 && draws[0].sampled[0] == luma && draws[0].sampled[1] == luma + nv12.plane(1) &&
           draws[1].target == draws[0].target && draws[2].sampled[0] == draws[0].target && draws[3].sampled[0] == draws[0].target &&
           draws[2].target == luma && draws[3].target == luma + nv12.plane(1), "dm188 load and store of a 420v target", draws);
    require(draws[0].targetPitch >= 32 * 8, "dm188 companion holds 16 bits per channel");
    draws = run(queue, ^(id<MTLCommandBuffer> commands) { draw(commands, videoPipeline, video, plain, MTLLoadActionClear); });
    expect(draws.size() == 3 && draws[1].target == luma, "dm188 a cleared 420v target needs no decode", draws);

    // Drop the producer's reference before the consumer runs. Refill the same frame only after finish()
    // has waited for its fence. The next encoder must decode again, using the same private image.
    const auto baseline = readStats();
    symbol<decltype(&piano_phase3_host_reset_peaks)>("piano_phase3_host_reset_peaks")();
    @autoreleasepool {
        id<MTLTexture> frame;
        {
            Surface producer('420f', 256, 32, {{256, 32, 1}, {128, 16, 2}}, @"ITU_R_709_2");
            IOSurfaceSetValue(producer.ref, CFSTR("IOSurfaceChromaLocationTopField"), CFSTR("Left"));
            frame = [device newTextureWithDescriptor:describe(500, 256, 32) iosurface:producer.ref plane:0];
            require(frame && frame.iosurface == producer.ref, "dm188 shared frame import");
        }
        uint64_t image = 0;
        for (unsigned i = 0; i < 3; ++i) {
            auto surface = frame.iosurface;
            auto* y = static_cast<uint8_t*>(IOSurfaceGetBaseAddressOfPlane(surface, 0));
            auto* uv = static_cast<uint8_t*>(IOSurfaceGetBaseAddressOfPlane(surface, 1));
            y[0] = uint8_t(19 + i);
            uv[0] = uint8_t(103 - i);
            const auto result = sampling(frame);
            expect(result.size() == 2 && result[0].sampledCount >= 2 && result[1].sampled[0] == result[0].target &&
                   (!i || result[0].target == image), "dm188 fresh 420f decode after producer release", result);
            image = result[0].target;
            require(y[0] == 19 + i && uv[0] == 103 - i, "dm188 sampling preserves both planes");
        }
    }
    const auto retired = readStats();
    std::printf("dm-188: frame backing before=%llu peak=%llu after=%llu peak-transient=%llu imports=%llu/%llu\n",
                baseline.liveBytes, retired.peakLiveBytes, retired.liveBytes, retired.peakTransientBytes,
                baseline.liveImports, retired.liveImports);

    // One decode for each encoder, however many draws use the texture.
    Surface wide('x420', 32, 32, {{32, 32, 2}, {16, 16, 4}});
    auto ten = [device newTextureWithDescriptor:describe(505, 32, 32) iosurface:wide.ref plane:0];
    draws = sampling(ten, 3);
    expect(draws.size() == 4 && draws[0].sampledCount >= 2 && draws[0].sampled[1] == draws[0].sampled[0] + wide.plane(1) &&
           draws[1].sampled[0] == draws[0].target && draws[3].sampled[0] == draws[0].target && draws[3].target == screenAddress,
           "dm188 ten-bit 4:2:0 decodes once per encoder", draws);

    // One-plane formats, and the IOSurface codes CoreAnimation maps to 501, 562, 550 and 508.
    struct Code { uint32_t code; NSUInteger format; std::initializer_list<std::array<unsigned, 3>> planes; size_t passes; };
    for (const auto& [code, format, planes, passes] : {
             Code{'yuvs', 501, {{32, 32, 2}}, 1}, {'2vuy', 562, {{32, 32, 2}}, 1},
             {'b3a8', 550, {{32, 32, 4}, {32, 32, 1}}, 1}, {'b3a8', 551, {{32, 32, 4}, {32, 32, 1}}, 1},
             {'p420', 508, {{11, 32, 4}, {11, 16, 4}}, 1}, {'422v', 502, {{32, 32, 1}, {16, 32, 2}}, 1},
             {'x444', 507, {{32, 32, 2}, {32, 32, 4}}, 1}, {'420v', 540, {{32, 32, 1}, {16, 16, 2}}, 1},
             {'_RB4', 542, {{32, 32, 1}, {32, 32, 2}}, 1}, {'_RB4', 523, {{32, 32, 1}, {32, 32, 2}}, 1}}) {
        Surface surface(code, 32, 32, planes);
        auto texture = [device newTextureWithDescriptor:describe(format, 32, 32) iosurface:surface.ref plane:0];
        require(texture, "dm188 video surface texture");
        // RenderBox's opaque layer holds components whichever of its two formats draws them.
        require(code != '_RB4' || !((NSUInteger (*)(id, SEL))objc_msgSend)(texture, sel_registerName("colorSpaceConversionMatrix")),
                "dm188 a RenderBox surface has no matrix");
        draws = sampling(texture);
        expect(draws.size() == 1 + passes && draws[passes].sampled[0] == draws[0].target, "dm188 decoded surface", draws);
        auto state = pipeline(format);
        draws = run(queue, ^(id<MTLCommandBuffer> commands) { draw(commands, state, texture, plain, MTLLoadActionClear); });
        expect(draws.size() == 1 + planes.size(), "dm188 encoded surface", draws);
    }

    // Extended range: sampled in place; rendered, blended, cleared and resolved in binary16, then encoded.
    for (NSUInteger format : {552, 553, 554, 555}) {
        auto texture = [device newTextureWithDescriptor:describe(format, 32, 32)];
        draws = sampling(texture);
        expect(draws.size() == 1, "dm188 extended range is sampled in place", draws);
        // The engine linearizes the sRGB codes of 553 and 555 into an image of its own before it filters them.
        const uint64_t inPlace = draws[0].sampled[0];
        auto state = pipeline(format);
        draws = run(queue, ^(id<MTLCommandBuffer> commands) { draw(commands, state, texture, plain, MTLLoadActionLoad); });
        const uint64_t memory = draws.back().target;
        expect(draws.size() == 3 && draws[0].sampled[0] == memory && ((format & 1) || memory == inPlace) && draws[1].target == draws[0].target && draws[1].targetPitch >= 32 * 8 &&
               draws[2].sampled[0] == draws[0].target, "dm188 extended-range target", draws);
        auto multisample = [device newTextureWithDescriptor:describe(format, 32, 32, 4)];
        auto msaa = pipeline(format, 4);
        require(multisample && multisample.pixelFormat == format, "dm188 multisample extended range");
        draws = run(queue, ^(id<MTLCommandBuffer> commands) {
            draw(commands, msaa, multisample, plain, MTLLoadActionClear, texture);
        });
        expect(draws.size() == 2 && draws[1].target == memory, "dm188 multisample resolve encodes the target once", draws);
    }

    // A plane of a 3D extended-range texture: decoded, drawn and encoded alone.
    for (NSUInteger format : {552, 553, 554, 555}) {
        auto* desc = describe(format, 32, 32);
        desc.textureType = MTLTextureType3D;
        desc.depth = 4;
        desc.mipmapLevelCount = 2;
        auto volume = [device newTextureWithDescriptor:desc];
        require(volume, "dm188 extended-range volume");
        auto state = pipeline(format);
        const auto plane = [&](NSUInteger z, NSUInteger level, MTLLoadAction load) {
            const auto result = run(queue, ^(id<MTLCommandBuffer> commands) {
                auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
                pass.colorAttachments[0].texture = volume;
                pass.colorAttachments[0].depthPlane = z;
                pass.colorAttachments[0].level = level;
                pass.colorAttachments[0].loadAction = load;
                pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
                require(encoder, "dm188 volume encoder");
                [encoder setRenderPipelineState:state];
                [encoder setFragmentSamplerState:sampler atIndex:1];
                [encoder setFragmentTexture:plain atIndex:3];
                [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [encoder endEncoding];
            });
            const size_t first = load == MTLLoadActionLoad;
            expect(result.size() == 2 + first && result[first].target == result[0].target &&
                   result.back().target != result[0].target, "dm188 extended-range volume target", result);
            return result.back().target;
        };
        const auto base = plane(0, 0, MTLLoadActionLoad), second = plane(2, 0, MTLLoadActionLoad), mip = plane(1, 1, MTLLoadActionClear);
        require(second > base && mip != base && mip != second, "dm188 each plane and level of a volume has its own texels");
    }

    // A shader that writes an extended-range texture writes its companion; the encoder's end stores the codes.
    auto computePipeline = ^(NSString* name) {
        NSError* error = nil;
        id<MTLComputePipelineState> state = [device newComputePipelineStateWithFunction:[shaders newFunctionWithName:name] error:&error];
        require(state, error.localizedDescription.UTF8String ?: "dm188 compute pipeline");
        return state;
    };
    auto reader = computePipeline(@"xr_compute");
    auto output = [device newBufferWithLength:64 options:shared];
    draws = run(queue, ^(id<MTLCommandBuffer> commands) {
        auto encoder = [commands computeCommandEncoder];
        [encoder setComputePipelineState:reader];
        [encoder setTexture:video atIndex:0];
        [encoder setBuffer:output offset:0 atIndex:0];
        [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [encoder endEncoding];
    });
    expect(draws.size() == 1 && draws[0].sampled[0] == luma, "dm188 a kernel reads the decoded 420v surface", draws);

    // An argument buffer's texture has no place for the plane pair: the draw takes the decoded companion.
    auto* argumentPipeline = [MTLRenderPipelineDescriptor new];
    argumentPipeline.vertexFunction = [shaders newFunctionWithName:@"quad_vs"];
    argumentPipeline.fragmentFunction = [shaders newFunctionWithName:@"indirect_fs"];
    argumentPipeline.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    auto* vertex = [MTLVertexDescriptor new];
    vertex.attributes[0].format = MTLVertexFormatFloat4;
    vertex.attributes[3].format = MTLVertexFormatFloat2;
    vertex.attributes[3].offset = 16;
    vertex.layouts[0].stride = sizeof(Vertex);
    argumentPipeline.vertexDescriptor = vertex;
    NSError* error = nil;
    id<MTLRenderPipelineState> indirect = [device newRenderPipelineStateWithDescriptor:argumentPipeline error:&error];
    require(indirect, error.localizedDescription.UTF8String ?: "dm188 argument pipeline");
    auto* argumentSampler = [MTLSamplerDescriptor new];
    argumentSampler.supportArgumentBuffers = YES;
    id<MTLSamplerState> __attribute__((objc_precise_lifetime)) filter = [device newSamplerStateWithDescriptor:argumentSampler];
    auto arguments = [argumentPipeline.fragmentFunction newArgumentEncoderWithBufferIndex:4];
    auto data = [device newBufferWithLength:arguments.encodedLength options:shared];
    [arguments setArgumentBuffer:data offset:0];
    [arguments setTexture:video atIndex:0];
    [arguments setSamplerState:filter atIndex:1];
    *static_cast<float*>([arguments constantDataAtIndex:2]) = 1;
    draws = run(queue, ^(id<MTLCommandBuffer> commands) {
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
        const std::array<float, 4> offset{};
        [encoder setRenderPipelineState:indirect];
        [encoder setVertexBytes:vertices.data() length:sizeof(vertices) atIndex:0];
        [encoder setVertexBytes:offset.data() length:sizeof(offset) atIndex:1];
        [encoder setFragmentBuffer:data offset:0 atIndex:4];
        [encoder useResource:video usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder endEncoding];
    });
    expect(draws.size() == 2 && draws[0].sampled[0] == luma && draws[1].target == screenAddress,
           "dm188 an argument buffer names the decoded companion", draws);

    // A texture copy moves both planes, the buffer copy plane 0 alone.
    Surface other('420v', 32, 32, {{32, 32, 1}, {16, 16, 2}});
    auto copy = [device newTextureWithDescriptor:describe(500, 32, 32) iosurface:other.ref plane:0];
    auto* bytes = static_cast<uint8_t*>(IOSurfaceGetBaseAddress(nv12.ref));
    auto* copied = static_cast<uint8_t*>(IOSurfaceGetBaseAddress(other.ref));
    const auto pitch = IOSurfaceGetBytesPerRowOfPlane(nv12.ref, 0);
    for (unsigned y = 0; y < 48; ++y)
        for (unsigned x = 0; x < 32; ++x)
            bytes[(y < 32 ? y * pitch : nv12.plane(1) + (y - 32) * IOSurfaceGetBytesPerRowOfPlane(nv12.ref, 1)) + x] = uint8_t(7 * y + x);
    auto readback = [device newBufferWithLength:32 * 32 options:shared];
    auto commands = [queue commandBuffer];
    auto blit = [commands blitCommandEncoder];
    [blit copyFromTexture:video sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(32, 32, 1)
                toTexture:copy destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
    [blit copyFromTexture:video sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(32, 32, 1)
                 toBuffer:readback destinationOffset:0 destinationBytesPerRow:32 destinationBytesPerImage:1024];
    [blit endEncoding];
    finish(commands);
    for (unsigned y = 0; y < 48; ++y)
        for (unsigned x = 0; x < 32; ++x) {
            const auto at = (y < 32 ? y * pitch : nv12.plane(1) + (y - 32) * IOSurfaceGetBytesPerRowOfPlane(nv12.ref, 1)) + x;
            require(copied[at] == bytes[at], "dm188 texture copy moves luma and chroma");
            require(y >= 32 || static_cast<const uint8_t*>(readback.contents)[32 * y + x] == bytes[at], "dm188 buffer copy reads luma");
        }
    std::puts("dm-188: video and extended-range textures: creation, matrices, in-place and companion routes, copies");
}
