/* SPDX-License-Identifier: MIT */
#include "GpuTiming.hpp"

@interface NAMDirectCounter : NSObject <MTLCounter>
@end

@implementation NAMDirectCounter
- (NSString*)name { return MTLCommonCounterTimestamp; }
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
@end

static NSArray<id<MTLCounterSet>>* directCounterSets()
{
    static NSArray<id<MTLCounterSet>>* const sets = @[[NAMDirectCounterSet new]];
    return sets;
}

// The encoder lanes register their supported points here when they wire up
// ordered writes and retirement. D3's clock is already available.
static constexpr std::array<MTLCounterSamplingPoint, 0> directCounterSamplingPoints{};

struct alignas(8) CounterSlot { uint64_t ticks; uint32_t epoch, ready; };
static_assert(sizeof(CounterSlot) == 16 && sizeof(MTLCounterResultTimestamp) == 8);

@class NAMDirectCounterWrite;

@interface NAMDirectCounterStorage : NSObject {
@public
    std::mutex counterMutex;
    CounterSlot* slots;
    // Tokens retain this storage and erase their own entry before destruction.
    std::map<NSUInteger, const void*> pending;
    uint32_t nextEpoch;
@private
    BufferHandle _backing;
}
@property(nonatomic,readonly,strong) id<MTLDevice> device;
@property(nonatomic,readonly) NSUInteger count;
@property(atomic,copy) NSString* label;
- (instancetype)initWithDevice:(id<MTLDevice>)device count:(NSUInteger)count;
- (NAMDirectCounterWrite*)beginCounterWriteAtIndex:(NSUInteger)index;
@end

@interface NAMDirectCounterWrite : NSObject {
@public
    BufferHandle target; // The producer writes one uint64_t at offset zero.
    NAMDirectCounterStorage* owner;
    NSUInteger index;
    uint32_t epoch;
    std::optional<uint64_t> fence;
}
- (uint64_t*)counterTicks;
- (BOOL)bindCounterFence:(uint64_t)sequence;
- (BOOL)retireCounterFence:(uint64_t)sequence status:(IOReturn)status;
@end

@implementation NAMDirectCounterWrite
- (uint64_t*)counterTicks
{
    return static_cast<uint64_t*>(piano_render_buffer_contents(target.get()));
}
- (BOOL)bindCounterFence:(uint64_t)sequence
{
    std::lock_guard lock(owner->counterMutex);
    if (fence)
        return NO;
    fence = sequence;
    return YES;
}
- (BOOL)retireCounterFence:(uint64_t)sequence status:(IOReturn)status
{
    // The submission owner calls this after its terminal fence result.
    std::lock_guard lock(owner->counterMutex);
    if (!fence || *fence != sequence)
        return NO;
    const auto found = owner->pending.find(index);
    if (found == owner->pending.end() || found->second != (__bridge const void*)self)
        return NO;
    owner->pending.erase(found);
    if (status != kIOReturnSuccess)
        return NO;
    owner->slots[index] = {*[self counterTicks], epoch, 1};
    return YES;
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
- (instancetype)initWithDevice:(id<MTLDevice>)device count:(NSUInteger)count
{
    if (!(self = [super init]))
        return nil;
    _device = device;
    _count = count;
    if (count) {
        _backing = allocateMetal(count * sizeof(CounterSlot));
        slots = static_cast<CounterSlot*>(piano_render_buffer_contents(_backing.get()));
        std::uninitialized_value_construct_n(slots, count);
    }
    return self;
}
- (NAMDirectCounterWrite*)beginCounterWriteAtIndex:(NSUInteger)index
{
    if (index >= _count)
        throw std::out_of_range("Direct counter sample index is outside the allocation");
    auto* write = [NAMDirectCounterWrite new];
    // Each submitted generation has its own address. An older GPU write
    // can arrive even after its replacement has retired.
    write->target = allocateMetal(sizeof(uint64_t));
    new ([write counterTicks]) uint64_t{};
    write->owner = self;
    write->index = index;
    std::lock_guard lock(counterMutex);
    write->epoch = ++nextEpoch;
    pending.insert_or_assign(index, (__bridge const void*)write);
    slots[index].ready = 0;
    return write;
}
@end

static bool directCounterRange(NSRange range, NSUInteger count)
{
    return range.location <= count && range.length <= count - range.location;
}

static NSData* resolveSamples(id samples, NSRange range, bool heap)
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
        // Match the hardware tick domain in D3's CPU/GPU clock pair.
        results[i] = slot.ready ? native::detail::timing::counter_delta(0, slot.ticks) :
            (heap ? 0 : MTLCounterErrorValue);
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
    return self.storageMode == MTLStorageModeShared ? resolveSamples(self, range, false) : nil;
}
@end

API_AVAILABLE(macos(26.0))
@interface NAMDirectCounterHeap : NAMDirectCounterStorage <MTL4CounterHeap>
@end

@implementation NAMDirectCounterHeap
- (MTL4CounterHeapType)type { return MTL4CounterHeapTypeTimestamp; }
- (NSData*)resolveCounterRange:(NSRange)range { return resolveSamples(self, range, true); }
- (void)invalidateCounterRange:(NSRange)range
{
    if (!directCounterRange(range, self.count))
        [NSException raise:NSRangeException format:@"Direct counter heap invalidation range is out of bounds"];
    if (!range.length)
        return;
    std::lock_guard lock(counterMutex);
    pending.erase(pending.lower_bound(range.location), pending.lower_bound(range.location + range.length));
    std::fill_n(slots + range.location, range.length, CounterSlot{});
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
        if (!storage)
            throw std::bad_alloc();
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
