/* SPDX-License-Identifier: MIT */
// dm-29: heap-backed intermediate aliasing across frames (two-frame damage-only
// redraw, unretained command buffers, retained useHeap argument textures, and
// exact WindowServer 3200x2136 placement).
// DM_DEFAULT_MODES: +hold

namespace dm29Fixture {

constexpr uint32_t kHeapPoison = 0xd17a11a5u;
constexpr uint32_t kFrame2Scratch = 0xdeadbeefu;

MTLTextureDescriptor* textureDesc(MTLPixelFormat format, NSUInteger width, NSUInteger height,
                                  MTLStorageMode storage, MTLTextureUsage usage)
{
    auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                    width:width height:height mipmapped:NO];
    desc.storageMode = storage;
    desc.usage = usage;
    return desc;
}

id<MTLHeap> makeHeap(id<MTLDevice> device, NSUInteger size, MTLStorageMode storage)
{
    auto* desc = [MTLHeapDescriptor new];
    desc.type = MTLHeapTypeAutomatic;
    desc.storageMode = storage;
    desc.size = size;
    return [device newHeapWithDescriptor:desc];
}

uint32_t frame1Pixel(uint32_t x, uint32_t y) { return 0xff100000u | (y << 8) | x; }
uint32_t frame2Pixel(uint32_t x, uint32_t y) { return 0xff200000u | (y << 8) | x; }

uintptr_t textureGpuAddress(id<MTLTexture> texture)
{
    SEL sel = sel_registerName("virtualAddress");
    require([texture respondsToSelector:sel], "dm29 texture exposes virtualAddress");
    return uintptr_t(((void* (*)(id, SEL))objc_msgSend)(texture, sel));
}

// Two-frame damage-only redraw:
// - Frame 1 draws the full 64x64 window into heap-backed intermediate T1 and
//   blits T1 into persistent window backing W on an unretained command buffer.
// - After Frame 1 commits and releases transient T1 while Frame 1 is still in
//   flight, Frame 2 allocates intermediate T2 from the same 2-slot automatic
//   heap, writes its damaged 16x16 rect (plus scratch outside the damage rect),
//   and blits only the damaged rect into W.
// - Every undamaged pixel in W must preserve Frame 1's content byte-for-byte
//   with zero aliasing (0xdeadbeef) and zero heap poison (0xd17a11a5).
bool twoFrameDamageRedraw(id<MTLDevice> device, bool heldFence)
{
    constexpr uint32_t W = 64, H = 64;
    constexpr uint32_t dmgX = 8, dmgY = 8, dmgW = 16, dmgH = 16;
    auto* desc = textureDesc(MTLPixelFormatBGRA8Unorm, W, H, MTLStorageModeShared,
                             MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget);
    desc.allowGPUOptimizedContents = NO;
    const auto sa = [device heapTextureSizeAndAlignWithDescriptor:desc];
    require(sa.size >= W * H * 4 && sa.align == 4096, "dm29 query 64x64 heap texture size");

    @autoreleasepool {
        id<MTLHeap> heap = makeHeap(device, sa.size * 2, MTLStorageModeShared);
        id<MTLTexture> backing = [device newTextureWithDescriptor:desc];
        require(heap != nil && backing != nil, "dm29 allocate damage-redraw heap and window backing");
        std::vector<uint32_t> zeros(W * H, 0u);
        [backing replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0
                     withBytes:zeros.data() bytesPerRow:W * 4];

        std::vector<uint32_t> f1(W * H);
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x)
                f1[y * W + x] = frame1Pixel(x, y);
        std::vector<uint32_t> f2(W * H, kFrame2Scratch);
        for (uint32_t y = dmgY; y < dmgY + dmgH; ++y)
            for (uint32_t x = dmgX; x < dmgX + dmgW; ++x)
                f2[y * W + x] = frame2Pixel(x, y);

        id<MTLBuffer> f2Staging = [device newBufferWithBytes:f2.data() length:f2.size() * sizeof(uint32_t)
                                                     options:MTLResourceStorageModeShared];
        require(f2Staging != nil, "dm29 allocate frame-2 staging buffer");

        id<MTLTexture> t1 = nil;
        uintptr_t t1Addr = 0;
        @autoreleasepool {
            t1 = [heap newTextureWithDescriptor:desc];
            require(t1 != nil, "dm29 allocate frame-1 heap intermediate");
            t1Addr = textureGpuAddress(t1);
            [t1 replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0
                    withBytes:f1.data() bytesPerRow:W * 4];
        }

        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLSharedEvent> gateEvent = heldFence ? nil : [device newSharedEvent];
        id<MTLCommandBuffer> gateCmd = nil;

        if (heldFence) {
            auto* gateDesc = textureDesc(MTLPixelFormatBGRA8Unorm, 16, 16, MTLStorageModePrivate,
                                         MTLTextureUsageRenderTarget);
            id<MTLTexture> gateTex = [device newTextureWithDescriptor:gateDesc];
            require(gateTex != nil, "dm29 allocate held-fence gate texture");
            gateCmd = [queue commandBuffer];
            @autoreleasepool {
                auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
                pass.colorAttachments[0].texture = gateTex;
                pass.colorAttachments[0].loadAction = MTLLoadActionClear;
                pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                auto enc = [gateCmd renderCommandEncoderWithDescriptor:pass];
                [enc endEncoding];
            }
            [gateCmd commit];
            auto waiting = symbol<decltype(&piano_phase3_host_wait_for_fence)>("piano_phase3_host_wait_for_fence");
            require(waiting() && gateCmd.status != MTLCommandBufferStatusCompleted,
                    "dm29 gate command did not reach the held fence");
        }

        id<MTLCommandBuffer> cb1 = [queue commandBufferWithUnretainedReferences];
        if (gateEvent)
            [cb1 encodeWaitForEvent:gateEvent value:1];
        @autoreleasepool {
            id<MTLBlitCommandEncoder> blit = [cb1 blitCommandEncoder];
            [blit copyFromTexture:t1 sourceSlice:0 sourceLevel:0
                     sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1)
                        toTexture:backing destinationSlice:0 destinationLevel:0
                destinationOrigin:MTLOriginMake(0, 0, 0)];
            [blit endEncoding];
            [cb1 commit];
            // Release transient Frame-1 intermediate while CB1 is still in flight.
            t1 = nil;
        }

        const NSUInteger usedAfterT1Drop = heap.usedSize;
        uintptr_t t2Addr = 0;
        id<MTLCommandBuffer> cb2 = [queue commandBufferWithUnretainedReferences];
        @autoreleasepool {
            id<MTLTexture> t2 = [heap newTextureWithDescriptor:desc];
            require(t2 != nil, "dm29 allocate frame-2 heap intermediate in 2-slot heap");
            t2Addr = textureGpuAddress(t2);
            id<MTLBlitCommandEncoder> blit = [cb2 blitCommandEncoder];
            if (heldFence) {
                [blit copyFromBuffer:f2Staging sourceOffset:0 sourceBytesPerRow:W * 4
                   sourceBytesPerImage:W * H * 4 sourceSize:MTLSizeMake(W, H, 1)
                           toTexture:t2 destinationSlice:0 destinationLevel:0
                   destinationOrigin:MTLOriginMake(0, 0, 0)];
            } else {
                // Direct CPU write while CB1 is still parked simulates a new
                // frame populating its own intermediate before Frame 1 retires.
                [t2 replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0
                        withBytes:f2.data() bytesPerRow:W * 4];
            }
            [blit copyFromTexture:t2 sourceSlice:0 sourceLevel:0
                     sourceOrigin:MTLOriginMake(dmgX, dmgY, 0) sourceSize:MTLSizeMake(dmgW, dmgH, 1)
                        toTexture:backing destinationSlice:0 destinationLevel:0
                destinationOrigin:MTLOriginMake(dmgX, dmgY, 0)];
            [blit endEncoding];
            [cb2 commit];
            t2 = nil;
        }

        if (heldFence) {
            auto releaseFence = symbol<decltype(&piano_phase3_host_release_fence)>("piano_phase3_host_release_fence");
            releaseFence();
            [gateCmd waitUntilCompleted];
            require(gateCmd.status == MTLCommandBufferStatusCompleted && !gateCmd.error, "dm29 gate command failed");
        } else {
            gateEvent.signaledValue = 1;
        }
        [cb1 waitUntilCompleted];
        [cb2 waitUntilCompleted];
        require(cb1.status == MTLCommandBufferStatusCompleted && !cb1.error &&
                cb2.status == MTLCommandBufferStatusCompleted && !cb2.error,
                "dm29 damage-redraw commands failed");

        std::vector<uint32_t> out(W * H, 0u);
        [backing getBytes:out.data() bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
        unsigned damagedBad = 0, undamagedBad = 0, poisonHits = 0, scratchHits = 0;
        for (uint32_t y = 0; y < H; ++y) {
            for (uint32_t x = 0; x < W; ++x) {
                const uint32_t got = out[y * W + x];
                const bool inDamage = x >= dmgX && x < dmgX + dmgW && y >= dmgY && y < dmgY + dmgH;
                const uint32_t want = inDamage ? frame2Pixel(x, y) : frame1Pixel(x, y);
                if (got == kHeapPoison)
                    ++poisonHits;
                if (got == kFrame2Scratch)
                    ++scratchHits;
                if (got != want) {
                    if (inDamage)
                        ++damagedBad;
                    else
                        ++undamagedBad;
                }
            }
        }
        const bool aliased = (t1Addr == t2Addr);
        printf("heap-alias-damage mode=%s aliased=%d used_after_drop=%lu damaged_bad=%u undamaged_bad=%u poison_hits=%u scratch_hits=%u used_final=%lu\n",
               heldFence ? "hold" : "event", int(aliased), (unsigned long)usedAfterT1Drop,
               damagedBad, undamagedBad, poisonHits, scratchHits, (unsigned long)heap.usedSize);

        bool poisonAfterRetireOk = true;
        if (const char* setting = std::getenv("PIANO_DIRECT_HEAP_POISON_ON_FREE");
            setting && std::strcmp(setting, "1") == 0 && heap.usedSize == 0) {
            @autoreleasepool {
                id<MTLBuffer> probe = [heap newBufferWithLength:4096 options:MTLResourceStorageModeShared];
                require(probe != nil && probe.contents != nullptr, "dm29 probe retired heap bytes");
                const uint32_t firstWord = *static_cast<const uint32_t*>(probe.contents);
                poisonAfterRetireOk = (firstWord == kHeapPoison);
                printf("heap-alias-poison-probe mode=%s after_retire=0x%08x matches=%d\n",
                       heldFence ? "hold" : "event", firstWord, int(poisonAfterRetireOk));
            }
        }
        return !aliased && damagedBad == 0 && undamagedBad == 0 &&
               poisonHits == 0 && scratchHits == 0 && poisonAfterRetireOk && heap.usedSize == 0;
    }
}

// Exact pad1 WindowServer 3200x2136 BGRA8Unorm Private usage=0x5 in a
// 28,311,552-byte automatic heap on an unretained render command buffer.
bool fullscreenUnretainedAttachment(id<MTLDevice> device)
{
    auto* login = textureDesc(MTLPixelFormatBGRA8Unorm, 3200, 2136, MTLStorageModePrivate,
                              MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget);
    const auto query = [device heapTextureSizeAndAlignWithDescriptor:login];
    require(query.size == 27340800 && query.align == 4096, "dm29 3200x2136 heap query size");

    @autoreleasepool {
        id<MTLHeap> heap = makeHeap(device, 28311552, MTLStorageModePrivate);
        require(heap != nil, "dm29 allocate 28,311,552-byte login heap");
        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLSharedEvent> ev = [device newSharedEvent];
        id<MTLCommandBuffer> cb = [queue commandBufferWithUnretainedReferences];
        [cb encodeWaitForEvent:ev value:1];
        @autoreleasepool {
            id<MTLTexture> t1 = [heap newTextureWithDescriptor:login];
            require(t1 != nil && heap.usedSize == 27340800, "dm29 place first 3200x2136 texture");
            auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = t1;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            auto enc = [cb renderCommandEncoderWithDescriptor:pass];
            [enc endEncoding];
            [cb commit];
            pass.colorAttachments[0].texture = nil;
            enc = nil;
            t1 = nil;
        }
        bool inFlightPlaced = false;
        NSUInteger usedInFlight = 0;
        @autoreleasepool {
            id<MTLTexture> whileInFlight = [heap newTextureWithDescriptor:login];
            inFlightPlaced = (whileInFlight != nil);
            usedInFlight = heap.usedSize;
            whileInFlight = nil;
        }
        ev.signaledValue = 1;
        [cb waitUntilCompleted];
        require(cb.status == MTLCommandBufferStatusCompleted && !cb.error,
                "dm29 fullscreen unretained render command failed");
        const NSUInteger usedAfterWait = heap.usedSize;
        bool afterRetirePlaced = false;
        NSUInteger usedAfterPlace = 0;
        @autoreleasepool {
            id<MTLTexture> afterRetire = [heap newTextureWithDescriptor:login];
            afterRetirePlaced = (afterRetire != nil);
            usedAfterPlace = heap.usedSize;
            afterRetire = nil;
        }
        printf("heap-alias-fullscreen in_flight_placed=%d used_in_flight=%lu used_after_wait=%lu after_retire_placed=%d used_final=%lu\n",
               int(inFlightPlaced), (unsigned long)usedInFlight, (unsigned long)usedAfterWait,
               int(afterRetirePlaced), (unsigned long)heap.usedSize);
        return !inFlightPlaced && usedInFlight == 27340800 && usedAfterWait == 0 &&
               afterRetirePlaced && usedAfterPlace == 27340800 && heap.usedSize == 0;
    }
}

// Retained command buffer referencing a heap texture solely through useHeap:
// and an argument buffer (DirectArguments.inc compute path).
bool retainedUseHeapArgumentTexture(id<MTLDevice> device)
{
    NSError* error = nil;
    auto library = [device newLibraryWithSource:@R"msl(
        #include <metal_stdlib>
        using namespace metal;
        struct TexArgs {
            texture2d<float> t [[id(0)]];
            sampler s [[id(1)]];
        };
        kernel void sampleArgTex(constant TexArgs& a [[buffer(0)]], device uint* out [[buffer(1)]]) {
            float4 c = a.t.sample(a.s, float2(0.5f));
            out[0] = uint(c.x * 255.0f);
        }
    )msl" options:nil error:&error];
    require(library != nil, error.localizedDescription.UTF8String ?: "dm29 compile argument texture kernel");
    auto fn = [library newFunctionWithName:@"sampleArgTex"];
    auto pipeline = [device newComputePipelineStateWithFunction:fn error:&error];
    require(pipeline != nil, error.localizedDescription.UTF8String ?: "dm29 create argument texture pipeline");

    auto* texDesc = textureDesc(MTLPixelFormatRGBA8Unorm, 8, 8, MTLStorageModeShared, MTLTextureUsageShaderRead);
    const auto sa = [device heapTextureSizeAndAlignWithDescriptor:texDesc];
    require(sa.size == 4096, "dm29 8x8 heap texture size");

    @autoreleasepool {
        id<MTLHeap> heap = makeHeap(device, sa.size * 2, MTLStorageModeShared);
        id<MTLBuffer> argBuf = [device newBufferWithLength:32 options:MTLResourceStorageModeShared];
        id<MTLBuffer> outBuf = [device newBufferWithLength:16 options:MTLResourceStorageModeShared];
        auto* sampDesc = [MTLSamplerDescriptor new];
        sampDesc.supportArgumentBuffers = YES;
        __attribute__((objc_precise_lifetime)) id<MTLSamplerState> sampler =
            [device newSamplerStateWithDescriptor:sampDesc];
        require(heap && argBuf && outBuf && sampler, "dm29 allocate useHeap argument fixtures");
        std::memset(outBuf.contents, 0, 16);

        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLSharedEvent> ev = [device newSharedEvent];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [cb encodeWaitForEvent:ev value:1];

        uintptr_t t1Addr = 0;
        uint64_t t1ID = 0;
        @autoreleasepool {
            id<MTLTexture> t1 = [heap newTextureWithDescriptor:texDesc];
            require(t1 != nil, "dm29 allocate T1 in useHeap heap");
            t1Addr = textureGpuAddress(t1);
            t1ID = t1.gpuResourceID._impl;
            std::array<uint32_t, 64> pixels;
            pixels.fill(0x11223344u);
            [t1 replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0
                    withBytes:pixels.data() bytesPerRow:32];
            const uint64_t ids[2] = {t1ID, sampler.gpuResourceID._impl};
            std::memcpy(argBuf.contents, ids, sizeof(ids));

            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:pipeline];
            [enc setBuffer:argBuf offset:0 atIndex:0];
            [enc setBuffer:outBuf offset:0 atIndex:1];
            [enc useHeap:heap];
            [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            [enc endEncoding];
            [cb commit];
            t1 = nil;
        }

        const NSUInteger usedInFlight = heap.usedSize;
        uintptr_t t2Addr = 0;
        @autoreleasepool {
            id<MTLTexture> t2 = [heap newTextureWithDescriptor:texDesc];
            require(t2 != nil, "dm29 allocate T2 in 2-slot useHeap heap");
            t2Addr = textureGpuAddress(t2);
            std::array<uint32_t, 64> junk;
            junk.fill(kFrame2Scratch);
            [t2 replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0
                    withBytes:junk.data() bytesPerRow:32];
            t2 = nil;
        }

        auto callback = symbol<decltype(&piano_phase3_host_completion)>("piano_phase3_host_completion");
        callback(+[](const detail::MockDispatch& d) {
            uint32_t observed = 0xbaadf00du;
            if (!d.arguments.empty() && d.arguments[0].bytes.size() >= sizeof(uint64_t) && !d.lookups[0].empty()) {
                uint64_t texID = 0;
                std::memcpy(&texID, d.arguments[0].bytes.data(), sizeof(texID));
                const auto rows = d.lookups[0];
                for (size_t i = 4; i + 2 < rows.size(); i += 4) {
                    if ((rows[i] | (uint64_t(rows[i + 1]) << 32)) == texID) {
                        const size_t idx = rows[i + 2];
                        if (idx < d.images.size() && d.images[idx].bytes.size() >= sizeof(uint32_t))
                            std::memcpy(&observed, d.images[idx].bytes.data(), sizeof(uint32_t));
                        break;
                    }
                }
            }
            if (d.arguments.size() > 1 && d.arguments[1].bytes.size() >= sizeof(uint32_t))
                std::memcpy(d.arguments[1].bytes.data(), &observed, sizeof(uint32_t));
        });
        ev.signaledValue = 1;
        [cb waitUntilCompleted];
        callback(nullptr);
        require(cb.status == MTLCommandBufferStatusCompleted && !cb.error,
                "dm29 useHeap argument command failed");

        const uint32_t observed = *static_cast<const uint32_t*>(outBuf.contents);
        const bool aliased = (t1Addr == t2Addr);
        printf("heap-alias-useheap-tex aliased=%d used_in_flight=%lu observed=0x%08x expected=0x11223344 used_final=%lu\n",
               int(aliased), (unsigned long)usedInFlight, observed, (unsigned long)heap.usedSize);
        return !aliased && observed == 0x11223344u && heap.usedSize == 0;
    }
}

// Retained command buffer referencing a heap buffer solely via gpuAddress in an
// argument buffer plus useHeap: (no useResource:, no direct setBuffer:).
bool retainedUseHeapArgumentBuffer(id<MTLDevice> device)
{
    NSError* error = nil;
    auto library = [device newLibraryWithSource:@R"msl(
        #include <metal_stdlib>
        using namespace metal;
        struct BufArgs {
            device const uint* src [[id(0)]];
        };
        kernel void readArgBuf(constant BufArgs& a [[buffer(0)]], device uint* out [[buffer(1)]]) {
            out[0] = a.src[0];
        }
    )msl" options:nil error:&error];
    require(library != nil, error.localizedDescription.UTF8String ?: "dm29 compile argument buffer kernel");
    auto fn = [library newFunctionWithName:@"readArgBuf"];
    auto pipeline = [device newComputePipelineStateWithFunction:fn error:&error];
    require(pipeline != nil, error.localizedDescription.UTF8String ?: "dm29 create argument buffer pipeline");

    const auto sa = [device heapBufferSizeAndAlignWithLength:4096 options:MTLResourceStorageModeShared];
    require(sa.size >= 4096, "dm29 4096-byte heap buffer size");

    @autoreleasepool {
        id<MTLHeap> heap = makeHeap(device, sa.size * 2, MTLStorageModeShared);
        id<MTLBuffer> argBuf = [device newBufferWithLength:16 options:MTLResourceStorageModeShared];
        id<MTLBuffer> outBuf = [device newBufferWithLength:16 options:MTLResourceStorageModeShared];
        require(heap && argBuf && outBuf, "dm29 allocate useHeap buffer fixtures");
        std::memset(outBuf.contents, 0, 16);

        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLSharedEvent> ev = [device newSharedEvent];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [cb encodeWaitForEvent:ev value:1];

        uint64_t b1Addr = 0;
        const uint32_t* b1Ptr = nullptr;
        @autoreleasepool {
            id<MTLBuffer> b1 = [heap newBufferWithLength:4096 options:MTLResourceStorageModeShared];
            require(b1 != nil && b1.contents != nullptr, "dm29 allocate B1 in useHeap heap");
            b1Addr = b1.gpuAddress;
            b1Ptr = static_cast<const uint32_t*>(b1.contents);
            *static_cast<uint32_t*>(b1.contents) = 0x55667788u;
            std::memcpy(argBuf.contents, &b1Addr, sizeof(b1Addr));

            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:pipeline];
            [enc setBuffer:argBuf offset:0 atIndex:0];
            [enc setBuffer:outBuf offset:0 atIndex:1];
            [enc useHeap:heap];
            [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            [enc endEncoding];
            [cb commit];
            b1 = nil;
        }

        const NSUInteger usedInFlight = heap.usedSize;
        uint64_t b2Addr = 0;
        @autoreleasepool {
            id<MTLBuffer> b2 = [heap newBufferWithLength:4096 options:MTLResourceStorageModeShared];
            require(b2 != nil && b2.contents != nullptr, "dm29 allocate B2 in 2-slot useHeap heap");
            b2Addr = b2.gpuAddress;
            *static_cast<uint32_t*>(b2.contents) = kFrame2Scratch;
            b2 = nil;
        }

        const uint32_t liveWord = *b1Ptr;
        ev.signaledValue = 1;
        [cb waitUntilCompleted];
        require(cb.status == MTLCommandBufferStatusCompleted && !cb.error,
                "dm29 useHeap argument buffer command failed");

        const bool aliased = (b1Addr == b2Addr);
        printf("heap-alias-useheap-buf aliased=%d used_in_flight=%lu live_word=0x%08x expected=0x55667788 used_final=%lu\n",
               int(aliased), (unsigned long)usedInFlight, liveWord, (unsigned long)heap.usedSize);
        return !aliased && usedInFlight == sa.size && liveWord == 0x55667788u && heap.usedSize == 0;
    }
}

// WindowServer 3200x2136 BGRA8Unorm Private (usage=0x5) in a 28,311,552-byte
// automatic heap: immediate reuse without an inner autorelease pool, immediate
// makeAliasable reuse while a retained command is in flight, and texture-view
// makeAliasable staying a no-op (matching Apple Metal).
bool fullscreenWallpaperFitCases(id<MTLDevice> device)
{
    auto* login = textureDesc(MTLPixelFormatBGRA8Unorm, 3200, 2136, MTLStorageModePrivate,
                              MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget);
    id<MTLHeap> heap = makeHeap(device, 28311552, MTLStorageModePrivate);
    require(heap != nil, "dm29 allocate 28,311,552-byte wallpaper fit heap");

    // 1. Direct release WITHOUT an inner @autoreleasepool must free the 27.3 MB
    // range immediately (no objc_autoreleaseReturnValue retention).
    id<MTLTexture> t1 = [heap newTextureWithDescriptor:login];
    require(t1 != nil && heap.usedSize == 27340800, "dm29 place wallpaper T1 without autoreleasepool");
    t1 = nil;
    const NSUInteger usedNoPool = heap.usedSize;
    id<MTLTexture> t2 = [heap newTextureWithDescriptor:login];
    const bool noPoolFit = (t2 != nil);
    t2 = nil;

    // 2. Texture view makeAliasable is a no-op; root makeAliasable releases
    // immediately even while a retained render CB is still parked in flight.
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLSharedEvent> ev = [device newSharedEvent];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    [cb encodeWaitForEvent:ev value:1];
    id<MTLTexture> root = [heap newTextureWithDescriptor:login];
    require(root != nil, "dm29 place wallpaper root texture");
    id<MTLTexture> view = [root newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm];
    require(view != nil, "dm29 create wallpaper texture view");
    [view makeAliasable];
    id<MTLTexture> afterViewAlias = [heap newTextureWithDescriptor:login];
    const bool viewAliasNoOp = (afterViewAlias == nil && !view.isAliasable && !root.isAliasable);
    view = nil;

    @autoreleasepool {
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = root;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        auto enc = [cb renderCommandEncoderWithDescriptor:pass];
        [enc endEncoding];
        [cb commit];
        pass.colorAttachments[0].texture = nil;
        enc = nil;
    }
    [root makeAliasable];
    id<MTLTexture> inFlightAlias = [heap newTextureWithDescriptor:login];
    const bool aliasInFlightFit = (inFlightAlias != nil && root.isAliasable && heap.usedSize == 27340800);
    inFlightAlias = nil;
    root = nil;

    ev.signaledValue = 1;
    [cb waitUntilCompleted];
    require(cb.status == MTLCommandBufferStatusCompleted && !cb.error,
            "dm29 wallpaper makeAliasable command failed");

    printf("heap-wallpaper-fit no_pool_used=%lu no_pool_fit=%d view_alias_noop=%d alias_in_flight_fit=%d used_final=%lu\n",
           (unsigned long)usedNoPool, int(noPoolFit), int(viewAliasNoOp), int(aliasInFlightFit),
           (unsigned long)heap.usedSize);
    return usedNoPool == 0 && noPoolFit && viewAliasNoOp && aliasInFlightFit && heap.usedSize == 0;
}

} // namespace dm29Fixture

static void dm29(id<MTLDevice> device, char** argv)
{
    using namespace dm29Fixture;
    const bool held = std::string_view(argv[5]).ends_with("+hold");
    unsigned failures = 0;
    failures += !twoFrameDamageRedraw(device, held);
    if (!held) {
        failures += !fullscreenUnretainedAttachment(device);
        failures += !retainedUseHeapArgumentTexture(device);
        failures += !retainedUseHeapArgumentBuffer(device);
        failures += !fullscreenWallpaperFitCases(device);
    }
    require(failures == 0, "heap range aliased or poisoned while referenced by an in-flight command buffer");
    puts("Heap two-frame damage redraw, unretained attachment, useHeap argument, and wallpaper fit cases passed");
}
