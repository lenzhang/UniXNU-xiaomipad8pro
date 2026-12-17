/* SPDX-License-Identifier: MIT */
// dm-38: RCA-ws-drag-lag regression — drawIndexedPrimitives must reuse a
// serial-worker index-snapshot slab instead of calling allocateMetal() (4 IOKit
// alloc/map traps + 3 unmap/free traps) on every indexed draw call.

static void dm38(id<MTLDevice> device, char** argv)
{
    auto shaders = library(device, argv[2]);
    auto pipeline = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, false);
    auto queue = [device newCommandQueue];
    require(pipeline && queue, "dm38 pipeline/queue creation");

    auto* texDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                       width:64 height:64 mipmapped:NO];
    texDesc.storageMode = MTLStorageModePrivate;
    texDesc.usage = MTLTextureUsageRenderTarget;
    auto target = [device newTextureWithDescriptor:texDesc];
    require(target != nil, "dm38 target texture");

    auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    std::array<uint16_t, 64> raw16{};
    for (size_t i = 0; i < raw16.size(); ++i) raw16[i] = uint16_t(i % 3);
    auto idx16 = [device newBufferWithBytes:raw16.data() length:sizeof(raw16) options:shared];

    std::array<uint32_t, 16> raw32{};
    for (size_t i = 0; i < raw32.size(); ++i) raw32[i] = uint32_t(i % 3);
    auto idx32 = [device newBufferWithBytes:raw32.data() length:sizeof(raw32) options:shared];

    // 40,000 uint16 indices = 80,000 bytes (> 64 KiB persistent slab cap).
    std::vector<uint16_t> bigRaw(40000);
    for (size_t i = 0; i < bigRaw.size(); ++i) bigRaw[i] = uint16_t(i % 3);
    auto bigIdx16 = [device newBufferWithBytes:bigRaw.data() length:bigRaw.size() * sizeof(uint16_t) options:shared];
    require(vertex && idx16 && idx32 && bigIdx16, "dm38 buffer setup");

    auto makePass = [&] {
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.2, 0.3, 1.0);
        return pass;
    };

    auto runIndexedBatch = [&](unsigned passes, unsigned drawsPerPass) {
        for (unsigned p = 0; p < passes; ++p) {
            @autoreleasepool {
                auto cb = [queue commandBuffer];
                auto enc = [cb renderCommandEncoderWithDescriptor:makePass()];
                [enc setRenderPipelineState:pipeline];
                [enc setVertexBuffer:vertex offset:0 atIndex:0];
                for (unsigned d = 0; d < drawsPerPass; ++d) {
                    if ((d & 1u) == 0) {
                        const NSUInteger off = (d % 8u) * 3u * sizeof(uint16_t);
                        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3
                                         indexType:MTLIndexTypeUInt16 indexBuffer:idx16 indexBufferOffset:off];
                    } else {
                        const NSUInteger off = (d % 4u) * 3u * sizeof(uint32_t);
                        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3
                                         indexType:MTLIndexTypeUInt32 indexBuffer:idx32 indexBufferOffset:off];
                    }
                }
                [enc endEncoding];
                finish(cb);
            }
        }
    };

    // 1. Warm up pipeline and initialize the reusable index-snapshot slab.
    runIndexedBatch(1, 2);

    // 2. Hot desktop-drag-shaped burst: 20 passes x 24 indexed draws = 480 indexed draws.
    //    Without snapshot slab reuse, boMaps grows by >= 480 + 20*3 = 540 (~1 BO per draw).
    //    With reuse, only the per-pass chunk BOs (~3/pass) map (<= 80 total).
    constexpr unsigned kPasses = 20;
    constexpr unsigned kDrawsPerPass = 24;
    const auto before = readStats();
    runIndexedBatch(kPasses, kDrawsPerPass);
    const auto after = readStats();
    const unsigned deltaMaps = after.boMaps - before.boMaps;
    const unsigned deltaDraws = after.draws - before.draws;
    require(deltaDraws == kPasses * kDrawsPerPass, "dm38 hot indexed draws did not all reach engine");
    require(deltaMaps <= kPasses * 4u, "dm38 per-draw indexed snapshot BO churn exceeded pass-chunk budget");

    // 3. Ordering / TOCTOU safety: snapshot must run on the worker AFTER earlier encoders retire.
    //    Fill stagedIdx16 with out-of-range index 9999; a prior blit encoder overwrites it with {0,1,2}.
    std::array<uint16_t, 6> bad16{9999, 9999, 9999, 9999, 9999, 9999};
    auto stagedIdx16 = [device newBufferWithBytes:bad16.data() length:sizeof(bad16) options:shared];
    require(stagedIdx16 != nil, "dm38 staged index buffer");
    @autoreleasepool {
        auto cb = [queue commandBuffer];
        auto blit = [cb blitCommandEncoder];
        [blit copyFromBuffer:idx16 sourceOffset:0 toBuffer:stagedIdx16 destinationOffset:0 size:sizeof(bad16)];
        [blit endEncoding];
        auto enc = [cb renderCommandEncoderWithDescriptor:makePass()];
        [enc setRenderPipelineState:pipeline];
        [enc setVertexBuffer:vertex offset:0 atIndex:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3
                         indexType:MTLIndexTypeUInt16 indexBuffer:stagedIdx16 indexBufferOffset:0];
        [enc endEncoding];
        finish(cb);
    }

    // 4. Oversized indexed draw (> 64 KiB slab cap) falls back cleanly without breaking slab reuse.
    @autoreleasepool {
        auto cb = [queue commandBuffer];
        auto enc = [cb renderCommandEncoderWithDescriptor:makePass()];
        [enc setRenderPipelineState:pipeline];
        [enc setVertexBuffer:vertex offset:0 atIndex:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:39999
                         indexType:MTLIndexTypeUInt16 indexBuffer:bigIdx16 indexBufferOffset:0];
        [enc endEncoding];
        finish(cb);
    }
    const auto beforeAfterBig = readStats();
    runIndexedBatch(5, kDrawsPerPass);
    const auto afterBig = readStats();
    require(afterBig.draws - beforeAfterBig.draws == 5u * kDrawsPerPass, "dm38 post-big draws missing");
    require(afterBig.boMaps - beforeAfterBig.boMaps <= 5u * 4u,
            "dm38 oversized indexed draw broke persistent slab reuse");

    // 5. Failed encoder discards slab safely and subsequent valid pass recovers cleanly.
    @autoreleasepool {
        auto cb = [queue commandBuffer];
        auto enc = [cb renderCommandEncoderWithDescriptor:makePass()];
        [enc setRenderPipelineState:pipeline];
        [enc setVertexBuffer:vertex offset:0 atIndex:0];
        // First draw writes into slab, second draw throws out-of-range before submit.
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3
                         indexType:MTLIndexTypeUInt16 indexBuffer:idx16 indexBufferOffset:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3
                         indexType:MTLIndexTypeUInt16 indexBuffer:idx16 indexBufferOffset:idx16.length];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        require(cb.status == MTLCommandBufferStatusError, "dm38 out-of-range indexed draw did not fail");
    }
    const auto beforeRecover = readStats();
    runIndexedBatch(2, kDrawsPerPass);
    const auto afterRecover = readStats();
    require(afterRecover.draws - beforeRecover.draws == 2u * kDrawsPerPass,
            "dm38 indexed draws after failed encoder did not recover");

    printf("dm-38: indexed snapshot reuse OK (hot %u draws in %u passes -> %u boMaps)\n",
           deltaDraws, kPasses, deltaMaps);
}
