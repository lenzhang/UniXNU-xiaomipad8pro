/* SPDX-License-Identifier: MIT */
// dm-181: stage-boundary sampling under the review of 12-24 (REVIEW-kimi-timestamp-counters-1224, W-157).
//  1. A dispatch, then a wait for a same-queue fence that already retired (in an encoder of its own),
//     then a sampled compute pass: the wait leaves a tentative compute split at the sampled pass's
//     first task, which the commit rejoins; the rejoin must not swallow the pass's wrapped task
//     (its samples stayed at their previous values).
//  2. A render pass's four stage indices: in a binned GMEM pass the end of vertex processing and the
//     start of fragment processing are the GPU stamp between the binning pass and the first tile
//     (Metal on the Mac: one transition, endOfVertex ~ startOfFragment); in a SYSMEM pass vertex and
//     fragment work interleave over the whole pass, so both stages span its edges.
//  3. An allocation failure while a compute or blit pass descriptor's samples are read fails the
//     command buffer and returns nil; no C++ exception leaves the Metal factory.
//  4. A resolve to a destination offset that is not a multiple of the constant buffer alignment
//     writes its values, as the Apple driver does without API validation (measured on an M5 Pro;
//     the validation layer asserts instead). The write is bounds-checked like every resolve.

namespace dm181Fixture {

std::vector<uint64_t> values(NSData* data)
{
    std::vector<uint64_t> result(data ? data.length / sizeof(uint64_t) : 0);
    if (!result.empty())
        std::memcpy(result.data(), data.bytes, data.length);
    return result;
}

bool written(uint64_t value) { return value && value != MTLCounterErrorValue; }

} // namespace dm181Fixture

static void dm181(id<MTLDevice> device, char** argv)
{
    using namespace dm181Fixture;
    auto shaders = library(device, argv[2]);
    auto generic = library(device, argv[4]);
    NSError* error = nil;
    auto flat = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, false);
    auto msaa = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, true, false);
    auto kernel = [device newComputePipelineStateWithFunction:[generic newFunctionWithName:@"generic_private"] error:&error];
    auto queue = [device newCommandQueue];
    require(flat && msaa && kernel && queue, "dm181 pipelines and queue");
    id<MTLCounterSet> timestamp = nil;
    for (id<MTLCounterSet> set in device.counterSets)
        if ([set.name isEqualToString:MTLCommonCounterSetTimestamp])
            timestamp = set;
    const auto sampleBuffer = [&](NSUInteger count) {
        auto* descriptor = [MTLCounterSampleBufferDescriptor new];
        descriptor.counterSet = timestamp;
        descriptor.sampleCount = count;
        descriptor.storageMode = MTLStorageModeShared;
        NSError* failure = nil;
        id<MTLCounterSampleBuffer> result = [device newCounterSampleBufferWithDescriptor:descriptor error:&failure];
        require(result && !failure, "dm181 sample buffer");
        return result;
    };
    auto work = [device newBufferWithLength:4096 options:shared];
    auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    require(work && vertex, "dm181 buffers");
    const NSUInteger skip = MTLCounterDontSample;
    const auto dispatch = [&](id<MTLComputeCommandEncoder> encoder) {
        [encoder setComputePipelineState:kernel];
        [encoder setBuffer:work offset:0 atIndex:0];
        [encoder dispatchThreadgroups:MTLSizeMake(2, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
    };
    const auto computeDescriptor = [&](id<MTLCounterSampleBuffer> samples, NSUInteger start, NSUInteger end) {
        auto* pass = [MTLComputePassDescriptor computePassDescriptor];
        pass.sampleBufferAttachments[0].sampleBuffer = samples;
        pass.sampleBufferAttachments[0].startOfEncoderSampleIndex = start;
        pass.sampleBufferAttachments[0].endOfEncoderSampleIndex = end;
        return pass;
    };

    // 1. Same-queue fence wait in front of a sampled compute pass.
    {
        auto fence = [device newFence];
        auto producer = [queue commandBuffer];
        auto update = [producer computeCommandEncoder];
        dispatch(update);
        [update updateFence:fence];
        [update endEncoding];
        finish(producer);
        auto samples = sampleBuffer(2);
        auto cb = [queue commandBuffer];
        auto plain = [cb computeCommandEncoder];
        dispatch(plain);
        [plain endEncoding];
        auto waits = [cb computeCommandEncoder];
        [waits waitForFence:fence];
        [waits endEncoding];
        auto sampled = [cb computeCommandEncoderWithDescriptor:computeDescriptor(samples, 0, 1)];
        dispatch(sampled);
        [sampled endEncoding];
        finish(cb);
        const auto t = values([samples resolveCounterRange:NSMakeRange(0, 2)]);
        require(t.size() == 2 && written(t[0]) && written(t[1]) && t[0] <= t[1],
                "dm181 a sampled pass split by a rejoined fence wait publishes its samples");
    }

    // 2. The four render stage indices.
    const auto renderStages = [&](id<MTLTexture> color, id<MTLTexture> resolveTexture, id<MTLRenderPipelineState> pipeline,
                                  unsigned draws) {
        auto samples = sampleBuffer(4);
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = color;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = resolveTexture ? MTLStoreActionMultisampleResolve : MTLStoreActionStore;
        pass.colorAttachments[0].resolveTexture = resolveTexture;
        auto* attachment = pass.sampleBufferAttachments[0];
        attachment.sampleBuffer = samples;
        attachment.startOfVertexSampleIndex = 0;
        attachment.endOfVertexSampleIndex = 1;
        attachment.startOfFragmentSampleIndex = 2;
        attachment.endOfFragmentSampleIndex = 3;
        const auto before = readStats();
        auto cb = [queue commandBuffer];
        auto encoder = [cb renderCommandEncoderWithDescriptor:pass];
        require(encoder != nil, "dm181 render encoder");
        [encoder setRenderPipelineState:pipeline];
        [encoder setVertexBuffer:vertex offset:0 atIndex:0];
        for (unsigned d = 0; d < draws; ++d)
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder endEncoding];
        finish(cb);
        const auto after = readStats();
        const auto t = values([samples resolveCounterRange:NSMakeRange(0, 4)]);
        require(t.size() == 4 && written(t[0]) && written(t[1]) && written(t[2]) && written(t[3]),
                "dm181 every render stage index has a GPU value");
        require(t[0] <= t[1] && t[1] <= t[3] && t[0] <= t[2] && t[2] <= t[3], "dm181 the stages lie inside the pass");
        return std::pair{t, after.binDraws - before.binDraws};
    };
    {
        auto* desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:1024
                                                                       height:1024 mipmapped:NO];
        desc.textureType = MTLTextureType2DMultisample;
        desc.sampleCount = 4;
        desc.storageMode = MTLStorageModePrivate;
        desc.usage = MTLTextureUsageRenderTarget;
        auto color = [device newTextureWithDescriptor:desc];
        auto* single = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:1024
                                                                         height:1024 mipmapped:NO];
        single.storageMode = MTLStorageModePrivate;
        single.usage = MTLTextureUsageRenderTarget;
        auto resolved = [device newTextureWithDescriptor:single];
        require(color && resolved, "dm181 multisample targets");
        const auto [t, binned] = renderStages(color, resolved, msaa, 3);
        require(binned > 0, "dm181 the multisample pass ran with hardware binning");
        require(t[1] == t[2] && t[0] < t[2] && t[1] < t[3],
                "dm181 a binned pass's vertex/fragment transition is its own GPU stamp");

        auto* small = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64
                                                                        height:64 mipmapped:NO];
        small.storageMode = MTLStorageModePrivate;
        small.usage = MTLTextureUsageRenderTarget;
        auto target = [device newTextureWithDescriptor:small];
        const auto [s, sysmemBinned] = renderStages(target, nil, flat, 1);
        require(sysmemBinned == 0 && s[2] == s[0] && s[1] == s[3],
                "dm181 a SYSMEM pass's stages span the pass edges");
    }

    // 3. Allocation failures while the samples of a pass descriptor are read. The injector interposes
    //    operator new; under ASan the sanitizer's own operator new takes those calls, so the plain run
    //    carries this block.
#if __has_feature(address_sanitizer)
    puts("dm181 allocation injection skipped under ASan (the sanitizer owns operator new)");
#else
    {
        auto failAfter = symbol<decltype(&::dmFailAllocationAfter)>("dmFailAllocationAfter");
        auto failureHit = symbol<decltype(&::dmAllocationFailureHit)>("dmAllocationFailureHit");
        auto samples = sampleBuffer(2);
        const auto sweep = [&](bool blit) {
            for (int skipped = 0;; ++skipped) {
                require(skipped < 4096, "dm181 the allocation sweep ends");
                auto cb = [queue commandBuffer];
                id<MTLCommandEncoder> encoder = nil;
                auto* computePass = computeDescriptor(samples, 0, 1);
                auto* blitPass = [MTLBlitPassDescriptor blitPassDescriptor];
                blitPass.sampleBufferAttachments[0].sampleBuffer = samples;
                blitPass.sampleBufferAttachments[0].startOfEncoderSampleIndex = 0;
                blitPass.sampleBufferAttachments[0].endOfEncoderSampleIndex = 1;
                bool escaped = false;
                failAfter(skipped);
                try {
                    encoder = blit ? (id<MTLCommandEncoder>)[cb blitCommandEncoderWithDescriptor:blitPass]
                                   : (id<MTLCommandEncoder>)[cb computeCommandEncoderWithDescriptor:computePass];
                } catch (...) {
                    escaped = true;
                }
                const bool hit = failureHit();
                require(!escaped, "dm181 no C++ exception leaves a sampled encoder factory");
                if (encoder)
                    [encoder endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                if (!hit) {
                    require(encoder && cb.status == MTLCommandBufferStatusCompleted, "dm181 the unfailed factory works");
                    return skipped;
                }
                require(encoder || cb.status == MTLCommandBufferStatusError,
                        "dm181 a factory that returns nil fails its command buffer");
            }
        };
        const int computeAllocations = sweep(false), blitAllocations = sweep(true);
        require(computeAllocations > 0 && blitAllocations > 0, "dm181 the sampled factories allocate");
    }
#endif

    // 4. A resolve offset that is not a multiple of the constant buffer alignment (64 here).
    {
        auto samples = sampleBuffer(2);
        auto cb = [queue commandBuffer];
        auto encoder = [cb computeCommandEncoderWithDescriptor:computeDescriptor(samples, 0, 1)];
        dispatch(encoder);
        [encoder endEncoding];
        finish(cb);
        const auto t = values([samples resolveCounterRange:NSMakeRange(0, 2)]);
        auto destination = [device newBufferWithLength:64 options:shared];
        std::memset(destination.contents, 0x5a, 64);
        auto reader = [queue commandBuffer];
        auto blit = [reader blitCommandEncoder];
        [blit resolveCounters:samples inRange:NSMakeRange(0, 2) destinationBuffer:destination destinationOffset:4];
        [blit endEncoding];
        finish(reader);
        std::array<uint64_t, 2> resolved{};
        std::memcpy(resolved.data(), static_cast<const std::byte*>(destination.contents) + 4, 16);
        const auto bytes = static_cast<const uint8_t*>(destination.contents);
        bool outside = true;
        for (unsigned i = 0; i < 64; ++i)
            outside &= (i >= 4 && i < 20) || bytes[i] == 0x5a;
        require(written(t[0]) && resolved[0] == t[0] && resolved[1] == t[1] && outside,
                "dm181 a misaligned resolve writes exactly its values, as the Apple driver does");
    }
    puts("dm181 sampling review: fence rejoin, render stages, factory allocation failures, misaligned resolve");
}
