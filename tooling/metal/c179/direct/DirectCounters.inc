/* SPDX-License-Identifier: MIT */
#include "GpuTiming.hpp"

@interface NAMDirectCounter : NSObject <MTLCounter>
@end

@implementation NAMDirectCounter
- (NSString*)name { return MTLCommonCounterTimestamp; }
- (NSMethodSignature*)methodSignatureForSelector:(SEL)selector
{
    return [super methodSignatureForSelector:selector] ?: directProtocolSignature(self, selector);
}
- (void)forwardInvocation:(NSInvocation*)invocation
{
    forwardUnsupportedDirectInvocation(invocation);
}
@end

@interface NAMDirectCounterSet : NSObject <MTLCounterSet>
@end

@implementation NAMDirectCounterSet
- (NSString*)name { return MTLCommonCounterSetTimestamp; }
- (NSArray<id<MTLCounter>>*)counters
{
    static NSArray<id<MTLCounter>>* const counters = @[[NAMDirectCounter new]];
    return counters;
}
- (NSMethodSignature*)methodSignatureForSelector:(SEL)selector
{
    return [super methodSignatureForSelector:selector] ?: directProtocolSignature(self, selector);
}
- (void)forwardInvocation:(NSInvocation*)invocation
{
    forwardUnsupportedDirectInvocation(invocation);
}
@end

static NSArray<id<MTLCounterSet>>* directCounterSets()
{
    static NSArray<id<MTLCounterSet>>* const sets = @[[NAMDirectCounterSet new]];
    return sets;
}

// Stage-boundary sampling (W-157): every pass's GPU work carries CP_ALWAYS_ON_COUNTER stamps the
// GPU writes at the start of its first IB and after the WFI + CP_BARRIER that closes its last IB
// (GpuTiming.cpp instrument_endpoints, Turnip's tu_CmdWriteTimestamp2 sequence). A sampled pass
// publishes those values into its slots once its work has retired (DirectPassSampling below).
// Draw, dispatch and blit boundaries are not offered: they would need a WFI + CP_BARRIER + stamp per
// command (a full drain each), and inside a GMEM pass a draw stamp is replayed per tile. The Mac
// (M5 Pro) answers the same: stage boundary only.
static constexpr std::array directCounterSamplingPoints{MTLCounterSamplingPointAtStageBoundary};

// Slot state: never written (resolves to 0, as Metal on the Mac resolves an unwritten sample),
// a GPU value, or a write whose GPU work failed (MTLCounterErrorValue).
enum class CounterSlotState : uint32_t { empty, value, error };
struct alignas(8) CounterSlot { uint64_t ticks; CounterSlotState state; uint32_t reserved; };
static_assert(sizeof(CounterSlot) == 16 && sizeof(MTLCounterResultTimestamp) == 8);

static bool directCounterWriteIndexValid(NSUInteger index, NSUInteger count)
{
    if (index < count)
        return true;
    piano::direct::record_failure(piano::direct::FailureReason::counter_range_invalid,
                                  "op=sampleCounters cause=index_out_of_bounds");
    return false;
}

@class NAMDirectCounterWrite;

@interface NAMDirectCounterStorage : NSObject {
@public
    std::mutex counterMutex;
    std::vector<CounterSlot> slots;
    // Tokens retain this storage and erase their own entry before destruction.
    std::map<NSUInteger, const void*> pending;
}
@property(nonatomic,readonly,strong) id<MTLDevice> device;
@property(nonatomic,readonly) NSUInteger count;
@property(atomic,copy) NSString* label;
- (instancetype)initWithDevice:(id<MTLDevice>)device count:(NSUInteger)count;
// A nil token means the caller must skip the sample. Beginning a write leaves the slot's
// current value readable until the write retires (Metal on the Mac: an encoded or in-flight
// sample still resolves to the previous value).
- (NAMDirectCounterWrite*)beginCounterWriteAtIndex:(NSUInteger)index;
@end

@interface NAMDirectCounterWrite : NSObject {
@public
    NAMDirectCounterStorage* owner;
    NSUInteger index;
}
// Called after the GPU work that wrote the value retired; nullopt marks a failed write.
// The latest begun write of a slot wins; an older or invalidated write publishes nothing.
- (BOOL)retireWithTicks:(std::optional<uint64_t>)ticks;
@end

@implementation NAMDirectCounterWrite
- (BOOL)retireWithTicks:(std::optional<uint64_t>)ticks
{
    std::lock_guard lock(owner->counterMutex);
    const auto found = owner->pending.find(index);
    if (found == owner->pending.end() || found->second != (__bridge const void*)self)
        return NO;
    owner->pending.erase(found);
    owner->slots[index] = ticks ? CounterSlot{*ticks, CounterSlotState::value, 0} :
                                  CounterSlot{0, CounterSlotState::error, 0};
    return ticks.has_value();
}
- (void)dealloc
{
    if (!owner)
        return;
    std::lock_guard lock(owner->counterMutex);
    const auto found = owner->pending.find(index);
    if (found != owner->pending.end() && found->second == (__bridge const void*)self)
        owner->pending.erase(found);
}
@end

@implementation NAMDirectCounterStorage
- (NSMethodSignature*)methodSignatureForSelector:(SEL)selector
{
    return [super methodSignatureForSelector:selector] ?: directProtocolSignature(self, selector);
}
- (void)forwardInvocation:(NSInvocation*)invocation
{
    forwardUnsupportedDirectInvocation(invocation);
}
- (instancetype)initWithDevice:(id<MTLDevice>)device count:(NSUInteger)count
{
    if (!(self = [super init]))
        return nil;
    _device = device;
    _count = count;
    slots.resize(count, CounterSlot{0, CounterSlotState::empty, 0});
    return self;
}
- (NAMDirectCounterWrite*)beginCounterWriteAtIndex:(NSUInteger)index
{
    if (!directCounterWriteIndexValid(index, _count))
        return nil;
    auto* write = [NAMDirectCounterWrite new];
    try {
        if (write) {
            std::lock_guard lock(counterMutex);
            pending.insert_or_assign(index, (__bridge const void*)write);
            write->owner = self;
            write->index = index;
            return write;
        }
    } catch (const std::exception&) {
        // Failure to allocate the pending entry leaves the slot intact.
    }
    piano::direct::record_failure(piano::direct::FailureReason::creation_buffer_refused,
                                  "op=sampleCounters cause=counter_write_allocation_failed");
    return nil;
}
@end

static bool directCounterRange(NSRange range, NSUInteger count)
{
    return range.location <= count && range.length <= count - range.location;
}

// Resolved MTLCounterResultTimestamp values: GPU always-on ticks, the domain of
// sampleTimestamps:gpuTimestamp: and queryTimestampFrequency (19.2 MHz).
static NSData* resolveSamples(id samples, NSRange range)
{
    auto* storage = (NAMDirectCounterStorage*)samples;
    if (!storage || !directCounterRange(range, storage.count) || range.length > NSUIntegerMax / sizeof(uint64_t))
        return nil;
    if (!range.length)
        return [NSData data];
    auto* data = [NSMutableData dataWithLength:range.length * sizeof(uint64_t)];
    if (!data)
        return nil;
    auto* results = static_cast<uint64_t*>(data.mutableBytes);
    std::lock_guard lock(storage->counterMutex);
    for (NSUInteger i = 0; i < range.length; ++i) {
        const auto& slot = storage->slots[range.location + i];
        results[i] = slot.state == CounterSlotState::value ? slot.ticks :
            slot.state == CounterSlotState::error ? MTLCounterErrorValue : 0;
    }
    return data;
}

@interface NAMDirectSamples : NAMDirectCounterStorage <MTLCounterSampleBuffer>
@property(nonatomic) MTLStorageMode storageMode;
@end

@implementation NAMDirectSamples
- (NSUInteger)sampleCount { return self.count; }
- (NSData*)resolveCounterRange:(NSRange)range
{
    return self.storageMode == MTLStorageModeShared ? resolveSamples(self, range) : nil;
}
@end

// One pass's sample attachments (render, compute, blit or acceleration-structure pass descriptor).
// The command buffer brackets the pass's tasks: the start drains earlier work so the pass's
// endpoint records are its own, the end drains the pass and publishes the GPU stamps. The object
// retains the sample buffers until the pass publishes (a client may release them before the
// command buffer retires).
struct DirectPassSampling {
    // start / end: the first record's begin and the last record's end (the pass edges).
    // vertexEnd / fragmentStart (render): the engine reports them per chunk of a pass that asks
    // for them (GpuTiming SubmissionTimes): a binned GMEM chunk's stamp after its binning (vertex)
    // pass drained, before its first tile; a chunk with draws and no binning runs vertex and
    // fragment work interleaved over the whole chunk, so its stages span its edges. The latest
    // vertex end ends the vertex stage, the earliest fragment begin starts the fragment stage.
    enum class Point : uint8_t { start, end, vertexEnd, fragmentStart };
    struct Target {
        NAMDirectSamples* samples;
        NSUInteger index;
        Point point;
        NAMDirectCounterWrite* write = nil;
    };
    std::vector<Target> targets;
    native::detail::timing::EndpointRecords saved;
    bool started = false;
    // Work that does not record GPU endpoints on the command buffer (acceleration-structure
    // builds) is bracketed by GPU marker stamps before and after it.
    bool bracket = false;

    // A pass whose later tasks never ran (its command buffer failed between them) still
    // publishes MTLCounterErrorValue to the writes it began.
    ~DirectPassSampling() { abort(); }
    // Executed on the serial worker when the pass's first task begins.
    void start()
    {
        started = true;
        for (auto& target : targets)
            target.write = [target.samples beginCounterWriteAtIndex:target.index];
    }
    // The pass's endpoint records after its work retired (empty records: nothing ran).
    void publish(const native::detail::timing::EndpointRecords& records)
    {
        namespace timing = native::detail::timing;
        const auto first = timing::timestamps(records.first), last = timing::timestamps(records.last);
        const bool ordered = first && last && timing::counter_delta(first->begin, last->end) < timing::counter_period / 2;
        const auto within = [&](uint64_t tick) {
            return timing::counter_delta(first->begin, tick) <= timing::counter_delta(first->begin, last->end);
        };
        for (auto& target : targets) {
            if (!target.write)
                continue;
            std::optional<uint64_t> ticks;
            if (ordered) {
                switch (target.point) {
                case Point::start: ticks = first->begin; break;
                case Point::end: ticks = last->end; break;
                // Without stage-sampled chunks (the pass ran no render chunk of its own) the
                // stages span the pass; without vertex work the vertex stage ends where it began.
                case Point::vertexEnd:
                    ticks = !records.staged ? last->end : records.vertex_end.value_or(first->begin);
                    break;
                case Point::fragmentStart:
                    ticks = !records.staged ? first->begin : records.fragment_begin.value_or(first->begin);
                    break;
                }
                if (!within(*ticks))
                    ticks.reset();
            }
            [target.write retireWithTicks:ticks];
            target.write = nil;
        }
    }
    // The pass failed at run time: every begun write resolves to MTLCounterErrorValue.
    void abort() noexcept
    {
        for (auto& target : targets) {
            if (target.write)
                [target.write retireWithTicks:std::nullopt];
            target.write = nil;
        }
        started = false;
    }
};

// Reads up to four attachments (Metal's sample buffer attachment arrays). An index outside its
// sample buffer is skipped and counted, as the Apple driver skips it without validation.
template <typename Array>
static std::shared_ptr<DirectPassSampling> directPassSampling(Array* attachments, id<MTLDevice> device,
                                                              auto&& indices)
{
    std::shared_ptr<DirectPassSampling> sampling;
    for (NSUInteger i = 0; i < 4; ++i) {
        auto* attachment = attachments[i];
        id buffer = attachment.sampleBuffer;
        if (!buffer)
            continue;
        if (![buffer isKindOfClass:NAMDirectSamples.class] || [(NAMDirectSamples*)buffer device] != device) {
            piano::direct::record_failure(piano::direct::FailureReason::counter_range_invalid,
                                          "op=sampleBufferAttachments cause=foreign_sample_buffer");
            continue;
        }
        auto* samples = (NAMDirectSamples*)buffer;
        for (const auto& [index, point] : indices(attachment)) {
            if (index == MTLCounterDontSample || !directCounterWriteIndexValid(index, samples.sampleCount))
                continue;
            if (!sampling)
                sampling = std::make_shared<DirectPassSampling>();
            sampling->targets.push_back({samples, index, point});
        }
    }
    return sampling;
}

using DirectSamplePoint = DirectPassSampling::Point;

static std::shared_ptr<DirectPassSampling> directRenderPassSampling(MTLRenderPassDescriptor* descriptor, id<MTLDevice> device)
{
    return directPassSampling(descriptor.sampleBufferAttachments, device,
        [](MTLRenderPassSampleBufferAttachmentDescriptor* a) {
            return std::array<std::pair<NSUInteger, DirectSamplePoint>, 4>{{
                {a.startOfVertexSampleIndex, DirectSamplePoint::start}, {a.endOfVertexSampleIndex, DirectSamplePoint::vertexEnd},
                {a.startOfFragmentSampleIndex, DirectSamplePoint::fragmentStart}, {a.endOfFragmentSampleIndex, DirectSamplePoint::end}}};
        });
}

// Few passes carry a sample buffer: the two readers of the attachments below run only for one that does.
static bool directRenderPassHasSamples(__unsafe_unretained MTLRenderPassDescriptor* descriptor)
{
    void* attachments = directPeek(descriptor, @selector(sampleBufferAttachments));
    for (NSUInteger i = 0; i < 4; ++i)
        if (directPeek((__bridge id)directPeekAt(attachments, i), @selector(sampleBuffer)))
            return true;
    return false;
}

// The render pass asks for its vertex/fragment transition: its binned chunks stamp it.
static bool directRenderPassSamplesStages(MTLRenderPassDescriptor* descriptor)
{
    for (NSUInteger i = 0; i < 4; ++i) {
        auto* a = descriptor.sampleBufferAttachments[i];
        if (a.sampleBuffer && (a.endOfVertexSampleIndex != MTLCounterDontSample ||
                               a.startOfFragmentSampleIndex != MTLCounterDontSample))
            return true;
    }
    return false;
}

static std::shared_ptr<DirectPassSampling> directComputePassSampling(MTLComputePassDescriptor* descriptor, id<MTLDevice> device)
{
    return directPassSampling(descriptor.sampleBufferAttachments, device,
        [](MTLComputePassSampleBufferAttachmentDescriptor* a) {
            return std::array<std::pair<NSUInteger, DirectSamplePoint>, 2>{{
                {a.startOfEncoderSampleIndex, DirectSamplePoint::start}, {a.endOfEncoderSampleIndex, DirectSamplePoint::end}}};
        });
}

static std::shared_ptr<DirectPassSampling> directBlitPassSampling(MTLBlitPassDescriptor* descriptor, id<MTLDevice> device)
{
    return directPassSampling(descriptor.sampleBufferAttachments, device,
        [](MTLBlitPassSampleBufferAttachmentDescriptor* a) {
            return std::array<std::pair<NSUInteger, DirectSamplePoint>, 2>{{
                {a.startOfEncoderSampleIndex, DirectSamplePoint::start}, {a.endOfEncoderSampleIndex, DirectSamplePoint::end}}};
        });
}

static std::shared_ptr<DirectPassSampling> directAccelerationPassSampling(MTLAccelerationStructurePassDescriptor* descriptor,
                                                                          id<MTLDevice> device)
{
    auto sampling = directPassSampling(descriptor.sampleBufferAttachments, device,
        [](MTLAccelerationStructurePassSampleBufferAttachmentDescriptor* a) {
            return std::array<std::pair<NSUInteger, DirectSamplePoint>, 2>{{
                {a.startOfEncoderSampleIndex, DirectSamplePoint::start}, {a.endOfEncoderSampleIndex, DirectSamplePoint::end}}};
        });
    if (sampling)
        sampling->bracket = true;
    return sampling;
}

API_AVAILABLE(macos(26.0))
@interface NAMDirectCounterHeap : NAMDirectCounterStorage <MTL4CounterHeap>
@end

@implementation NAMDirectCounterHeap
- (MTL4CounterHeapType)type { return MTL4CounterHeapTypeTimestamp; }
- (NSData*)resolveCounterRange:(NSRange)range { return resolveSamples(self, range); }
- (void)invalidateCounterRange:(NSRange)range
{
    const auto count = self.count;
    if (!directCounterRange(range, count)) {
        piano::direct::record_failure(piano::direct::FailureReason::counter_range_invalid,
                                      "op=invalidateCounterRange cause=range_out_of_bounds");
        range.length = count - std::min(range.location, count);
    }
    if (!range.length)
        return;
    std::lock_guard lock(counterMutex);
    pending.erase(pending.lower_bound(range.location), pending.lower_bound(range.location + range.length));
    std::fill_n(slots.begin() + range.location, range.length, CounterSlot{0, CounterSlotState::empty, 0});
}
@end

static void directCounterError(NSError** error, MTLCounterSampleBufferError code, NSString* message)
{
    if (error)
        *error = [NSError errorWithDomain:MTLCounterErrorDomain code:code
                                userInfo:@{NSLocalizedDescriptionKey: message}];
}

static id newDirectCounterStorage(Class type, id<MTLDevice> device, NSUInteger count, NSError** error)
{
    if (count > NSUIntegerMax / sizeof(CounterSlot) || count > device.maxBufferLength / sizeof(CounterSlot)) {
        directCounterError(error, MTLCounterSampleBufferErrorInvalid, @"Direct counter allocation exceeds the buffer limit");
        return nil;
    }
    try {
        NAMDirectCounterStorage* storage = [[type alloc] initWithDevice:device count:count];
        if (!storage) {
            directCounterError(error, MTLCounterSampleBufferErrorOutOfMemory, @"Direct counter allocation failed");
            return nil;
        }
        if (error)
            *error = nil;
        return storage;
    } catch (const std::bad_alloc&) {
        directCounterError(error, MTLCounterSampleBufferErrorOutOfMemory, @"Direct counter allocation failed");
    } catch (const std::exception& e) {
        directCounterError(error, MTLCounterSampleBufferErrorInternal, @(e.what()));
    }
    return nil;
}
