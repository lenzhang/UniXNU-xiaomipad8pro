/* SPDX-License-Identifier: MIT */

namespace dm46Fixture {

void expectTimestamps(NSData* data, std::initializer_list<uint64_t> expected, const char* reason)
{
    require(data && data.length == expected.size() * sizeof(uint64_t), reason);
    if (expected.size())
        require(std::memcmp(data.bytes, expected.begin(), data.length) == 0, reason);
}

id beginWrite(id samples, NSUInteger index)
{
    const auto sendBegin = reinterpret_cast<id (*)(id, SEL, NSUInteger)>(objc_msgSend);
    return sendBegin(samples, sel_registerName("beginCounterWriteAtIndex:"), index);
}

id begin(id samples, NSUInteger index, uint64_t fence)
{
    const auto bindFence = reinterpret_cast<BOOL (*)(id, SEL, uint64_t)>(objc_msgSend);
    id write = beginWrite(samples, index);
    require(write && bindFence(write, sel_registerName("bindCounterFence:"), fence),
            "bind a fresh Direct counter write to its fence");
    return write;
}

uint64_t* target(id write)
{
    const auto ticks = reinterpret_cast<uint64_t* (*)(id, SEL)>(objc_msgSend);
    return ticks(write, sel_registerName("counterTicks"));
}

bool retire(id write, uint64_t fence, IOReturn status = kIOReturnSuccess)
{
    const auto retireFence = reinterpret_cast<BOOL (*)(id, SEL, uint64_t, IOReturn)>(objc_msgSend);
    return retireFence(write, sel_registerName("retireCounterFence:status:"), fence, status);
}

void complete(id write, uint64_t fence, uint64_t ticks)
{
    *target(write) = ticks;
    require(retire(write, fence), "retire a Direct timestamp write");
}

} // namespace dm46Fixture

static void dm46(id<MTLDevice> device, char** argv)
{
    using namespace dm46Fixture;
    // The object-only fixture needs no shader compilation or GPU execution.
    for (unsigned i = 2; i <= 4; ++i)
        require(argv[i] && *argv[i], "missing Direct host fixture path");
    const auto before = readStats();
    id<MTLCounterSet> timestamp = nil;
    for (id<MTLCounterSet> set in device.counterSets) {
        if ([set.name isEqualToString:MTLCommonCounterSetTimestamp])
            timestamp = set;
    }
    require(timestamp.counters.count == 1 &&
            [timestamp.counters.firstObject.name isEqualToString:MTLCommonCounterTimestamp],
            "the Direct timestamp set contains the measured timestamp counter");
    require(![device supportsCounterSampling:(MTLCounterSamplingPoint)NSUIntegerMax],
            "unknown counter sampling point is not supported");

    auto descriptor = [MTLCounterSampleBufferDescriptor new];
    descriptor.counterSet = timestamp;
    descriptor.sampleCount = 4;
    descriptor.storageMode = MTLStorageModeShared;
    auto label = [NSMutableString stringWithString:@"timestamp samples"];
    descriptor.label = label;
    NSError* error = nil;
    auto samples = [device newCounterSampleBufferWithDescriptor:descriptor error:&error];
    [label appendString:@" changed"];
    descriptor.label = label;
    require(samples && !error && samples.device == device && samples.sampleCount == 4 &&
            [samples.label isEqualToString:@"timestamp samples"], "legacy sample buffer snapshots its descriptor");
    const auto middle = NSMakeRange(1, 2);
    const auto whole = NSMakeRange(0, 4);
    const auto wrapped = NSMakeRange(NSUIntegerMax - 1, 4);
    constexpr uint64_t missing = MTLCounterErrorValue;
    expectTimestamps([samples resolveCounterRange:middle], {missing, missing}, "two unsampled legacy slots occupy 16 bytes");
    expectTimestamps([samples resolveCounterRange:NSMakeRange(4, 0)], {}, "empty range at the end of a sample buffer");
    require(![samples resolveCounterRange:wrapped] && ![samples resolveCounterRange:NSMakeRange(3, 2)] &&
            ![samples resolveCounterRange:NSMakeRange(0, NSUIntegerMax / 8 + 1)], "invalid legacy resolve ranges return nil");

    require(!beginWrite(samples, samples.sampleCount), "an out-of-range sample has no write target");
    auto queue = [device newCommandQueue];
    auto command = [queue commandBuffer];
    auto encoder = [command computeCommandEncoder];
    require(encoder, "create a Direct encoder for the out-of-range sample");
    [encoder sampleCountersInBuffer:samples atSampleIndex:samples.sampleCount withBarrier:YES];
    [encoder endEncoding];
    [command commit];
    [command waitUntilCompleted];
    require(command.status == MTLCommandBufferStatusCompleted && !command.error,
            "an out-of-range sample leaves the command buffer healthy");
    expectTimestamps([samples resolveCounterRange:whole], {missing, missing, missing, missing},
                     "a skipped sample leaves the legacy allocation unsampled");

    auto first = begin(samples, 1, 1);
    *target(first) = 9;
    require(!retire(first, 2), "the wrong fence cannot publish a nonzero timestamp");
    expectTimestamps([samples resolveCounterRange:middle], {missing, missing}, "pending legacy slots remain unsampled");
    complete(first, 1, 9);
    auto old = begin(samples, 2, 3);
    auto latest = begin(samples, 2, 3);
    require(target(old) != target(latest), "overlapping submissions have distinct writable addresses");
    complete(latest, 3, 20);
    *target(old) = 99;
    require(!retire(old, 3), "an old generation on the same fence cannot overwrite the newer result");
    NSData* snapshot = [samples resolveCounterRange:middle];
    expectTimestamps(snapshot, {9, 20}, "the two raw ticks are packed consecutively in the snapshot");

    auto zero = begin(samples, 1, 4);
    expectTimestamps([samples resolveCounterRange:middle], {missing, 20}, "overwrite makes the old result unavailable immediately");
    complete(zero, 4, 0);
    auto failed = begin(samples, 2, 5);
    *target(failed) = 31;
    require(!retire(failed, 5, kIOReturnIOError) && !retire(failed, 5), "failed retirement cannot publish on retry");
    expectTimestamps([samples resolveCounterRange:whole], {missing, 0, missing, missing},
                     "legacy resolve distinguishes a valid zero from an unavailable sample");
    expectTimestamps(snapshot, {9, 20}, "later writes cannot modify an earlier CPU snapshot");

    descriptor.storageMode = MTLStorageModePrivate;
    auto privateSamples = [device newCounterSampleBufferWithDescriptor:descriptor error:&error];
    require(privateSamples && !error && ![privateSamples resolveCounterRange:middle], "private samples require GPU resolve");
    descriptor.storageMode = MTLStorageModeManaged;
    require(![device newCounterSampleBufferWithDescriptor:descriptor error:&error] &&
            [error.domain isEqualToString:MTLCounterErrorDomain] && error.code == MTLCounterSampleBufferErrorInvalid,
            "invalid legacy storage mode returns a counter error");
    descriptor.storageMode = MTLStorageModeShared;
    descriptor.sampleCount = NSUIntegerMax / 16 + 1;
    require(![device newCounterSampleBufferWithDescriptor:descriptor error:&error] &&
            error.code == MTLCounterSampleBufferErrorInvalid, "legacy slot allocation multiplication overflow is rejected");
    descriptor.sampleCount = 4;
    descriptor.counterSet = nil;
    require(![device newCounterSampleBufferWithDescriptor:descriptor error:&error] &&
            error.code == MTLCounterSampleBufferErrorInvalid, "a missing counter set is rejected");
    descriptor.counterSet = timestamp;

    __weak id<MTLCounterSampleBuffer> weakSamples;
    id retainedWrite;
    @autoreleasepool {
        auto temporary = [device newCounterSampleBufferWithDescriptor:descriptor error:&error];
        require(temporary && !error, "create a sample buffer for the lifetime check");
        weakSamples = temporary;
        retainedWrite = begin(temporary, 0, 6);
    }
    require(weakSamples, "a pending write extends the sample buffer lifetime");
    complete(retainedWrite, 6, 41);
    expectTimestamps([weakSamples resolveCounterRange:NSMakeRange(0, 1)], {41}, "retirement after releasing the caller's sample buffer");
    retainedWrite = nil;
    require(!weakSamples, "retirement leaves no ownership cycle");

    auto heapDescriptor = [MTL4CounterHeapDescriptor new];
    heapDescriptor.type = MTL4CounterHeapTypeInvalid;
    heapDescriptor.count = 4;
    require(![device sizeOfCounterHeapEntry:heapDescriptor.type] &&
            ![device newCounterHeapWithDescriptor:heapDescriptor error:&error] &&
            [error.domain isEqualToString:MTLCounterErrorDomain] && error.code == MTLCounterSampleBufferErrorInvalid,
            "unsupported heap entry type returns a counter error");
    heapDescriptor.type = MTL4CounterHeapTypeTimestamp;
    heapDescriptor.count = NSUIntegerMax / 16 + 1;
    require(![device newCounterHeapWithDescriptor:heapDescriptor error:&error] &&
            error.code == MTLCounterSampleBufferErrorInvalid, "heap slot allocation multiplication overflow is rejected");
    heapDescriptor.count = 4;
    auto heap = [device newCounterHeapWithDescriptor:heapDescriptor error:&error];
    require(heap && !error && heap.count == 4 && heap.type == MTL4CounterHeapTypeTimestamp &&
            [device sizeOfCounterHeapEntry:heap.type] == 8, "heap factory and packed timestamp entry size");
    require(![heap resolveCounterRange:wrapped], "wrapped heap resolve range returns nil");
    expectTimestamps([heap resolveCounterRange:middle], {0, 0}, "two unused heap entries occupy 16 bytes");
    require(!beginWrite(heap, NSUIntegerMax), "an out-of-range heap sample has no write target");
    expectTimestamps([heap resolveCounterRange:whole], {0, 0, 0, 0}, "a skipped sample leaves the heap empty");
    complete(begin(heap, 1, 7), 7, 9);
    auto oldHeap = begin(heap, 2, 8);
    auto latestHeap = begin(heap, 2, 9);
    complete(latestHeap, 9, 20);
    *target(oldHeap) = 99;
    require(!retire(oldHeap, 8), "older heap generation retired after its replacement");
    [heap invalidateCounterRange:wrapped];
    expectTimestamps([heap resolveCounterRange:whole], {0, 9, 20, 0},
                     "a wholly out-of-range invalidation leaves all heap entries intact");

    auto invalidated = begin(heap, 1, 10);
    [heap invalidateCounterRange:NSMakeRange(1, 1)];
    *target(invalidated) = 11;
    require(!retire(invalidated, 10), "invalidation defeats stale retirement");
    expectTimestamps([heap resolveCounterRange:middle], {0, 20}, "invalidating a heap entry leaves its neighbor intact");

    complete(begin(heap, 1, 11), 11, 12);
    auto tail = begin(heap, 3, 12);
    [heap invalidateCounterRange:NSMakeRange(2, NSUIntegerMax)];
    *target(tail) = 13;
    require(!retire(tail, 12), "clamped invalidation defeats stale retirement in the heap tail");
    expectTimestamps([heap resolveCounterRange:whole], {0, 12, 0, 0},
                     "an overflowing invalidate range clears only its in-bounds entries");

    const auto after = readStats();
    require(after.compute == before.compute && after.renders == before.renders &&
            after.blits == before.blits && after.retired == before.retired && after.legacy == before.legacy,
            "counter object retirement simulation and skipped samples issued no GPU commands");
}
