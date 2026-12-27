/* SPDX-License-Identifier: MIT */
// What a command buffer holds between a bind and its completion. The frontend is real; the GPU's part ends at
// prepareTasksFrom, and the test retires the work itself.
#import <Foundation/Foundation.h>
#include "DirectMetal.mm"
#include "DirectFailureAccounting.cpp"
#include "DriverStats.cpp"
#include "clock.inc"
#include <os/lock.h>
#include <pthread.h>
#include <thread>

extern "C" void piano_render_set_metal_residency_stats(void (*)(uint64_t*, uint64_t*)) {}
thread_local render::RenderResidencyScope* render::RenderResidencyScope::active_ = nullptr;
bool render::RuntimeTrace::any_heap_capturing() { return false; }

@interface HostCommand : NAMDirectCommandBuffer
@end
@implementation HostCommand
- (DirectTaskResult)prepareTasksFrom:(NSUInteger)first { return {}; }
@end

static unsigned checks, failures, skips;
static void check(bool ok, const char* what)
{
    ++checks;
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "FAIL %s\n", what);
    }
}

// Every block this thread takes from malloc while it counts, and which of them are still allocated.
extern "C" void (*malloc_logger)(uint32_t type, uintptr_t zone, uintptr_t a, uintptr_t b, uintptr_t result, uint32_t skip);
namespace heap {
struct Block { uintptr_t at; size_t bytes; };
static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
static Block blocks[1 << 14];
static size_t live, calls, bytes;
static pthread_t counting;   // no thread_local: its first use takes memory itself
static void note(uint32_t type, uintptr_t, uintptr_t a, uintptr_t b, uintptr_t result, uint32_t)
{
    const bool allocates = type & 2, frees = type & 4;
    if (!allocates && !frees)
        return;
    os_unfair_lock_lock(&lock);
    if (frees)
        for (size_t i = 0; i < live; ++i)
            if (blocks[i].at == a) {
                blocks[i] = blocks[--live];
                break;
            }
    if (allocates && counting == pthread_self() && result && live < std::size(blocks)) {
        const size_t size = frees ? b : a;
        blocks[live++] = {result, size};
        ++calls;
        bytes += size;
    }
    os_unfair_lock_unlock(&lock);
}
static void count(dispatch_block_t body)
{
    live = calls = bytes = 0;
    counting = pthread_self();
    body();
    counting = nullptr;
}
static size_t liveBytes()
{
    size_t sum = 0;
    os_unfair_lock_lock(&lock);
    for (size_t i = 0; i < live; ++i)
        sum += blocks[i].bytes;
    os_unfair_lock_unlock(&lock);
    return sum;
}
}

// Equal to every other one: only its address tells it apart.
static std::atomic<unsigned> released;
@interface Probe : NSObject {
@public
    dispatch_block_t last;
}
@end
@implementation Probe
- (BOOL)isEqual:(id)other { return [other isKindOfClass:Probe.class]; }
- (NSUInteger)hash { return 1; }
- (void)dealloc
{
    ++released;
    if (last)
        last();
}
@end

static long references(id object) { return CFGetRetainCount((__bridge CFTypeRef)object); }

static HostCommand* command(NAMDirectQueue* queue, BOOL retained = YES)
{
    auto* cb = [HostCommand new];
    cb.queue = queue;
    [cb adoptQueuePolicyRetained:retained errorOptions:0 logState:nil];
    return cb;
}
static void start(HostCommand* cb)
{
    [cb commit];
    dispatch_sync(gDirectDeviceState->worker, ^{});
}
static void finish(HostCommand* cb)
{
    auto& state = *gDirectDeviceState;
    dispatch_sync(state.worker, ^{
        [cb finishExecution];
        [cb.queue completedBuffer];
    });
    [cb waitUntilCompleted];
    dispatch_sync(state.cleanup, ^{});
}
static NSArray<Probe*>* probes(size_t count)
{
    auto* list = [NSMutableArray new];
    for (size_t i = 0; i < count; ++i)
        [list addObject:[Probe new]];
    return list;
}

// Far more objects than the cache has places, each bound again and again.
static void owners(size_t count)
{
    auto* cb = command([NAMDirectQueue new]);
    released = 0;
    @autoreleasepool {
        auto* objects = probes(count);
        std::vector<long> before(count);
        for (size_t i = 0; i < count; ++i)
            before[i] = references(objects[i]);
        for (unsigned round = 0; round < 4; ++round)
            for (Probe* object in objects)
                [cb holdReference:object];
        [cb holdReference:nil];
        bool once = true;
        for (size_t i = 0; i < count; ++i)
            once &= references(objects[i]) == before[i] + 1;
        check(once, "each bound object has one more reference, however often it is bound");
    }
    check(released == 0, "equal objects are held apart");
    start(cb);
    check(released == 0, "held while committed");
    __block unsigned heard = 0;
    [cb addCompletedHandler:^(id<MTLCommandBuffer>) { heard = released; }];
    finish(cb);
    check(heard == count && released == count, "released once each, before the completion handler runs");
}

// The recorder's cost is that of one set of addresses, and a finished command buffer keeps none of it.
static void storage(size_t count)
{
    @autoreleasepool {
        auto* objects = probes(count);
        std::vector<__unsafe_unretained id> list(count);
        [objects getObjects:list.data() range:NSMakeRange(0, count)];
        size_t calls, bytes;
        {
            __block std::unordered_set<const void*> one;
            heap::count(^{
                for (__unsafe_unretained id object : list)
                    one.insert((__bridge const void*)object);
            });
            calls = heap::calls;
            bytes = heap::bytes;
        }
        auto* cb = command([NAMDirectQueue new]);
        [cb holdReference:nil];
        (void)cb.status;   // its monitor exists
        heap::count(^{
            for (unsigned round = 0; round < 2; ++round)
                for (__unsafe_unretained id object : list)
                    [cb holdReference:object];
        });
        const auto recorded = heap::liveBytes();
        std::printf("held=%zu allocations=%zu bytes=%zu (one set %zu, %zu)", count, heap::calls, heap::bytes, calls, bytes);
        check(heap::calls == calls && heap::bytes == bytes, "one owner per held object");
        start(cb);
        finish(cb);
        std::printf(" live while held=%zu after completion=%zu\n", recorded, heap::liveBytes());
        check(recorded && !heap::liveBytes(), "a finished command buffer keeps no storage for what it held");
    }
}

static void unretained()
{
    auto* cb = command([NAMDirectQueue new], NO);
    released = 0;
    @autoreleasepool { [cb holdReference:[Probe new]]; }
    check(released == 1, "a command buffer with unretained references holds nothing");
    start(cb);
    finish(cb);
}

static void abandoned()
{
    released = 0;
    @autoreleasepool {
        auto* cb = command([NAMDirectQueue new]);
        [cb beginEncoder];
        for (Probe* object in probes(100))
            [cb holdReference:object];
    }
    check(released == 100, "an abandoned command buffer lets go of everything, once");
}

static void refused()
{
    auto* cb = command([NAMDirectQueue new]);
    start(cb);
    released = 0;
    @autoreleasepool { [cb holdReference:[Probe new]]; }
    check(released == 1, "nothing is held after the commit");
    finish(cb);
    released = 0;
    @autoreleasepool { [cb holdReference:[Probe new]]; }
    check(released == 1, "nothing is held after the completion");
}

// A reservation nobody commits: the work behind it fails, and gives back what it holds before it says so.
static void stranded()
{
    auto* queue = [NAMDirectQueue new];
    __weak Probe* reserved = nil;
    @autoreleasepool {
        auto* first = command(queue);
        [first enqueue];
        auto* second = command(queue);
        released = 0;
        @autoreleasepool {
            Probe* mine = [Probe new];
            reserved = mine;
            [first holdReference:mine];
            [second holdReference:[Probe new]];
        }
        __block unsigned heard = 0;
        [second addCompletedHandler:^(id<MTLCommandBuffer>) { heard = released; }];
        start(second);
        check(released == 0, "held while an earlier reservation stalls the queue");
        [second waitUntilCompleted];
        check(second.status == MTLCommandBufferStatusError && heard == 1 && released == 1,
              "the stranded command buffer fails and lets go");
        @autoreleasepool { check(reserved != nil, "the reservation still holds its own"); }
    }
    @autoreleasepool { check(!reserved && released == 2, "the dropped reservation lets go"); }
    check(gDirectDeviceState->enqueueHole.timeouts == 1, "one stall");
}

@interface FixtureBuffer : NAMDirectBuffer
@property(nonatomic) uint64_t address;
@end
@implementation FixtureBuffer
- (uint64_t)gpuAddress { return self.address; }
- (DirectRange)directRange { return {self.address, 0, 0, self.length}; }
@end

static void reach()
{
    auto* cb = command([NAMDirectQueue new]);
    __weak FixtureBuffer* held = nil;
    @autoreleasepool {
        auto* buffer = [FixtureBuffer new];
        buffer.address = 0x4000;
        buffer.length = 64;
        held = buffer;
        [cb holdReference:buffer];
    }
    start(cb);
    @autoreleasepool {
        check(held && [[cb reachableStorage] containsObject:held], "an indirect command reaches what is only held");
        DirectICBResolver resolver(nil, cb);
        NSUInteger offset = 0;
        check(resolver.buffer(0x4000 + 8, nil, offset) == held && offset == 8, "and finds it by address");
    }
    finish(cb);
    @autoreleasepool { check(!held && ![cb reachableStorage].count, "nothing to reach after the completion"); }
}

// The heap trace asks by address, also for resources that are gone.
static void inspected()
{
    auto* cb = command([NAMDirectQueue new]);
    const void* gone;
    @autoreleasepool {
        Probe* object = [Probe new];
        gone = (__bridge const void*)object;
    }
    auto* root = [NAMDirectTexture new];
    auto* view = [NAMDirectTexture new];
    view->_rootTexture = root;
    auto* buffer = [FixtureBuffer new];
    const auto ask = [&](const void* address) { return [cb directHeapInspectResource:address lease:nullptr].detail; };
    check(ask(gone).empty(), "a freed address, nothing held");
    [cb holdReference:buffer];
    [cb holdReference:view];
    check(ask(gone).empty(), "a freed address is only compared");
    check(ask((__bridge const void*)buffer) == "open:held_refs", "a held resource");
    check(ask((__bridge const void*)root) == "open:held_refs(view)", "the texture of a held view");
    [cb holdReference:root];
    check(ask((__bridge const void*)root) == "open:held_refs", "held itself and by a view");
    start(cb);
    finish(cb);
    check(ask((__bridge const void*)buffer).empty(), "nothing after the completion");
}

// The last release runs the client's deallocator, which may use any command buffer.
static void reentered()
{
    auto* cb = command([NAMDirectQueue new]);
    auto* next = command([NAMDirectQueue new]);
    __weak HostCommand* same = cb;
    __block unsigned calls = 0;
    __block bool settled = true;
    released = 0;
    @autoreleasepool {
        auto* objects = probes(200);
        Probe* late = [Probe new];
        for (Probe* object in objects) {
            Probe* inner = [Probe new];
            object->last = ^{
                ++calls;
                HostCommand* finished = same;
                settled &= finished.status == MTLCommandBufferStatusCompleted && ![finished reachableStorage].count;
                settled &= [finished directHeapInspectResource:(__bridge const void*)late lease:nullptr].detail.empty();
                [finished holdReference:late];
                [next holdReference:inner];   // the last reference to it goes with this block
                if (calls == 100)
                    [next commit];
            };
            [cb holdReference:object];
            if (calls % 2)
                [cb holdReference:inner];
        }
    }
    start(cb);
    finish(cb);
    check(calls == 200 && settled, "deallocators may ask and record");
    check(released == 200 + 100 + 1, "each released once, what they handed on is held");
    dispatch_sync(gDirectDeviceState->worker, ^{});
    finish(next);
    check(released == 200 + 200 + 1, "handed-on objects released with the next command buffer");
}

// Child encoders of one command buffer bind the same resources from their own threads.
static void threads()
{
    constexpr size_t count = 300, workers = 8;
    auto* cb = command([NAMDirectQueue new]);
    released = 0;
    @autoreleasepool {
        auto* objects = probes(count);
        std::vector<long> before(count);
        for (size_t i = 0; i < count; ++i)
            before[i] = references(objects[i]);
        std::vector<std::thread> children;
        for (size_t worker = 0; worker < workers; ++worker)
            children.emplace_back([&, worker] {
                @autoreleasepool {
                    for (size_t i = 0; i < 20 * count; ++i)
                        [cb holdReference:objects[(i * (2 * worker + 1) + worker) % count]];
                }
            });
        for (auto& child : children)
            child.join();
        bool once = true;
        for (size_t i = 0; i < count; ++i)
            once &= references(objects[i]) == before[i] + 1;
        check(once, "eight threads, one reference per object");
    }
    check(!released, "held after the threads are gone");
    start(cb);
    finish(cb);
    check(released == count, "released once after parallel recording");
}

// The next object at a finished one's address is another object.
static void reused()
{
    auto* queue = [NAMDirectQueue new];
    unsigned again = 0;
    bool held = true, dropped = true;
    const void* before = nullptr;
    for (unsigned i = 0; i < 200; ++i) {
        auto* cb = command(queue);
        released = 0;
        @autoreleasepool {
            Probe* object = [Probe new];
            const void* address = (__bridge const void*)object;
            again += address == before;
            before = address;
            [cb holdReference:object];
        }
        held &= !released;
        start(cb);
        finish(cb);
        dropped &= released == 1;
    }
    check(held && dropped, "an object at a finished one's address is held and released itself");
#if !__has_feature(thread_sanitizer)   // it keeps freed memory back
    check(again, "addresses came again");
#endif
    std::printf("addresses reused=%u of 199\n", again);
}

static double nanoseconds(uint64_t ticks)
{
    static const mach_timebase_info_data_t base = [] { mach_timebase_info_data_t b; mach_timebase_info(&b); return b; }();
    return double(ticks) * base.numer / base.denom;
}
static double median(std::vector<double>& values)
{
    std::ranges::sort(values);
    return values[values.size() / 2];
}

// Binds as an application records them, through the compute encoder, and the release at the completion.
static void cost(size_t count, unsigned runs)
{
    @autoreleasepool {
        auto* device = [NAMDirectObject new];
        auto* buffers = [NSMutableArray new];
        for (size_t i = 0; i < count; ++i) {
            auto* buffer = [FixtureBuffer new];
            buffer.device = (id<MTLDevice>)device;
            [buffers addObject:buffer];
        }
        std::vector<__unsafe_unretained id> list(count);
        [buffers getObjects:list.data() range:NSMakeRange(0, count)];
        std::vector<double> first, repeat, release;
        auto* queue = [NAMDirectQueue new];
        for (unsigned run = 0; run < runs; ++run) @autoreleasepool {
            auto* cb = command(queue);
            auto* encoder = [NAMDirectComputeEncoder new];
            encoder.device = (id<MTLDevice>)device;
            encoder.commandBuffer = cb;
            const auto bind = [&] {
                for (size_t i = 0; i < count; ++i)
                    [encoder setBuffer:list[i] offset:0 atIndex:i % 16];
            };
            const auto t0 = mach_absolute_time();
            bind();
            const auto t1 = mach_absolute_time();
            bind();
            bind();
            const auto t2 = mach_absolute_time();
            encoder = nil;
            [cb commit];
            dispatch_sync(gDirectDeviceState->worker, ^{ [cb finishExecution]; [cb.queue completedBuffer]; });
            [cb waitUntilCompleted];
            dispatch_sync(gDirectDeviceState->cleanup, ^{});
            auto* last = command(queue);
            for (__unsafe_unretained id object : list)
                [last holdReference:object];
            const auto t3 = mach_absolute_time();
            [last releaseOwnersAndDispatchCompletion];
            const auto t4 = mach_absolute_time();
            first.push_back(nanoseconds(t1 - t0) / count);
            repeat.push_back(nanoseconds(t2 - t1) / count / 2);
            release.push_back(nanoseconds(t4 - t3) / count);
        }
        std::printf("cost objects=%-4zu runs=%u ns per object, median: first bind %.1f, bind again %.1f, release %.1f\n",
                    count, runs, median(first), median(repeat), median(release));
    }
}

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    @autoreleasepool {
        directrecord::gGate = directrecord::kOff;
        gDirectDeviceState = new DirectDeviceState;
        auto& state = *gDirectDeviceState;
        state.worker = dispatch_queue_create("life.worker", DISPATCH_QUEUE_SERIAL);
        state.cleanup = dispatch_queue_create("life.cleanup", DISPATCH_QUEUE_SERIAL);
        state.callbacks = dispatch_queue_create("life.callbacks", DISPATCH_QUEUE_SERIAL);
        dispatch_queue_set_specific(state.worker, &state.worker, &state, nullptr);
        piano::direct::set_failure_test_hooks(nullptr, [](const auto&) noexcept {});
        const std::string_view mode = argc > 1 ? argv[1] : "";
        if (mode == "--cost") {
            for (size_t count : {8, 64, 512})
                cost(count, 2001);
            return 0;
        }
        std::printf("CB bytes=%zu\n", class_getInstanceSize(NAMDirectCommandBuffer.class));
        owners(3);
        owners(1000);
#if __has_feature(thread_sanitizer)
        ++skips;   // its malloc does not report
#else
        malloc_logger = heap::note;
        storage(1);   // the runtime's own tables
        storage(8);
        storage(64);
        storage(1000);
        malloc_logger = nullptr;
#endif
        unretained();
        abandoned();
        refused();
        stranded();
        reach();
        inspected();
        reentered();
        threads();
        reused();
        check(!state.scheduled.timeouts && !state.completed.timeouts && !state.handlers.timeouts, "no timeouts");
        std::printf("%u checks, %u failures, %u skips\n", checks, failures, skips);
        return failures != 0;
    }
}
