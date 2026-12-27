/* SPDX-License-Identifier: MIT */
// The frontend is real. Park at the worker's GPU boundary and drive issue and retirement separately.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#include <atomic>

@interface SurfaceToken : NSObject {
@public
    std::atomic<int> uses;
}
@end
@implementation SurfaceToken
@end
#define IOSurfaceIncrementUseCount(s) (++((__bridge SurfaceToken*)(s))->uses)
#define IOSurfaceDecrementUseCount(s) (--((__bridge SurfaceToken*)(s))->uses)
#include "DirectMetal.mm"
#include "DirectFailureAccounting.cpp"
#include "DriverStats.cpp"
#include "clock.inc"

static decltype(&directMetalResidencyStats) residencyStats;
extern "C" void piano_render_set_metal_residency_stats(decltype(residencyStats) fn) { residencyStats = fn; }
thread_local render::RenderResidencyScope* render::RenderResidencyScope::active_ = nullptr;
bool render::RuntimeTrace::any_heap_capturing() { return false; }

@interface HostCommand : NAMDirectCommandBuffer
@end
@implementation HostCommand
- (DirectTaskResult)prepareTasksFrom:(NSUInteger)first { return {}; }
@end

static HostCommand* command(NAMDirectQueue* queue)
{
    auto* cb = [HostCommand new];
    cb.queue = queue;
    return cb;
}

// Only the calling thread, inside trackRange or commit. Do not disturb the worker.
static thread_local bool failFirstID;
struct Allocations { size_t calls, bytes; };
static thread_local Allocations* measure;
void* operator new(size_t size)
{
    if (size == sizeof(uint32_t) && std::exchange(failFirstID, false))
        throw std::bad_alloc();
    if (measure && (size == sizeof(DirectResidentSet) || size == 2 * sizeof(DirectResidentSet))) {
        ++measure->calls;
        measure->bytes += size;
    }
    if (auto* ptr = std::malloc(size ?: 1))
        return ptr;
    throw std::bad_alloc();
}
void operator delete(void* ptr) noexcept { std::free(ptr); }
void operator delete(void* ptr, size_t) noexcept { std::free(ptr); }

static unsigned checks, failures;
static void check(bool ok, const char* what)
{
    ++checks;
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "FAIL %s\n", what);
    }
}

@implementation NAMDirectCommandBuffer (Records)
- (const std::vector<uint32_t>&)written { return _writtenSurfaces; }
- (std::shared_ptr<DirectCommandResidency>)owner { return _commandResidency; }
- (bool)window { return _windowCompute; }
@end

static void start(HostCommand* cb)
{
    [cb commit];
    dispatch_sync(gDirectDeviceState->worker, ^{});
}

static void finish(HostCommand* cb, uint32_t flags)
{
    auto& state = *gDirectDeviceState;
    dispatch_sync(state.worker, ^{
        [cb finishExecution];
        [cb.queue completedBuffer];
    });
    [cb waitUntilCompleted];
    dispatch_sync(state.cleanup, ^{});
    std::vector<dstats::StageRecord> stages;
    [cb.queue stageRing]->snapshot(stages);
    check(!stages.empty() && stages.back().flags == flags, "terminal surface/error flags");
    check(cb.status == (flags & dstats::record_error ? MTLCommandBufferStatusError
                                                   : MTLCommandBufferStatusCompleted), "terminal status");
}

static void calculate(HostCommand* cb)
{
    native::Engine::Batch batch;
    batch.dispatches.emplace_back();
    [cb endComputeEncoder:std::move(batch) uploads:{} writebacks:{} trailingBarrier:NO lookups:nullptr];
}

static void surfaces()
{
    auto& state = *gDirectDeviceState;
    SurfaceToken *x = [SurfaceToken new], *y = [SurfaceToken new];
    DirectRange a{0, 0, 0, sizeof(uint32_t), 1}, b{0, 0, 0, sizeof(uint32_t), 2};
    state.surfaceRefs[a.surface] = {(__bridge IOSurfaceRef)x};
    state.surfaceRefs[b.surface] = {(__bridge IOSurfaceRef)y};
    auto* empty = command([NAMDirectQueue new]);
    start(empty);
    check([empty scheduleBoundaryCohort] == 0 && empty.status == MTLCommandBufferStatusScheduled, "empty at entry");
    finish(empty, 0);

    auto* compute = command([NAMDirectQueue new]);
    [compute beginEncoder];
    calculate(compute);
    start(compute);
    check([compute singleCompute] && [compute window], "calculate-only still leads a window");
    finish(compute, 0);

    auto* read = command([NAMDirectQueue new]);
    [read beginEncoder];
    [read trackRange:a write:false];
    [read endEncoder:nil];
    [read __waitUntilScheduledAsync:^(id<MTLCommandBuffer>) {}];
    start(read);
    check([read scheduleBoundaryCohort] == 1 && read.status == MTLCommandBufferStatusScheduled, "waiting reader");
    check(x->uses == 1 && state.pending(a, false) && !state.pending(a, true), "reader use and interval");
    finish(read, 0);

    auto* first = command([NAMDirectQueue new]);
    auto* second = command([NAMDirectQueue new]);
    [first beginEncoder];
    [first trackRange:a write:true];
    [first trackRange:b write:true];
    [first trackRange:a write:true];
    calculate(first);
    [second beginEncoder];
    [second trackRange:a write:true];
    [second endEncoder:nil];
    __block unsigned scheduled = 0;
    [second __waitUntilScheduledAsync:^(id<MTLCommandBuffer>) { ++scheduled; }];
    start(first);
    start(second);
    check(![first singleCompute] && ![first window], "writer excluded from compute window");
    check([first scheduleBoundaryCohort] == 2 && [second scheduleBoundaryCohort] == 3, "two writer cohorts");
    check(x->uses == 2 && y->uses == 1 && state.pending(a, true), "each writer holds each surface once");
    check(state.unsubmittedWrites.size() == 2 &&
          state.unsubmittedWrites.begin()->second.surfaces == std::vector<uint32_t>({1, 2}), "ordered unique IDs");
    dispatch_sync(state.worker, ^{ [second markScheduledAfterSubmitting:DirectScheduleReason::staging]; });
    dispatch_sync(state.callbacks, ^{});
    check(!scheduled && second.status == MTLCommandBufferStatusCommitted, "staging does not cover a write");
    dispatch_sync(state.worker, ^{ [second markScheduledAfterSubmitting:DirectScheduleReason::existingIssue]; });
    [second waitUntilScheduled];
    dispatch_sync(state.callbacks, ^{});
    check(scheduled == 1 && [second scheduleBoundaryCohort] == 3 && [second written] == std::vector<uint32_t>{1},
          "waiter released once at issue with written IDs intact");
    check(state.unsubmittedWrites.size() == 1 && x->uses == 2, "submitted but still in use");
    finish(second, dstats::record_writes_surface);
    check(x->uses == 1 && state.pending(a, true), "later writer retires first");
    dispatch_sync(state.worker, ^{ [first markScheduledAfterSubmitting:DirectScheduleReason::existingIssue]; });
    check(state.unsubmittedWrites.empty() && [first written] == std::vector<uint32_t>({1, 2}), "issued writer IDs");
    finish(first, dstats::record_writes_surface);

    auto* failed = command([NAMDirectQueue new]);
    [failed beginEncoder];
    [failed trackRange:b write:true];
    start(failed); // deliberately leave the encoder open
    check(failed.error && [failed scheduleBoundaryCohort] == 2 && y->uses == 1, "failed commit keeps written IDs");
    finish(failed, dstats::record_error | dstats::record_writes_surface);

    // Reject the first ID allocation in this offline process. The access itself has already been
    // recorded when push_back throws. Error completion must agree with the IDs available for handoff.
    auto* error = command([NAMDirectQueue new]);
    [error beginEncoder];
    failFirstID = true;
    try {
        [error trackRange:a write:true];
    } catch (const std::bad_alloc&) {
        [error fail:@"test allocation failure"];
    }
    failFirstID = false;
    [error endEncoder:nil];
    start(error);
    check(error.error && [error written].empty() && state.unsubmittedWrites.empty(), "first ID allocation failed");
    std::printf("failed insertion ids=%zu cohort=%u\n", [error written].size(), [error scheduleBoundaryCohort]);
    check([error scheduleBoundaryCohort] == 0, "no phantom surface writer on error");
    finish(error, dstats::record_error);
    check(!x->uses && !y->uses && state.inflight.empty() && state.unsubmittedWrites.empty(), "surface retirement");
    state.surfaceRefs.clear();
}

// Compare commits with the set's cached generation already built. The weak observer adds
// no owner. An extra array costs another reference per membership even at equal capacity.
static void memberships()
{
    for (unsigned count : {0u, 1u, 2u}) @autoreleasepool {
        auto* queue = [NAMDirectQueue new];
        auto* cb = command(queue);
        auto* set = [NAMDirectResidencySet new];
        if (count)
            [cb useResidencySet:set];
        if (count == 2)
            [queue addResidencySet:set];
        std::weak_ptr<const DirectResidentMemory> generation = [set residentMemory];
        const auto cached = generation.use_count();
        Allocations cost{};
        measure = &cost;
        [cb commit];
        measure = nullptr;
        dispatch_sync(gDirectDeviceState->worker, ^{});
        const auto references = generation.use_count() - cached;
        const auto& snapshot = [cb owner]->resident;
        std::printf("memberships=%u references=%ld capacity=%zu vector allocations=%zu bytes=%zu\n",
                    count, references, snapshot.capacity(), cost.calls, cost.bytes);
        check(snapshot.size() == count && (!count || !snapshot.front().queue) &&
              (count < 2 || (snapshot.back().queue && snapshot.back().memory == snapshot.front().memory)),
              "command and queue roles in one generation");
        check(references == long(count), "one strong reference per membership");
        check(cost.calls == (count != 0) && cost.bytes == count * sizeof(DirectResidentSet), "one exact allocation");
        finish(cb, 0);
        check(generation.use_count() == cached, "membership retirement");
    }
}

static std::atomic<unsigned> freed;
@interface FixtureBuffer : NAMDirectBuffer
@property(nonatomic) uint64_t address;
@end
@implementation FixtureBuffer
- (uint64_t)gpuAddress { return self.address; }
- (void)dealloc { ++freed; }
- (DirectRange)directRange { return {self.address, 0, 0, self.length}; }
@end
@interface FixtureTexture : NAMDirectTexture
@property(nonatomic) DirectRange region;
@end
@implementation FixtureTexture
- (DirectRange)directRange { return self.region; }
@end

static FixtureBuffer* buffer(uint64_t address)
{
    auto* storage = [FixtureBuffer new];
    storage.address = address;
    storage.length = sizeof(uint64_t);
    return storage;
}

static void reach()
{
    auto* queue = [NAMDirectQueue new];
    auto* cb = command(queue);
    auto* set = [NAMDirectResidencySet new];
    [cb useResidencySet:set];
    __weak FixtureBuffer* held = nil;
    __weak FixtureBuffer* named = nil;
    std::weak_ptr<const DirectResidentMemory> generation;
    @autoreleasepool {
        auto* before = buffer(0x1000);
        auto* atCommit = buffer(0x2000);
        auto* after = buffer(0x3000);
        auto* explicitUse = buffer(0x4000);
        held = atCommit;
        named = explicitUse;
        [set addAllocation:before];
        [set commit];
        auto* alias = [FixtureTexture new];
        alias.region = [atCommit directRange];
        auto* declared = [NSMutableSet set];
        auto link = std::make_shared<DirectRenderLink>();
        [cb beginEncoder];
        [cb retainResource:explicitUse usage:MTLResourceUsageRead];
        [cb lookUp:DirectPassLookups{@[declared, [NSMutableSet set]], {true, false}, {alias.region}, link}];
        [cb endEncoder:nil];
        (void)[alias gpuResourceID];
        [set removeAllAllocations];
        [set addAllocation:atCommit];
        [set commit];
        [queue addResidencySet:set];
        start(cb);
        generation = [set residentMemory];
        [queue removeResidencySet:set];
        [set removeAllAllocations];
        [set addAllocation:after];
        [set commit];
        check([declared containsObject:alias] && link->readsAttachment, "late handle and membership settled at commit");
        check([[cb owner]->resources containsObject:explicitUse], "explicit retains preserved");
        auto* storage = [cb reachableStorage];
        check([storage containsObject:atCommit] && ![storage containsObject:before] && ![storage containsObject:after],
              "set changes on both sides of commit");
        dispatch_sync(gDirectDeviceState->worker, ^{
            @autoreleasepool {
                DirectICBResolver resolver(nil, cb);
                NSUInteger offset = 0;
                check(resolver.buffer(atCommit.gpuAddress + 1, nil, offset) == atCommit && offset == 1,
                      "indirect lookup on worker");
            }
        });
    }
    @autoreleasepool { check(held && named, "committed and explicit buffers still live"); }
    const auto beforeCleanup = freed.load();
    finish(cb, 0);
    std::printf("released after cleanup=%u membershipAlive=%d explicitAlive=%d generationReferences=%ld\n",
                freed.load() - beforeCleanup, int(held != nil), int(named != nil), generation.use_count());
    check(generation.expired() && !held && !named && freed == beforeCleanup + 2, "both buffers released after cleanup");
    check(![cb reachableStorage].count, "no stale indirect access after release");
}

@interface FixtureHeap : NAMDirectHeap
@end
@implementation FixtureHeap
- (NSUInteger)allocatedSize { return self.usedSize; }
- (MTLHeapType)type { return MTLHeapTypeAutomatic; }
@end

static void leases()
{
    auto* heap = [FixtureHeap new];
    heap->ranges = std::make_shared<DirectHeapRanges>();
    auto* cb = command([NAMDirectQueue new]);
    auto* set = [NAMDirectResidencySet new];
    [cb useResidencySet:set];
    std::weak_ptr<DirectHeapLease> weak;
    @autoreleasepool {
        __attribute__((objc_precise_lifetime)) NAMDirectResource* resource = [NAMDirectResource new];
        auto lease = std::make_shared<DirectHeapLease>();
        weak = lease;
        lease->owner = heap->ranges;
        lease->resource = resource;
        lease->owner->used = sizeof(uint64_t);
        lease->entry = lease->owner->ranges.emplace(0, DirectHeapRanges::Entry{sizeof(uint64_t), lease});
        resource.noteHeapResourceReleased = ^{ lease->noteResourceReleased(); };
        [set addAllocation:heap]; // too late for useResidencySet's initial lease scan
        [set commit];
        [cb.queue addResidencySet:set];
        start(cb);
        check([cb owner]->heapLeases.size() == 1, "shared heap lease held once");
        [cb.queue removeResidencySet:set];
        [set removeAllAllocations];
        [set commit];
    }
    check(!weak.expired() && heap->ranges->releasedRanges == 1 && heap.usedSize, "occupied after resource release");
    auto pending = [cb owner]; // the same ownership as pendingComputeResidency
    finish(cb, 0);
    check(!weak.expired() && heap.usedSize, "pending work keeps the lease after command cleanup");
    pending.reset();
    check(weak.expired() && !heap.usedSize && !heap->ranges->releasedRanges, "last GPU owner returns the range");
}

static void abandon()
{
    __weak FixtureBuffer* abandoned;
    @autoreleasepool {
        auto* cb = command([NAMDirectQueue new]);
        auto* set = [NAMDirectResidencySet new];
        auto* allocation = buffer(0x1000);
        abandoned = allocation;
        [set addAllocation:allocation];
        [cb useResidencySet:set];
        [cb beginEncoder];
        [cb retainResource:allocation usage:MTLResourceUsageRead];
        [cb endEncoder:nil];
    }
    check(!abandoned && gDirectDeviceState->inflight.empty(), "uncommitted abandonment");
    auto& state = *gDirectDeviceState;
    auto* cb = command([NAMDirectQueue new]);
    auto* set = [NAMDirectResidencySet new];
    auto* allocation = buffer(0x2000);
    [set addAllocation:allocation];
    [set commit];
    [cb.queue addResidencySet:set];
    [cb beginEncoder]; // a failed commit still has to keep its snapshot
    start(cb);
    [set removeAllAllocations];
    [set commit];
    [cb.queue removeResidencySet:set];
    state.lost = true;
    finish(cb, dstats::record_error);
    uint64_t lost, cache;
    residencyStats(&lost, &cache);
    check(lost == 2 && [state.abandonedResidency containsObject:set] &&
          [state.abandonedResidency containsObject:allocation], "lost-device capture uses commit membership");
}

int main()
{
    @autoreleasepool {
        directrecord::gGate = directrecord::kOff;
        gDirectDeviceState = new DirectDeviceState;
        auto& state = *gDirectDeviceState;
        state.worker = dispatch_queue_create("records.worker", DISPATCH_QUEUE_SERIAL);
        state.cleanup = dispatch_queue_create("records.cleanup", DISPATCH_QUEUE_SERIAL);
        state.callbacks = dispatch_queue_create("records.callbacks", DISPATCH_QUEUE_SERIAL);
        dispatch_queue_set_specific(state.worker, &state.worker, &state, nullptr);
        piano::direct::set_failure_test_hooks(nullptr, [](const auto&) noexcept {});
        std::printf("CB bytes=%zu\n", class_getInstanceSize(NAMDirectCommandBuffer.class));
        surfaces();
        memberships();
        reach();
        leases();
        abandon();
        check(!state.scheduled.timeouts && !state.completed.timeouts && !state.handlers.timeouts, "no timeouts");
        std::printf("%u checks, %u failures, 0 skips\n", checks, failures);
        return failures != 0;
    }
}
