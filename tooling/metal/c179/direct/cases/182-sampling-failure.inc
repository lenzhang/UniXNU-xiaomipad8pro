/* SPDX-License-Identifier: MIT */
// dm-182: a sampled pass whose GPU work fails at run time publishes MTLCounterErrorValue to the
// samples it began, not the values of an earlier pass (REVIEW-kimi-timestamp-counters-1224 P1-4,
// W-157). The +reject mode refuses the second submission before acceptance: the second command
// buffer's sampled compute pass. Without the fault both command buffers complete with values.
// DM_DEFAULT_MODES: +reject
#define DM_REJECT_ON 2

static void dm182(id<MTLDevice> device, char** argv)
{
    auto generic = library(device, argv[4]);
    NSError* error = nil;
    auto kernel = [device newComputePipelineStateWithFunction:[generic newFunctionWithName:@"generic_private"] error:&error];
    auto queue = [device newCommandQueue];
    auto work = [device newBufferWithLength:4096 options:shared];
    require(kernel && queue && work, "dm182 pipeline, queue and buffer");
    id<MTLCounterSet> timestamp = nil;
    for (id<MTLCounterSet> set in device.counterSets)
        if ([set.name isEqualToString:MTLCommonCounterSetTimestamp])
            timestamp = set;
    auto* descriptor = [MTLCounterSampleBufferDescriptor new];
    descriptor.counterSet = timestamp;
    descriptor.sampleCount = 2;
    descriptor.storageMode = MTLStorageModeShared;
    auto samples = [device newCounterSampleBufferWithDescriptor:descriptor error:&error];
    require(samples && !error, "dm182 sample buffer");
    const auto sampledPass = [&] {
        auto* pass = [MTLComputePassDescriptor computePassDescriptor];
        pass.sampleBufferAttachments[0].sampleBuffer = samples;
        pass.sampleBufferAttachments[0].startOfEncoderSampleIndex = 0;
        pass.sampleBufferAttachments[0].endOfEncoderSampleIndex = 1;
        auto cb = [queue commandBuffer];
        auto encoder = [cb computeCommandEncoderWithDescriptor:pass];
        [encoder setComputePipelineState:kernel];
        [encoder setBuffer:work offset:0 atIndex:0];
        [encoder dispatchThreadgroups:MTLSizeMake(2, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
        [encoder endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        return cb;
    };
    const auto read = [&] {
        NSData* data = [samples resolveCounterRange:NSMakeRange(0, 2)];
        std::array<uint64_t, 2> result{};
        require(data.length == sizeof(result), "dm182 resolve");
        std::memcpy(result.data(), data.bytes, sizeof(result));
        return result;
    };
    auto first = sampledPass();
    require(first.status == MTLCommandBufferStatusCompleted, "dm182 the first sampled pass completes");
    const auto published = read();
    require(published[0] && published[0] != MTLCounterErrorValue && published[0] <= published[1],
            "dm182 the first pass published GPU values");
    auto second = sampledPass();
    const auto after = read();
    if (second.status == MTLCommandBufferStatusError) {
        require(after[0] == MTLCounterErrorValue && after[1] == MTLCounterErrorValue,
                "dm182 a pass that failed at run time resolves to MTLCounterErrorValue");
        puts("dm182 failed sampled pass: MTLCounterErrorValue published");
    } else {
        require(second.status == MTLCommandBufferStatusCompleted && after[0] >= published[1] && after[0] <= after[1],
                "dm182 the second pass replaced the values");
        puts("dm182 two sampled passes: values replaced");
    }
}
