/* SPDX-License-Identifier: MIT */
// dm-207: an encoder's end closes the stage-boundary sampling of that encoder and of no other. As soon as an encoder
// has ended, another thread may begin the next one on the same command buffer and open its sampling: the end of an
// acceleration structure encoder released the command buffer's lock before it closed its own.

namespace dm207Fixture {

IMP endEncoder;                 // the driver's -endEncoder:
dispatch_block_t afterEnd;      // runs once, on the ending thread, right after it returns

void hookedEndEncoder(id commands, SEL selector, dispatch_block_t task)
{
    ((void (*)(id, SEL, dispatch_block_t))endEncoder)(commands, selector, task);
    if (auto block = std::exchange(afterEnd, nil))
        block();
}

} // namespace dm207Fixture

static void dm207(id<MTLDevice> device, char**)
{
    using namespace dm207Fixture;
    auto queue = [device newCommandQueue];
    id<MTLCounterSet> timestamp = nil;
    for (id<MTLCounterSet> set in device.counterSets)
        if ([set.name isEqualToString:MTLCommonCounterSetTimestamp])
            timestamp = set;
    auto* counters = [MTLCounterSampleBufferDescriptor new];
    counters.counterSet = timestamp;
    counters.sampleCount = 4;
    counters.storageMode = MTLStorageModeShared;
    NSError* error = nil;
    id<MTLCounterSampleBuffer> samples = [device newCounterSampleBufferWithDescriptor:counters error:&error];
    auto source = [device newBufferWithLength:4096 options:shared], copy = [device newBufferWithLength:4096 options:shared];
    require(queue && samples && source && copy && device.supportsRaytracing, "dm207 fixture");

    auto commands = [queue commandBuffer];
    auto* first = [MTLAccelerationStructurePassDescriptor accelerationStructurePassDescriptor];
    first.sampleBufferAttachments[0].sampleBuffer = samples;
    first.sampleBufferAttachments[0].startOfEncoderSampleIndex = 0;
    first.sampleBufferAttachments[0].endOfEncoderSampleIndex = 1;
    auto builds = [commands accelerationStructureCommandEncoderWithDescriptor:first];
    auto* second = [MTLBlitPassDescriptor blitPassDescriptor];
    second.sampleBufferAttachments[0].sampleBuffer = samples;
    second.sampleBufferAttachments[0].startOfEncoderSampleIndex = 2;
    second.sampleBufferAttachments[0].endOfEncoderSampleIndex = 3;
    require(builds != nil, "dm207 acceleration structure encoder");

    // The other thread begins the next encoder at the first moment the command buffer lets it. The ending thread gives
    // it time to: where the end still holds the lock, the begin waits for it and this wait runs out.
    __block id<MTLBlitCommandEncoder> next = nil;
    auto begun = dispatch_semaphore_create(0);
    Method method = class_getInstanceMethod(object_getClass(commands), sel_registerName("endEncoder:"));
    require(method != nullptr, "dm207 find the encoder end");
    endEncoder = method_setImplementation(method, IMP(hookedEndEncoder));
    std::shared_ptr<void> restore(nullptr, [=](void*) { method_setImplementation(method, endEncoder); });
    afterEnd = ^{
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            next = [commands blitCommandEncoderWithDescriptor:second];
            dispatch_semaphore_signal(begun);
        });
        if (dispatch_semaphore_wait(begun, dispatch_time(DISPATCH_TIME_NOW, 200 * NSEC_PER_MSEC)) == 0)
            dispatch_semaphore_signal(begun);
    };
    [builds endEncoding];
    require(!afterEnd, "dm207 the end was seen");
    require(dispatch_semaphore_wait(begun, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0 && next,
            "dm207 the next encoder begins on another thread");
    [next copyFromBuffer:source sourceOffset:0 toBuffer:copy destinationOffset:0 size:4096];
    [next endEncoding];
    finish(commands);

    NSData* data = [samples resolveCounterRange:NSMakeRange(0, 4)];
    require(data.length == 4 * sizeof(uint64_t), "dm207 resolve");
    std::array<uint64_t, 4> values;
    std::memcpy(values.data(), data.bytes, sizeof(values));
    for (const uint64_t value : values)
        require(value && value != MTLCounterErrorValue, "dm207 every encoder writes its own samples");
    require(values[0] <= values[1] && values[1] <= values[2] && values[2] <= values[3],
            "dm207 the samples bracket their own encoders");
    std::printf("dm-207: an encoder's end closes its own sampling OK\n");
}
