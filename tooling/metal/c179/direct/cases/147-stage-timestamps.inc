/* SPDX-License-Identifier: MIT */
// dm-147: stage-boundary timestamp sampling (W-157). A pass descriptor's sample buffer attachments
// receive the GPU's always-on counter as written by the GPU at the pass's first IB and after the
// drain that closes its last IB; a blit resolveCounters: writes them, in command order and after the
// producing work retired, into a Shared or Private buffer. The mock writes its clock into the same
// endpoint words the GPU writes, so ordering, retirement and bounds are exercised as on the tablet.
// The answers Metal gives around the edges were measured on a Mac (M5 Pro): an unwritten sample
// resolves to 0, an encoded or in-flight sample still resolves to its previous value, an index
// outside the sample buffer is skipped without failing the command buffer.

namespace dm147Fixture {

std::vector<uint64_t> values(NSData* data)
{
    std::vector<uint64_t> result(data ? data.length / sizeof(uint64_t) : 0);
    if (!result.empty())
        std::memcpy(result.data(), data.bytes, data.length);
    return result;
}

std::vector<uint64_t> values(id<MTLBuffer> buffer, size_t count, size_t offset = 0)
{
    std::vector<uint64_t> result(count);
    std::memcpy(result.data(), static_cast<const std::byte*>(buffer.contents) + offset, count * sizeof(uint64_t));
    return result;
}

bool written(uint64_t value) { return value && value != MTLCounterErrorValue; }

} // namespace dm147Fixture

static void dm147(id<MTLDevice> device, char** argv)
{
    using namespace dm147Fixture;
    auto shaders = library(device, argv[2]);
    auto generic = library(device, argv[4]);
    NSError* error = nil;
    auto flat = renderPipeline(device, shaders, MTLPixelFormatBGRA8Unorm, false, false, false);
    auto kernel = [device newComputePipelineStateWithFunction:[generic newFunctionWithName:@"generic_private"] error:&error];
    auto queue = [device newCommandQueue];
    require(flat && kernel && queue, "dm147 pipelines and queue");
    NSString* executable = [@(argv[1]) stringByAppendingPathComponent:@"Contents/MacOS/NativeAdrenoMetal"];
    std::unique_ptr<void, decltype(&dlclose)> plugin(
        dlopen(executable.fileSystemRepresentation, RTLD_NOLOAD | RTLD_NOW | RTLD_LOCAL), dlclose);
    using FailureCount = uint64_t (*)() noexcept;
    const auto failures = reinterpret_cast<FailureCount>(dlsym(plugin.get(), "_ZN5piano6direct19total_failure_countEv"));
    require(plugin && failures, "dm147 find the Direct failure counter");

    id<MTLCounterSet> timestamp = nil;
    for (id<MTLCounterSet> set in device.counterSets)
        if ([set.name isEqualToString:MTLCommonCounterSetTimestamp])
            timestamp = set;
    require([device supportsCounterSampling:MTLCounterSamplingPointAtStageBoundary] &&
            ![device supportsCounterSampling:MTLCounterSamplingPointAtDrawBoundary] &&
            ![device supportsCounterSampling:MTLCounterSamplingPointAtDispatchBoundary] &&
            ![device supportsCounterSampling:MTLCounterSamplingPointAtTileDispatchBoundary] &&
            ![device supportsCounterSampling:MTLCounterSamplingPointAtBlitBoundary],
            "dm147 stage boundary is the one sampling point, as on the Mac");
    const auto sampleBuffer = [&](NSUInteger count, MTLStorageMode mode) {
        auto* descriptor = [MTLCounterSampleBufferDescriptor new];
        descriptor.counterSet = timestamp;
        descriptor.sampleCount = count;
        descriptor.storageMode = mode;
        NSError* failure = nil;
        id<MTLCounterSampleBuffer> result = [device newCounterSampleBufferWithDescriptor:descriptor error:&failure];
        require(result && !failure, "dm147 sample buffer");
        return result;
    };
    auto* targetDescriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                width:64 height:64 mipmapped:NO];
    targetDescriptor.storageMode = MTLStorageModePrivate;
    targetDescriptor.usage = MTLTextureUsageRenderTarget;
    auto target = [device newTextureWithDescriptor:targetDescriptor];
    auto vertex = [device newBufferWithBytes:vertices.data() length:sizeof(vertices) options:shared];
    auto work = [device newBufferWithLength:4096 options:shared];
    auto source = [device newBufferWithLength:4096 options:shared];
    auto copy = [device newBufferWithLength:4096 options:shared];
    require(target && vertex && work && source && copy, "dm147 resources");

    const NSUInteger skip = MTLCounterDontSample;
    const auto computePass = [&](id<MTLCommandBuffer> cb, id<MTLCounterSampleBuffer> samples, NSUInteger start,
                                 NSUInteger end, bool dispatch = true) {
        auto* pass = [MTLComputePassDescriptor computePassDescriptor];
        pass.sampleBufferAttachments[0].sampleBuffer = samples;
        pass.sampleBufferAttachments[0].startOfEncoderSampleIndex = start;
        pass.sampleBufferAttachments[0].endOfEncoderSampleIndex = end;
        auto encoder = [cb computeCommandEncoderWithDescriptor:pass];
        require(encoder != nil, "dm147 compute encoder");
        if (dispatch) {
            [encoder setComputePipelineState:kernel];
            [encoder setBuffer:work offset:0 atIndex:0];
            [encoder dispatchThreadgroups:MTLSizeMake(2, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
        }
        [encoder endEncoding];
    };
    const auto renderPass = [&](id<MTLCommandBuffer> cb, id<MTLCounterSampleBuffer> samples, NSUInteger start,
                                NSUInteger end, MTLLoadAction load = MTLLoadActionClear) {
        auto* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = load;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.sampleBufferAttachments[0].sampleBuffer = samples;
        pass.sampleBufferAttachments[0].startOfVertexSampleIndex = start;
        pass.sampleBufferAttachments[0].endOfVertexSampleIndex = skip;
        pass.sampleBufferAttachments[0].startOfFragmentSampleIndex = skip;
        pass.sampleBufferAttachments[0].endOfFragmentSampleIndex = end;
        auto encoder = [cb renderCommandEncoderWithDescriptor:pass];
        require(encoder != nil, "dm147 render encoder");
        [encoder setRenderPipelineState:flat];
        [encoder setVertexBuffer:vertex offset:0 atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [encoder endEncoding];
    };
    const auto blitPass = [&](id<MTLCommandBuffer> cb, id<MTLCounterSampleBuffer> samples, NSUInteger start,
                              NSUInteger end, bool work = true) {
        auto* pass = [MTLBlitPassDescriptor blitPassDescriptor];
        pass.sampleBufferAttachments[0].sampleBuffer = samples;
        pass.sampleBufferAttachments[0].startOfEncoderSampleIndex = start;
        pass.sampleBufferAttachments[0].endOfEncoderSampleIndex = end;
        auto encoder = [cb blitCommandEncoderWithDescriptor:pass];
        require(encoder != nil, "dm147 blit encoder");
        if (work)
            [encoder copyFromBuffer:source sourceOffset:0 toBuffer:copy destinationOffset:0 size:4096];
        [encoder endEncoding];
    };
    const auto resolve = [&](id<MTLCommandBuffer> cb, id<MTLCounterSampleBuffer> samples, NSRange range,
                             id<MTLBuffer> destination, NSUInteger offset) {
        auto encoder = [cb blitCommandEncoder];
        [encoder resolveCounters:samples inRange:range destinationBuffer:destination destinationOffset:offset];
        [encoder endEncoding];
    };

    // 1. Three passes with GPU work in one command buffer: start <= end per pass, each pass ends
    // before the next begins (a sampled pass is drained on both sides), all inside the clock window,
    // resolved by the GPU-ordered blit into a Private buffer, copied out, and the CPU resolve agrees.
    {
        auto samples = sampleBuffer(6, MTLStorageModeShared);
        auto resolvedPrivate = [device newBufferWithLength:256 + 48 options:MTLResourceStorageModePrivate];
        auto resolvedShared = [device newBufferWithLength:48 options:shared];
        auto readback = [device newBufferWithLength:48 options:shared];
        const auto before = readStats();
        MTLTimestamp cpu0 = 0, gpu0 = 0, cpu1 = 0, gpu1 = 0;
        [device sampleTimestamps:&cpu0 gpuTimestamp:&gpu0];
        auto cb = [queue commandBuffer];
        computePass(cb, samples, 0, 1);
        renderPass(cb, samples, 2, 3);
        blitPass(cb, samples, 4, 5);
        auto encoder = [cb blitCommandEncoder];
        [encoder resolveCounters:samples inRange:NSMakeRange(0, 6) destinationBuffer:resolvedPrivate destinationOffset:256];
        [encoder copyFromBuffer:resolvedPrivate sourceOffset:256 toBuffer:readback destinationOffset:0 size:48];
        [encoder resolveCounters:samples inRange:NSMakeRange(0, 6) destinationBuffer:resolvedShared destinationOffset:0];
        [encoder endEncoding];
        finish(cb);
        [device sampleTimestamps:&cpu1 gpuTimestamp:&gpu1];
        const auto after = readStats();
        require(after.compute > before.compute && after.renders > before.renders, "dm147 the three passes reached the GPU");
        const auto t = values(readback, 6);
        for (auto value : t)
            require(written(value), "dm147 every sampled boundary has a GPU value");
        for (unsigned p = 0; p < 3; ++p)
            require(t[2 * p] <= t[2 * p + 1], "dm147 a pass starts before it ends");
        for (unsigned p = 0; p + 1 < 3; ++p)
            require(t[2 * p + 1] <= t[2 * p + 2], "dm147 a sampled pass ends before the next one starts");
        for (auto value : t)
            require(value >= gpu0 && value <= gpu1, "dm147 the samples lie inside the sampleTimestamps window");
        require(values(resolvedShared, 6) == t && values([samples resolveCounterRange:NSMakeRange(0, 6)]) == t,
                "dm147 Shared, Private and CPU resolves agree");
        require(cb.GPUStartTime > 0 && cb.GPUStartTime <= cb.GPUEndTime, "dm147 the command buffer keeps its GPU times");
        // sampleTimestamps reports the CPU side in nanoseconds, as Metal on the Mac does.
        const auto nsBefore = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        MTLTimestamp cpu = 0, gpu = 0;
        [device sampleTimestamps:&cpu gpuTimestamp:&gpu];
        const auto nsAfter = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        require(cpu >= nsBefore - 1000 && cpu <= nsAfter + 1000 && cpu1 > cpu0,
                "dm147 sampleTimestamps CPU time is uptime nanoseconds");
    }

    // 2. Monotonic across command buffers of one queue.
    {
        auto samples = sampleBuffer(4, MTLStorageModeShared);
        auto first = [queue commandBuffer];
        renderPass(first, samples, 0, 1);
        auto second = [queue commandBuffer];
        computePass(second, samples, 2, 3);
        [first commit];
        finish(second);
        [first waitUntilCompleted];
        const auto t = values([samples resolveCounterRange:NSMakeRange(0, 4)]);
        require(t.size() == 4 && written(t[0]) && written(t[3]) && t[0] <= t[1] && t[1] <= t[2] && t[2] <= t[3],
                "dm147 samples are monotonic across the command buffers of a queue");
    }

    // 3. Resolve before the producing command buffer was committed: the slots keep their previous
    // values (0 when never written), as Metal does; after the producer retires they hold its values.
    {
        auto samples = sampleBuffer(2, MTLStorageModeShared);
        auto early = [device newBufferWithLength:16 options:shared];
        std::memset(early.contents, 0xa5, 16);
        auto producer = [queue commandBuffer];
        computePass(producer, samples, 0, 1);
        require(values([samples resolveCounterRange:NSMakeRange(0, 2)]) == std::vector<uint64_t>{0, 0},
                "dm147 an encoded sample resolves to the previous value");
        auto reader = [queue commandBuffer];
        resolve(reader, samples, NSMakeRange(0, 2), early, 0);
        finish(reader);
        require(values(early, 2) == std::vector<uint64_t>{0, 0}, "dm147 a resolve ahead of its producer sees the previous value");
        finish(producer);
        const auto first = values([samples resolveCounterRange:NSMakeRange(0, 2)]);
        require(written(first[0]) && first[0] <= first[1], "dm147 the producer published after it retired");
        // A second producer: encoded and in flight it leaves the first values readable.
        auto again = [queue commandBuffer];
        computePass(again, samples, 0, 1);
        require(values([samples resolveCounterRange:NSMakeRange(0, 2)]) == first, "dm147 a pending sample keeps the old value");
        finish(again);
        const auto second = values([samples resolveCounterRange:NSMakeRange(0, 2)]);
        require(second[0] >= first[1], "dm147 the later producer replaced the values");
    }

    // 4. Bounds: an attachment index outside the sample buffer is skipped and counted, a resolve
    // range or destination outside its bounds is skipped and counted; the command buffer completes
    // and no byte outside the destination range changes.
    {
        auto samples = sampleBuffer(2, MTLStorageModeShared);
        auto destination = [device newBufferWithLength:32 options:shared];
        std::memset(destination.contents, 0x5a, 32);
        const auto counted = failures();
        auto cb = [queue commandBuffer];
        computePass(cb, samples, 0, 5);
        resolve(cb, samples, NSMakeRange(1, 2), destination, 0);   // range past the sample count
        resolve(cb, samples, NSMakeRange(0, 2), destination, 24);  // 16 bytes do not fit at 24
        resolve(cb, samples, NSMakeRange(0, 2), destination, 40);  // offset past the buffer
        resolve(cb, samples, NSMakeRange(NSUIntegerMax, 2), destination, 0);
        resolve(cb, samples, NSMakeRange(0, 1), destination, 8);
        finish(cb);
        require(failures() == counted + 5, "dm147 every out-of-bounds index or range is counted once");
        const auto t = values([samples resolveCounterRange:NSMakeRange(0, 2)]);
        require(written(t[0]) && t[1] == 0, "dm147 the valid start index is written, the invalid end is skipped");
        const auto bytes = static_cast<const uint8_t*>(destination.contents);
        uint64_t resolved = 0;
        std::memcpy(&resolved, bytes + 8, 8);
        bool untouched = resolved == t[0];
        for (unsigned i = 0; i < 32; ++i)
            untouched &= (i >= 8 && i < 16) || bytes[i] == 0x5a;
        require(untouched, "dm147 a resolve writes exactly its range");
    }

    // 5. Lifetime: a sample buffer released after encoding stays alive until its pass published,
    // and is freed with the command buffer.
    {
        __weak id<MTLCounterSampleBuffer> weakSamples;
        auto destination = [device newBufferWithLength:16 options:shared];
        @autoreleasepool {
            auto cb = [queue commandBuffer];
            @autoreleasepool {
                auto samples = sampleBuffer(2, MTLStorageModeShared);
                weakSamples = samples;
                renderPass(cb, samples, 0, 1);
                resolve(cb, samples, NSMakeRange(0, 2), destination, 0);
            }
            require(weakSamples != nil, "dm147 the command buffer keeps a released sample buffer");
            finish(cb);
            const auto t = values(destination, 2);
            require(written(t[0]) && t[0] <= t[1], "dm147 a released sample buffer still receives its samples");
        }
        require(weakSamples == nil, "dm147 the sample buffer is freed with its command buffer");
    }

    // 6. Passes without GPU work still sample (Dawn's writeTimestamp is an empty blit pass with
    // only a start index; Dawn's compute pass may hold no dispatch).
    {
        auto samples = sampleBuffer(4, MTLStorageModeShared);
        auto cb = [queue commandBuffer];
        blitPass(cb, samples, 0, skip, false);
        computePass(cb, samples, 1, 2, false);
        blitPass(cb, samples, skip, 3, false);
        finish(cb);
        const auto t = values([samples resolveCounterRange:NSMakeRange(0, 4)]);
        require(written(t[0]) && written(t[1]) && written(t[2]) && written(t[3]) &&
                t[0] <= t[1] && t[1] <= t[2] && t[2] <= t[3], "dm147 empty passes sample in order");
    }

    // 7. Render pass merging stops at a sampled pass: two load/store passes on one target are one
    // GPU pass without samples and two with a sampled second pass, each with its own boundaries.
    {
        auto samples = sampleBuffer(2, MTLStorageModeShared);
        const auto passes = [&](bool sampled) {
            const auto before = readStats();
            auto cb = [queue commandBuffer];
            renderPass(cb, nil, skip, skip);
            renderPass(cb, sampled ? samples : nil, sampled ? 0 : skip, sampled ? 1 : skip, MTLLoadActionLoad);
            finish(cb);
            return readStats().renders - before.renders;
        };
        require(passes(false) == 1, "dm147 two unsampled passes merge");
        require(passes(true) == 2, "dm147 a sampled pass keeps its own GPU pass");
        const auto t = values([samples resolveCounterRange:NSMakeRange(0, 2)]);
        require(written(t[0]) && t[0] <= t[1], "dm147 the sampled pass has its own boundaries");
    }
    puts("dm147 stage-boundary timestamps: ordered, monotonic, resolved after retirement, bounds and lifetime held");
}
