/* SPDX-License-Identifier: MIT */
// dm-38: indexed draws bind caller storage and keep the uncommon DMA-alignment
// fallback in the command buffer's snapshot arena.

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

    // 1. Warm up the pipeline and transient command BOs.
    runIndexedBatch(1, 2);

    // 2. Hot desktop-drag-shaped burst: 20 passes x 24 indexed draws = 480 indexed draws.
    constexpr unsigned kPasses = 20;
    constexpr unsigned kDrawsPerPass = 24;
    const auto before = readStats();
    runIndexedBatch(kPasses, kDrawsPerPass);
    const auto after = readStats();
    const unsigned deltaMaps = after.boMaps - before.boMaps;
    const unsigned deltaDraws = after.draws - before.draws;
    require(deltaDraws == kPasses * kDrawsPerPass, "dm38 hot indexed draws did not all reach engine");
    require(deltaMaps <= kPasses * 4u, "dm38 index draws exceeded the transient command BO budget");

    // 3. A prior GPU blit overwrites the live index range in ring order.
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

    // 4. A large valid range can also be read directly.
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
            "dm38 large direct draw caused later BO churn");

    // 5. An invalid index-buffer range still fails the command buffer.
    @autoreleasepool {
        auto cb = [queue commandBuffer];
        auto enc = [cb renderCommandEncoderWithDescriptor:makePass()];
        [enc setRenderPipelineState:pipeline];
        [enc setVertexBuffer:vertex offset:0 atIndex:0];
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

    @autoreleasepool {
        auto cb = [queue commandBuffer];
        auto enc = [cb renderCommandEncoderWithDescriptor:makePass()];
        [enc setRenderPipelineState:pipeline];
        [enc setVertexBuffer:vertex offset:0 atIndex:0];
        for (unsigned i = 0; i < 130; ++i) {
            if (i == 65)
                [enc setScissorRect:MTLScissorRect{8, 8, 48, 48}];
            [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3
                             indexType:MTLIndexTypeUInt16 indexBuffer:idx16 indexBufferOffset:0];
        }
        [enc endEncoding];
        finish(cb);
    }

    // A valid Metal offset can land at an odd IOVA in a byte-addressable import.
    // Release both caller references immediately after recording their draws.
    @autoreleasepool {
        constexpr std::array<uint16_t, 3> triangle{0, 1, 2};
        void* imported = nullptr;
        require(posix_memalign(&imported, 4096, 4096) == 0, "dm38 imported index allocation");
        auto misaligned = [device newBufferWithBytesNoCopy:static_cast<std::byte*>(imported) + 1
                                                   length:sizeof(triangle) options:shared
                                              deallocator:^(void*, NSUInteger) { std::free(imported); }];
        auto live = [device newBufferWithBytes:triangle.data() length:sizeof(triangle) options:shared];
        require(misaligned && (misaligned.gpuAddress & 1) && live, "dm38 index DMA alignment fixture");
        std::memcpy(misaligned.contents, triangle.data(), sizeof(triangle));
        __weak id<MTLBuffer> lifetime = live;
        auto cb = [queue commandBuffer];
        auto enc = [cb renderCommandEncoderWithDescriptor:makePass()];
        [enc setRenderPipelineState:pipeline];
        [enc setVertexBuffer:vertex offset:0 atIndex:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3
                         indexType:MTLIndexTypeUInt16 indexBuffer:live indexBufferOffset:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3
                         indexType:MTLIndexTypeUInt16 indexBuffer:misaligned indexBufferOffset:0];
        live = nil;
        misaligned = nil;
        require(lifetime != nil, "dm38 command buffer retains the app's released index buffer");
        [enc endEncoding];
        finish(cb);
    }

    printf("dm-38: direct indices OK (hot %u draws in %u passes -> %u boMaps)\n",
           deltaDraws, kPasses, deltaMaps);
}
