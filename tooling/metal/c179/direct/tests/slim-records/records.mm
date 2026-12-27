/* SPDX-License-Identifier: MIT */
// The frontend is real. Park at the worker's GPU boundary and drive issue and retirement separately.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#include <cassert>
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
void* operator new(size_t size)
{
    if (size == sizeof(uint32_t) && std::exchange(failFirstID, false))
        throw std::bad_alloc();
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
        check(!state.scheduled.timeouts && !state.completed.timeouts && !state.handlers.timeouts, "no timeouts");
        std::printf("%u checks, %u failures, 0 skips\n", checks, failures);
        return failures != 0;
    }
}
