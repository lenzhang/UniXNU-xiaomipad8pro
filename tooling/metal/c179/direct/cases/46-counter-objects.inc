/* SPDX-License-Identifier: MIT */

namespace dm46Fixture {

void expectTimestamps(NSData* data, std::initializer_list<uint64_t> expected, const char* reason)
{
    require(data && data.length == expected.size() * sizeof(uint64_t), reason);
    if (expected.size())
        require(std::memcmp(data.bytes, expected.begin(), data.length) == 0, reason);
}

id begin(id samples, NSUInteger index)
{
    const auto sendBegin = reinterpret_cast<id (*)(id, SEL, NSUInteger)>(objc_msgSend);
    return sendBegin(samples, sel_registerName("beginCounterWriteAtIndex:"), index);
}

// The GPU work that wrote the value retired (nullopt: it failed).
bool retire(id write, std::optional<uint64_t> ticks)
{
    const auto send = reinterpret_cast<BOOL (*)(id, SEL, std::optional<uint64_t>)>(objc_msgSend);
    return send(write, sel_registerName("retireWithTicks:"), ticks);
}

void complete(id write, uint64_t ticks)
{
    require(write && retire(write, ticks), "retire a Direct timestamp write");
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
    require([device supportsCounterSampling:MTLCounterSamplingPointAtStageBoundary] &&
            ![device supportsCounterSampling:MTLCounterSamplingPointAtDrawBoundary] &&
            ![device supportsCounterSampling:MTLCounterSamplingPointAtDispatchBoundary] &&
            ![device supportsCounterSampling:MTLCounterSamplingPointAtBlitBoundary],
            "stage boundary sampling only");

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
    constexpr uint64_t failedValue = MTLCounterErrorValue;
    // Metal on the Mac (M5 Pro, 27.2): a never-written sample resolves to 0.
    expectTimestamps([samples resolveCounterRange:middle], {0, 0}, "two unsampled legacy slots resolve to zero");
    expectTimestamps([samples resolveCounterRange:NSMakeRange(4, 0)], {}, "empty range at the end of a sample buffer");
    require(![samples resolveCounterRange:wrapped] && ![samples resolveCounterRange:NSMakeRange(3, 2)] &&
            ![samples resolveCounterRange:NSMakeRange(0, NSUIntegerMax / 8 + 1)], "invalid legacy resolve ranges return nil");

    require(!begin(samples, samples.sampleCount), "an out-of-range sample has no write");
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
    expectTimestamps([samples resolveCounterRange:whole], {0, 0, 0, 0},
                     "a skipped sample leaves the legacy allocation unsampled");

    complete(begin(samples, 1), 9);
    auto old = begin(samples, 2);
    auto latest = begin(samples, 2);
    // Metal on the Mac: an encoded or in-flight sample still resolves to the previous value.
    expectTimestamps([samples resolveCounterRange:middle], {9, 0}, "a pending write leaves the slot readable");
    complete(latest, 20);
    require(!retire(old, 99), "an older write of the same slot cannot overwrite the newer result");
    NSData* snapshot = [samples resolveCounterRange:middle];
    expectTimestamps(snapshot, {9, 20}, "the two raw ticks are packed consecutively in the snapshot");

    auto replaced = begin(samples, 1);
    expectTimestamps([samples resolveCounterRange:middle], {9, 20}, "a begun replacement keeps the old result until it retires");
    complete(replaced, 0);
    auto failed = begin(samples, 2);
    require(!retire(failed, std::nullopt) && !retire(failed, 31), "failed retirement cannot publish on retry");
    expectTimestamps([samples resolveCounterRange:whole], {0, 0, failedValue, 0},
                     "a failed write resolves to the counter error value, a valid zero to zero");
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
        retainedWrite = begin(temporary, 0);
    }
    require(weakSamples, "a pending write extends the sample buffer lifetime");
    complete(retainedWrite, 41);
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
    require(!begin(heap, NSUIntegerMax), "an out-of-range heap sample has no write");
    expectTimestamps([heap resolveCounterRange:whole], {0, 0, 0, 0}, "a skipped sample leaves the heap empty");
    complete(begin(heap, 1), 9);
    auto oldHeap = begin(heap, 2);
    complete(begin(heap, 2), 20);
    require(!retire(oldHeap, 99), "older heap generation retired after its replacement");
    [heap invalidateCounterRange:wrapped];
    expectTimestamps([heap resolveCounterRange:whole], {0, 9, 20, 0},
                     "a wholly out-of-range invalidation leaves all heap entries intact");

    auto invalidated = begin(heap, 1);
    [heap invalidateCounterRange:NSMakeRange(1, 1)];
    require(!retire(invalidated, 11), "invalidation defeats stale retirement");
    expectTimestamps([heap resolveCounterRange:middle], {0, 20}, "invalidating a heap entry leaves its neighbor intact");

    complete(begin(heap, 1), 12);
    auto tail = begin(heap, 3);
    [heap invalidateCounterRange:NSMakeRange(2, NSUIntegerMax)];
    require(!retire(tail, 13), "clamped invalidation defeats stale retirement in the heap tail");
    expectTimestamps([heap resolveCounterRange:whole], {0, 12, 0, 0},
                     "an overflowing invalidate range clears only its in-bounds entries");

    const auto after = readStats();
    require(after.compute == before.compute && after.renders == before.renders &&
            after.blits == before.blits && after.retired == before.retired && after.legacy == before.legacy,
            "counter object retirement simulation and skipped samples issued no GPU commands");
}
