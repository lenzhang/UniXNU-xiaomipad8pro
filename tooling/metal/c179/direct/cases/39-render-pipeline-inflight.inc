/* SPDX-License-Identifier: MIT */
// DM_DEFAULT_MODES: +busy
// dm-39: RCA-window-drag-fps regression — consecutive render passes in a
// command buffer must pipeline into PianoA830's multi-slot ring
// instead of blocking on synchronous WaitFence after every single pass.

static void dm39(id<MTLDevice> device, char** argv)
{
    const bool singleSlot = argv[5] && std::string_view(argv[5]).ends_with("+busy");
    auto shaders = library(device, argv[2]);
    auto pipeline = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, false);
    auto queue = [device newCommandQueue];
    require(pipeline && queue, "dm39 pipeline/queue creation");

    auto* texDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                       width:64 height:64 mipmapped:NO];
    texDesc.storageMode = MTLStorageModePrivate;
    texDesc.usage = MTLTextureUsageRenderTarget;
    auto target = [device newTextureWithDescriptor:texDesc];
    require(target != nil, "dm39 target texture");

    auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    std::array<uint16_t, 48> raw16{};
    for (size_t i = 0; i < raw16.size(); ++i)
        raw16[i] = uint16_t(i % 3);
    auto idx16 = [device newBufferWithBytes:raw16.data() length:sizeof(raw16) options:shared];
    require(vertex && idx16, "dm39 buffer setup");

    auto makePass = [&](unsigned step) {
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.2, double(step % 10u) / 10.0, 1.0);
        return pass;
    };

    auto encodeIndexedPass = [&](id<MTLCommandBuffer> cb, unsigned step, id<MTLBuffer> indices, NSUInteger offset) {
        auto enc = [cb renderCommandEncoderWithDescriptor:makePass(step)];
        require(enc != nil, "dm39 render encoder creation");
        [enc setRenderPipelineState:pipeline];
        [enc setVertexBuffer:vertex offset:0 atIndex:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3
                         indexType:MTLIndexTypeUInt16 indexBuffer:indices indexBufferOffset:offset];
        [enc endEncoding];
    };

    // 1. Warm up pipeline and initialize index-snapshot slab + transient pool.
    @autoreleasepool {
        auto cb = [queue commandBuffer];
        encodeIndexedPass(cb, 0, idx16, 0);
        require(submitToFIFO(cb) && ([cb waitUntilCompleted], cb.status == MTLCommandBufferStatusCompleted), "dm39 warmup failed");
    }

    // 2. Drag-flush-shaped multi-pass command buffer: 24 consecutive render
    //    passes committed with commitAndWaitUntilSubmitted (WindowServer's
    //    CA::OGL::MetalContext::flush / SkyLight::MetalContext::Flush path).
    constexpr unsigned kPasses = 24;
    const auto before1 = readStats();
    @autoreleasepool {
        auto cb = [queue commandBuffer];
        for (unsigned i = 0; i < kPasses; ++i)
            encodeIndexedPass(cb, i, idx16, (i % 8u) * 3u * sizeof(uint16_t));
        require(submitToFIFO(cb), "dm39 multi-pass commitAndWaitUntilSubmitted rejected");
        [cb waitUntilCompleted];   // the call returns at submission (dm-117), the passes retire after it
        require(cb.status == MTLCommandBufferStatusCompleted, "dm39 multi-pass command buffer failed");
    }
    const auto after1 = readStats();
    // renders/retired count passes. Consecutive SYSMEM passes share jobs
    // within the kernel's executable capacity.
    const unsigned deltaRenders1 = after1.renders - before1.renders;
    const unsigned deltaRetired1 = after1.retired - before1.retired;
    const unsigned deltaWaits1 = after1.waits - before1.waits;
    const unsigned deltaJobs1 = after1.renderJobs - before1.renderJobs;
    printf("dm-39: 24-pass flush: passes=%u retired=%u jobs=%u waits=%u batched_jobs=%u peak_in_flight=%u busy=%u\n",
           deltaRenders1, deltaRetired1, deltaJobs1, deltaWaits1, after1.batchedJobs - before1.batchedJobs,
           after1.peakInFlight, after1.busy - before1.busy);
    require(deltaRenders1 == kPasses && deltaRetired1 == kPasses && after1.passes - before1.passes == kPasses,
            "dm39 the 24 render passes must all retire by completion");
    require(deltaJobs1 >= 1 && deltaJobs1 < kPasses && after1.batchedJobs > before1.batchedJobs,
            "dm39 consecutive SYSMEM passes must share kernel jobs instead of one job per pass");

    if (singleSlot) {
        require(after1.peakInFlight == 1,
                "dm39 single_slot mode must cap in-flight render passes to 1");
        require(after1.busy >= before1.busy + deltaJobs1 - 1,
                "dm39 single_slot mode must observe Busy fallback and drain oldest pending job");
    } else {
        require(after1.peakInFlight >= std::min(deltaJobs1, 2u),
                "dm39 consecutive render jobs serialized at depth 1 instead of pipelining");
        require(after1.busy == before1.busy,
                "dm39 render pipeline caused unexpected Busy retries");
        require(deltaWaits1 == deltaJobs1,
                "dm39 every job must have an exact fence-outcome observation after the tail wait");
    }

    // 3. The second drag flush reuses the transient BO pool and index slab.
    const auto before2 = readStats();
    @autoreleasepool {
        auto cb = [queue commandBuffer];
        for (unsigned i = 0; i < kPasses; ++i)
            encodeIndexedPass(cb, i + kPasses, idx16, (i % 8u) * 3u * sizeof(uint16_t));
        require(submitToFIFO(cb) && ([cb waitUntilCompleted], cb.status == MTLCommandBufferStatusCompleted),
                "dm39 steady-state multi-pass command buffer failed");
    }
    const auto after2 = readStats();
    require(after2.renders - before2.renders == kPasses && after2.retired - before2.retired == kPasses,
            "dm39 steady-state passes did not all retire");
    require(after2.boMaps == before2.boMaps,
            "dm39 steady-state pipelined render passes allocated new BOs instead of reusing pools");

    // 4. Interleaved barriers inside one command buffer:
    //    3 pipelined render passes -> blit updating an index buffer -> 4 pipelined
    //    render passes reading that index buffer -> shared event signal.
    std::array<uint16_t, 6> bad16{9999, 9999, 9999, 9999, 9999, 9999};
    auto stagedIdx16 = [device newBufferWithBytes:bad16.data() length:sizeof(bad16) options:shared];
    auto event = [device newSharedEvent];
    require(stagedIdx16 && event, "dm39 barrier fixture");
    @autoreleasepool {
        auto cb = [queue commandBuffer];
        for (unsigned i = 0; i < 3; ++i)
            encodeIndexedPass(cb, i, idx16, (i % 4u) * 3u * sizeof(uint16_t));
        auto blit = [cb blitCommandEncoder];
        [blit copyFromBuffer:idx16 sourceOffset:0 toBuffer:stagedIdx16 destinationOffset:0 size:sizeof(bad16)];
        [blit endEncoding];
        for (unsigned i = 0; i < 4; ++i)
            encodeIndexedPass(cb, i + 3, stagedIdx16, 0);
        [cb encodeSignalEvent:event value:1];
        require(submitToFIFO(cb) && ([cb waitUntilCompleted], cb.status == MTLCommandBufferStatusCompleted),
                "dm39 interleaved render/blit/event command buffer failed");
        require(event.signaledValue == 1, "dm39 shared event did not signal after pipelined renders");
    }

    // A wait for the value already published by the preceding buffer
    // interposes no dependency between the two groups of render passes.
    const auto beforeReady = readStats();
    @autoreleasepool {
        auto cb = [queue commandBuffer];
        for (unsigned i = 0; i < 6; ++i) {
            if (i == 3)
                [cb encodeWaitForEvent:event value:1];
            encodeIndexedPass(cb, i, idx16, (i % 4u) * 3u * sizeof(uint16_t));
        }
        require(submitToFIFO(cb) && ([cb waitUntilCompleted], cb.status == MTLCommandBufferStatusCompleted),
                "dm39 ready shared-event wait command buffer failed");
    }
    const auto afterReady = readStats();
    printf("dm-39: satisfied event: passes=%u jobs=%u\n",
           afterReady.renders - beforeReady.renders, afterReady.renderJobs - beforeReady.renderJobs);
    require(afterReady.renders - beforeReady.renders == 6 && afterReady.retired - beforeReady.retired == 6 &&
            afterReady.renderJobs - beforeReady.renderJobs == 1,
            "dm39 a satisfied event wait leaves all six render passes in one job");

    // 5. Mid-pipeline error discards the index-snapshot slab safely and drains
    //    earlier in-flight passes cleanly so the next multi-pass CB recovers.
    @autoreleasepool {
        auto cb = [queue commandBuffer];
        for (unsigned i = 0; i < 3; ++i)
            encodeIndexedPass(cb, i, idx16, 0);
        auto bad = [cb renderCommandEncoderWithDescriptor:makePass(9)];
        [bad setRenderPipelineState:pipeline];
        [bad setVertexBuffer:vertex offset:0 atIndex:0];
        [bad drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3
                         indexType:MTLIndexTypeUInt16 indexBuffer:idx16 indexBufferOffset:idx16.length];
        [bad endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        require(cb.status == MTLCommandBufferStatusError, "dm39 mid-pipeline invalid draw did not fail");
    }
    const auto beforeRecover = readStats();
    @autoreleasepool {
        auto cb = [queue commandBuffer];
        for (unsigned i = 0; i < 8; ++i)
            encodeIndexedPass(cb, i, idx16, (i % 4u) * 3u * sizeof(uint16_t));
        require(submitToFIFO(cb) && ([cb waitUntilCompleted], cb.status == MTLCommandBufferStatusCompleted),
                "dm39 post-error recovery command buffer failed");
    }
    const auto afterRecover = readStats();
    require(afterRecover.renders - beforeRecover.renders == 8 &&
            afterRecover.retired - beforeRecover.retired == 8,
            "dm39 post-error recovery did not retire all 8 passes");

    printf("dm-39: render pipeline OK (mode=%s passes=%u waits=%u peak_in_flight=%u steady_maps=%u busy=%u)\n",
           singleSlot ? "single_slot" : "native", deltaRenders1, deltaWaits1,
           after1.peakInFlight, after2.boMaps - before2.boMaps, after1.busy - before1.busy);
}
