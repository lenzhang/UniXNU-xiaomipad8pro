/* SPDX-License-Identifier: MIT */
// Independent VERIFY test for Direct shared events, written from the impl brief
// (the spec) BEFORE reading the implementation's own sharedevent_tests.mm.
//
// Spec points covered here:
//  - WindowServer frame replay: per frame newCommandBuffer + encodeWaitForEvent
//    (previous value) + render pass + encodeSignalEvent(value) + commit, with
//    values that repeat, decrease back to 0 and skip ahead; an event created by
//    a second Direct device object; a non-Direct MTLSharedEvent wrapper;
//    eventPort called on the same event every frame; 0 failed command buffers
//    over >= 1,000 frames.
//  - eventPort mach-right contract: one stable event-owned receive right, a
//    valid make-send right per call, recreated after caller deallocations drive
//    send urefs to zero, no accumulation while the caller retains rights,
//    released in dealloc; newSharedEventWithMachPort: answers the same event
//    object in-process and nil for foreign ports (incl. MACH_PORT_NULL).
//  - Legal Metal signal/wait forms must NOT fail the command buffer: lower,
//    equal or repeated values, value 0, waiting an already-reached value, an
//    event from another Direct device instance in-process, and foreign
//    MTLSharedEvent objects (signal via the public setSignaledValue:, wait via
//    the public signaledValue/notifyListener path).
//  - Real misuse still fails: encoding while an encoder is open and encoding
//    after commit, for both signal and wait, with a detail naming WHICH
//    condition fired (the two cases must be distinguishable).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <objc/runtime.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mach/mach.h>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>
#include <thread>
#include <vector>

namespace {

void require(bool condition, const char* reason)
{
    if (!condition)
        throw std::runtime_error(reason);
}

template <typename... Args>
void require(bool condition, const char* format, Args... args)
{
    if (!condition) {
        char text[512];
        std::snprintf(text, sizeof(text), format, args...);
        throw std::runtime_error(text);
    }
}

bool portRefs(mach_port_t port, mach_port_right_t right, mach_port_urefs_t* count)
{
    return mach_port_get_refs(mach_task_self(), port, right, count) == KERN_SUCCESS;
}

} // namespace

// eventPort is not declared on MTLSharedEvent; declare the interop pair here
// (same shape as the reference host harness) and guard with respondsToSelector.
@interface NSObject (VerifySharedEventInterop)
- (mach_port_t)eventPort;
- (id<MTLSharedEvent>)newSharedEventWithMachPort:(mach_port_t)port;
@end

namespace {

mach_port_t probeEventPort(id event, bool* missing)
{
    *missing = ![event respondsToSelector:@selector(eventPort)];
    if (*missing)
        return MACH_PORT_NULL;
    return [event eventPort];
}

id<MTLSharedEvent> probeSharedEventFromPort(id device, mach_port_t port, bool* missing)
{
    *missing = ![device respondsToSelector:@selector(newSharedEventWithMachPort:)];
    if (*missing)
        return nil;
    return [device newSharedEventWithMachPort:port];
}

} // namespace

// A foreign MTLSharedEvent: conforms to the protocol, is not our class, and
// reports a foreign device. Signal must land through its public
// setSignaledValue:, wait must be satisfied through its public signaledValue.
struct WrapperRegistration {
    uint64_t atValue;
    dispatch_queue_t queue;
    MTLSharedEventNotificationBlock block;
};
uint64_t gWrapperNotified = 0;
@interface ForeignWrapperEvent : NSObject <MTLSharedEvent> {
    std::atomic<uint64_t> _value;
    std::mutex _listenerMutex;
    std::vector<WrapperRegistration> _registrations;
}
- (uint64_t)value;
@end
@implementation ForeignWrapperEvent
- (instancetype)init
{
    if ((self = [super init]))
        _value.store(0, std::memory_order_relaxed);
    return self;
}
- (uint64_t)value { return _value.load(std::memory_order_acquire); }
- (uint64_t)signaledValue { return _value.load(std::memory_order_acquire); }
- (void)setSignaledValue:(uint64_t)next { _value.store(next, std::memory_order_release); }
- (id<MTLDevice>)device { return nil; }
@synthesize label = _label;
- (BOOL)waitUntilSignaledValue:(uint64_t)target timeoutMS:(uint64_t)milliseconds
{
    const auto limit = std::chrono::milliseconds(milliseconds);
    const auto start = std::chrono::steady_clock::now();
    while (_value.load(std::memory_order_acquire) < target) {
        if (milliseconds && std::chrono::steady_clock::now() - start > limit)
            return NO;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return YES;
}
- (void)notifyListener:(MTLSharedEventListener*)listener atValue:(uint64_t)target
                 block:(MTLSharedEventNotificationBlock)block
{
    if (!block)
        return;
    auto queue = listener.dispatchQueue ?: dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
    if (target <= _value.load(std::memory_order_acquire)) {
        dispatch_async(queue, ^{ block(self, _value.load()); ++gWrapperNotified; });
        return;
    }
    {
        std::lock_guard<std::mutex> lock(_listenerMutex);
        _registrations.push_back({target, queue, [block copy]});
    }
}
// Mirror of the public value write: fire registrations the value has reached.
- (void)publishValue:(uint64_t)next
{
    _value.store(next, std::memory_order_release);
    std::vector<WrapperRegistration> due;
    {
        std::lock_guard<std::mutex> lock(_listenerMutex);
        for (auto it = _registrations.begin(); it != _registrations.end();) {
            if (it->atValue <= next) {
                due.push_back(*it);
                it = _registrations.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& registration : due) {
        // The async block outlives the loop iteration: capture the queue and
        // the notification block by value, not the vector element reference.
        auto block = registration.block;
        auto queue = registration.queue;
        dispatch_async(queue, ^{ block(self, next); ++gWrapperNotified; });
    }
}
- (BOOL)supportsRollback { return NO; }
- (id)newEventHandle { return nil; }
- (MTLSharedEventHandle*)newSharedEventHandle { return nil; }
@end

// ============================================================================
// Harness: route the full production DirectMetal.mm + *.inc stack through an
// in-process mock (GraphicsMock transport, mock compute engine, render engine
// over the piano_render_transport callback table) so no IOKit device is needed.
// ============================================================================

#include "NativeAdrenoDirectShared.h"
#include "mock.hpp"
#include "render/DirectMetalBackend.hpp"
#include "render/DirectRenderC.h"
#include "tests/shared_event_transport.hpp"
#include "transport.hpp"

namespace piano::a830::render {

struct VerifyMockBackend {
    static inline std::atomic<bool> manualRenderProgress{false};
    std::shared_ptr<test::GraphicsMock> transport;
    std::unique_ptr<piano::a830::Engine> compute;
    piano_render_engine* render = nullptr;
    piano::a830::detail::MockLedger ledger{};

    explicit VerifyMockBackend(mach_port_t service)
    {
        (void)service;
        constexpr uint64_t vaSize = UINT64_C(4) << 30;
        transport = std::make_shared<test::GraphicsMock>(true, piano::a830::detail::MockOptions{
            .raytracing = false,
            .window_bytes = vaSize,
            .ledger = &ledger,
            .execute_endpoints = true,
        });
        NativeAdrenoAbiDeviceInfo info{};
        piano::a830::IovaWindow upper{};
        if (transport->query(NativeAdrenoMethodGetDeviceInfo, info) != kIOReturnSuccess ||
            !native_adreno_direct_partition(info.va_start, info.va_size, 4096, &upper.base, &upper.bytes))
            throw std::runtime_error("verify mock partition failed");
        setenv("PIANO_DIRECT_SHADER_CACHE", "0", 1);
        compute = std::make_unique<piano::a830::Engine>(transport, upper);

        struct Holder {
            std::shared_ptr<test::GraphicsMock> io;
            std::atomic<unsigned> refs{1};
        };
        auto* holder = new Holder{transport};
        piano_render_transport callbacks{
            .context = holder,
            .call = +[](void* ctx, uint32_t method, const void* in, size_t in_bytes,
                        void* out, size_t* out_bytes) -> int32_t {
                auto& io = *static_cast<Holder*>(ctx)->io;
                if (manualRenderProgress.load(std::memory_order_relaxed))
                    return io.call(method, in, in_bytes, out, out_bytes);
                return test::callWithRenderProgress(io, method, in, in_bytes, out, out_bytes);
            },
            .map_cpu = +[](void* ctx, uint32_t token, uint8_t coherent, uintptr_t* address,
                           size_t* bytes) -> int32_t {
                return static_cast<Holder*>(ctx)->io->map_cpu(token, coherent != 0, *address, *bytes);
            },
            .unmap_cpu = +[](void* ctx, uint32_t token, uintptr_t address) -> int32_t {
                return static_cast<Holder*>(ctx)->io->unmap_cpu(token, address);
            },
            .retain = +[](void* ctx) { ++static_cast<Holder*>(ctx)->refs; },
            .release = +[](void* ctx) {
                auto* h = static_cast<Holder*>(ctx);
                if (--h->refs == 0)
                    delete h;
            },
        };
        const int status = piano_render_engine_create_with_transport(
            &callbacks, info.va_start, upper.base - info.va_start, &render);
        callbacks.release(holder);
        if (status != PIANO_RENDER_OK || !render)
            throw std::runtime_error(piano_render_last_error());
    }

    ~VerifyMockBackend()
    {
        if (render)
            piano_render_engine_destroy(render);
    }

    VerifyMockBackend(const VerifyMockBackend&) = delete;
    VerifyMockBackend& operator=(const VerifyMockBackend&) = delete;
};

} // namespace piano::a830::render

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wprotocol"
#pragma clang diagnostic ignored "-Wincomplete-implementation"
#pragma clang diagnostic ignored "-Wobjc-protocol-property-synthesis"
#pragma clang diagnostic ignored "-Wobjc-protocol-method-implementation"
#define MetalBackend VerifyMockBackend
#include "DirectMetal.mm"
#undef MetalBackend
#pragma clang diagnostic pop

namespace {

id<MTLDevice> openVerifyDevice()
{
    id device = native_bridge_metal_open_direct((io_service_t)1, 1);
    require(device != nil, "native_bridge_metal_open_direct returned no device");
    return (id<MTLDevice>)device;
}

// A second, independent NAMDirectDevice object in the same process: the
// spec's "event created by another Direct device instance in the same process".
id<MTLDevice> secondVerifyDevice()
{
    Class cls = objc_getClass("NAMDirectDevice");
    require(cls != Nil, "NAMDirectDevice class is not registered");
    id device = [[cls alloc] initWithAcceleratorPort:(io_service_t)2];
    require(device != nil, "second NAMDirectDevice alloc failed");
    return (id<MTLDevice>)device;
}

struct FrameCompletion {
    dispatch_semaphore_t semaphore;
    NSError* error = nil;
    FrameCompletion() { semaphore = dispatch_semaphore_create(0); }
};

// Commits the buffer and waits for its completion handler, returning the
// command buffer error (nil on success).
NSError* commitAndWait(id<MTLCommandBuffer> buffer)
{
    __block FrameCompletion completion;
    [buffer addCompletedHandler:^(id<MTLCommandBuffer> finished) {
        completion.error = finished.error;
        dispatch_semaphore_signal(completion.semaphore);
    }];
    [buffer commit];
    require(dispatch_semaphore_wait(completion.semaphore,
                                    dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) == 0,
            "command buffer completion timed out");
    return completion.error;
}

// One WindowServer-style frame: wait the previous composite, render pass,
// signal the new composite value. attachment/drawable stay tiny and reused.
id<MTLCommandBuffer> encodeVerifyFrame(id<MTLCommandQueue> queue, id<MTLTexture> attachment,
                                      id<MTLSharedEvent> waitEvent, uint64_t waitValue,
                                      id<MTLSharedEvent> signalEvent, uint64_t signalValue)
{
    id<MTLCommandBuffer> buffer = [queue commandBuffer];
    require(buffer != nil, "commandBuffer returned nil");
    [buffer encodeWaitForEvent:waitEvent value:waitValue];
    MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = attachment;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
    id<MTLRenderCommandEncoder> encoder = [buffer renderCommandEncoderWithDescriptor:pass];
    require(encoder != nil, "renderCommandEncoderWithDescriptor returned nil");
    [encoder endEncoding];
    [buffer encodeSignalEvent:signalEvent value:signalValue];
    return buffer;
}

void report(const char* what)
{
    std::printf("PASS %s\n", what);
}

using Histogram = std::array<uint64_t, 13>;

Histogram readScheduleHistogram(unsigned cohort, const char* name)
{
    char row[1536];
    const int n = piano_direct_schedule_stats(cohort, row, sizeof(row));
    require(n > 0 && size_t(n) < sizeof(row), "schedule statistics line did not fit");
    const auto field = std::string(" ") + name + "=";
    const std::string_view text(row);
    const auto begin = text.find(field);
    require(begin != text.npos, "missing histogram %s", name);
    auto values = text.substr(begin + field.size());
    Histogram hist{};
    for (auto& entry : hist) {
        const auto end = values.find_first_of(", ");
        entry = std::stoull(std::string(values.substr(0, end)));
        values.remove_prefix(end == values.npos ? values.size() : end + 1);
    }
    uint64_t total = 0;
    for (unsigned i = 3; i < hist.size(); ++i)
        total += hist[i];
    require(hist[0] == total, "bucket count did not match %s count", name);
    return hist;
}

void requireScheduleSample(const Histogram& before, const Histogram& after, uint64_t minUs)
{
    const auto value = after[1] - before[1];
    const auto bucket = std::upper_bound(directScheduleLimits.begin(), directScheduleLimits.end(), value);
    require(after[0] == before[0] + 1 && value >= minUs && after[2] >= value &&
            after[3 + (bucket - directScheduleLimits.begin())] ==
                before[3 + (bucket - directScheduleLimits.begin())] + 1,
            "expected one schedule sample of at least %llu us, observed %llu us",
            static_cast<unsigned long long>(minUs), static_cast<unsigned long long>(value));
}

void testScheduleBuckets()
{
    DirectScheduleHistogram hist;
    hist.record(0);
    uint64_t total = 0;
    for (const auto edge : directScheduleLimits) {
        hist.record(edge - 1);
        hist.record(edge);
        total += edge * 2 - 1;
    }
    for (unsigned i = 0; i < directScheduleLimits.size(); ++i)
        require(hist.buckets[i] == 2, "incorrect schedule bucket %u", i);
    require(hist.buckets.back() == 1 && hist.max == 100000 && hist.sum == total,
            "schedule overflow bucket, max or sum is incorrect");
}

void testSurfaceScheduleTrace(id<MTLCommandQueue> queue, id<MTLTexture> attachment)
{
    constexpr unsigned surfaceWaiter = 3;
    const auto eventBefore = readScheduleHistogram(0, "retire_event_to_retire_us");
    const auto ageBefore = readScheduleHistogram(surfaceWaiter, "retire_executor_queue_age_us");
    const auto tailBefore = readScheduleHistogram(surfaceWaiter, "retire_group_tail_lag_us");
    const auto waitBefore = readScheduleHistogram(surfaceWaiter, "surface_schedule_wait_us");
    const auto readyBefore = readScheduleHistogram(surfaceWaiter, "surface_ready_to_scheduled_us");
    auto& state = *gDirectDeviceState;
    auto& renderer = render::unwrap(state.backend->render);
    auto& io = *state.backend->transport;
    const auto before = renderer.batch_stats();
    const auto drains = state.renderDrains.load();
    const auto submitWaits = gDirectSubmitWaitStats.waits.load();
    const auto joined = state.joinedRenderBuffers.load();
    const auto worker = state.worker;
    const auto beginWork = dispatch_semaphore_create(0);
    const auto unblockWorker = dispatch_semaphore_create(0);
    const auto workerBlocked = dispatch_semaphore_create(0);
    const auto scheduled = dispatch_semaphore_create(0);
    const auto completed = dispatch_semaphore_create(0);
    const auto deadline = dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC);
    io.set_hold_fences(true);
    render::VerifyMockBackend::manualRenderProgress.store(true, std::memory_order_relaxed);
    dispatch_async(worker, ^{ dispatch_semaphore_wait(beginWork, deadline); });

    // A modeled IOSurface writer reaches its own endpoint 8 ms before the
    // group's real final render can finish. Use the normal CB milestone,
    // follower joining and an IRQ-style wake of the oldest group's waiter.
    // The writer is scheduled at its submission (PianoA830 holds CPU lockers
    // until its last writer retired), not at the group's retirement.
    auto* writer = (NAMDirectCommandBuffer*)[queue commandBuffer];
    require([writer beginEncoder], "could not begin modeled surface writer");
    [writer trackRange:DirectRange{.length = 1, .surface = 1} write:true];
    [writer endRenderEncoder:^{
        const auto end = (gpu_timing::mock_counter_now() - gpu_timing::counter_frequency * 8 / 1000)
            & (gpu_timing::counter_period - 1);
        gpu_timing::record({.retired = {{end, end, 0}}});
    } link:nullptr];
    [writer __waitUntilScheduledAsync:^(id<MTLCommandBuffer>) { dispatch_semaphore_signal(scheduled); }];
    auto tail = [queue commandBuffer];
    MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = attachment;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    [[tail renderCommandEncoderWithDescriptor:pass] endEncoding];
    [tail addCompletedHandler:^(id<MTLCommandBuffer>) { dispatch_semaphore_signal(completed); }];
    [writer commit];
    [tail commit];
    dispatch_async(worker, ^{
        dispatch_semaphore_signal(workerBlocked);
        dispatch_semaphore_wait(unblockWorker, deadline);
    });
    dispatch_semaphore_signal(beginWork);
    require(dispatch_semaphore_wait(workerBlocked, deadline) == 0 && io.wait_for_held_fence(),
            "worker and fence waiter did not park independently");
    require(state.joinedRenderBuffers.load() == joined + 1, "group did not join its surface writer");
    require(dispatch_semaphore_wait(scheduled, deadline) == 0 && writer.status == MTLCommandBufferStatusScheduled &&
            io.in_flight_count() == 1, "surface writer was not scheduled at its submission");
    std::this_thread::sleep_for(std::chrono::milliseconds(12));
    io.release_next_fence();
    require(dispatch_semaphore_wait(completed, deadline) == 0, "fence wake did not publish retirement on time");
    dispatch_semaphore_signal(unblockWorker);
    require(writer.status == MTLCommandBufferStatusCompleted && tail.status == MTLCommandBufferStatusCompleted,
            "modeled group failed");
    io.set_hold_fences(false);
    render::VerifyMockBackend::manualRenderProgress.store(false, std::memory_order_relaxed);
    requireScheduleSample(eventBefore, readScheduleHistogram(0, "retire_event_to_retire_us"), 0);
    requireScheduleSample(ageBefore, readScheduleHistogram(surfaceWaiter, "retire_executor_queue_age_us"), 0);
    requireScheduleSample(tailBefore, readScheduleHistogram(surfaceWaiter, "retire_group_tail_lag_us"), 7500);
    const auto ready = readScheduleHistogram(surfaceWaiter, "surface_ready_to_scheduled_us");
    require(ready[0] == readyBefore[0], "a writer scheduled at submission sampled a retirement-to-schedule delay");
    // One schedule-wait sample; its length is the submission's, which a loaded host can stretch past the
    // 8 ms tail: that the writer did not wait for retirement is the check above (scheduled before the fence release).
    requireScheduleSample(waitBefore, readScheduleHistogram(surfaceWaiter, "surface_schedule_wait_us"), 0);
    require(state.renderDrains.load() == drains &&
            renderer.batch_stats().fence_wait_calls == before.fence_wait_calls + 1 &&
            gDirectSubmitWaitStats.waits.load() == submitWaits, "group did not use exactly one executor fence wait");
    report("a surface writer is scheduled at submission; an event and a later group tail are measured with the encode worker parked");
}

void testQuietRenderCompletion(id<MTLDevice> device, id<MTLCommandQueue> queue,
                               id<MTLTexture> attachment)
{
    auto* gate = [ForeignWrapperEvent new];
    auto signal = [device newSharedEvent];
    auto buffer = encodeVerifyFrame(queue, attachment, gate, 1, signal, 1);
    auto completion = std::make_shared<FrameCompletion>();
    [buffer addCompletedHandler:^(id<MTLCommandBuffer> finished) {
        completion->error = finished.error;
        dispatch_semaphore_signal(completion->semaphore);
    }];

    auto& state = *gDirectDeviceState;
    auto& renderer = piano::a830::render::unwrap(state.backend->render);
    const auto before = renderer.batch_stats();
    const uint64_t drains = state.renderDrains.load();
    [buffer commit];
    [buffer waitUntilScheduled];
    dispatch_sync(state.worker, ^{}); // The foreign listener is now registered.
    require(buffer.status == MTLCommandBufferStatusScheduled && signal.signaledValue == 0 &&
                renderer.pending_count() == 0,
            "quiet frame ran before the foreign event");

    // The producer is a CPU value publication. After it, the client only
    // observes the handler and issues no more GPU work or completion requests.
    [gate publishValue:1];
    require(dispatch_semaphore_wait(completion->semaphore,
                                    dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) == 0,
            "quiet frame did not call its completion handler");
    const auto after = renderer.batch_stats();
    const auto waits = after.fence_wait_calls - before.fence_wait_calls;
    const auto polls = after.fence_poll_calls - before.fence_poll_calls;
    const auto drained = state.renderDrains.load() - drains;
    std::printf("quiet frame: blocking_waits=%llu drains=%llu polls=%llu\n",
                (unsigned long long)waits, (unsigned long long)drained, (unsigned long long)polls);
    require(completion->error == nil, "quiet frame failed: %s",
            completion->error.localizedDescription.UTF8String);
    require(buffer.status == MTLCommandBufferStatusCompleted && signal.signaledValue == 1,
            "quiet frame did not publish its terminal signal at completion");
    require(waits == 1 && !drained && !polls, "quiet frame did not retire on the executor's wait");
    report("quiet render retired after a foreign event with only a completion handler");
}

// Commits with a completion handler and reports whether it finished inside the
// given window (used to check a wait does NOT pass too early). The handler may
// fire after this returns, so the state it touches must outlive the frame.
std::pair<bool, NSError*> finishedWithin(id<MTLCommandBuffer> buffer, uint64_t microseconds)
{
    auto completion = std::make_shared<FrameCompletion>();
    [buffer addCompletedHandler:^(id<MTLCommandBuffer> finished) {
        completion->error = finished.error;
        dispatch_semaphore_signal(completion->semaphore);
    }];
    [buffer commit];
    const bool finished = dispatch_semaphore_wait(completion->semaphore,
        dispatch_time(DISPATCH_TIME_NOW, microseconds * NSEC_PER_USEC)) == 0;
    return {finished, finished ? completion->error : nil};
}

// Captures the first-failure accounting lines emitted during the misuse
// section so the recorded detail can be inspected for the fired condition.
// No exit-time destructor: the run exits before any static teardown matters.
[[clang::no_destroy]] std::vector<std::string> gFailureSinkLines;

void captureFailureSink(const piano::direct::FailureLogEvent& event) noexcept
{
    if (!event.is_summary)
        gFailureSinkLines.emplace_back(event.message);
}

} // namespace

int main(int argc, char** argv)
{
    (void)argc;
    (void)argv;
    @autoreleasepool {
        try {
            const char* noReal = std::getenv("PIANO_TEST_NO_REAL_DEVICE");
            require(noReal && std::strcmp(noReal, "1") == 0, "run with PIANO_TEST_NO_REAL_DEVICE=1");
            id<MTLDevice> device = openVerifyDevice();
            id<MTLDevice> second = secondVerifyDevice();
            // The bridge keeps every device object for the life of the process,
            // so mirror that here: NAMDirectDevice derives from Apple's MTLDevice
            // and its init does not run the superclass initializer, which makes
            // teardown of a released instance leave the superclass dealloc with
            // uninitialised ivars. Device lifetime is outside this shared-event
            // fix, so the harness keeps the second instance alive like the
            // installed system does.
            (void)CFRetain((CFTypeRef)second);
            id<MTLCommandQueue> queue = [device newCommandQueue];
            require(queue != nil, "newCommandQueue returned nil");
            MTLTextureDescriptor* texture = [MTLTextureDescriptor
                texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:NO];
            id<MTLTexture> attachment = [device newTextureWithDescriptor:texture];
            require(attachment != nil, "newTextureWithDescriptor returned nil");
            testScheduleBuckets();
            testSurfaceScheduleTrace(queue, attachment);
            testQuietRenderCompletion(device, queue, attachment);

            // ================================================================
            // eventPort mach-right contract (from the brief's reference:
            // stable receive right, valid make-send per call, recreated after
            // urefs reach zero, released in dealloc).
            // ================================================================
            id<MTLSharedEvent> event = nil;
            mach_port_t port = MACH_PORT_NULL;
            mach_port_urefs_t sends = 0, receives = 0;
            bool missing = false;
            bool factoryMissing = false;
            event = [device newSharedEvent];
            require(event != nil, "newSharedEvent returned nil");
            port = probeEventPort(event, &missing);
            require(!missing, "NAMDirectSharedEvent does not respond to eventPort");
            require(port != MACH_PORT_NULL, "eventPort returned MACH_PORT_NULL");
            require(portRefs(port, MACH_PORT_RIGHT_SEND, &sends) && sends == 1 &&
                    portRefs(port, MACH_PORT_RIGHT_RECEIVE, &receives) && receives == 1,
                    "eventPort did not return one send right over one event-owned receive right");
            require(probeEventPort(event, &missing) == port, "eventPort allocated more than one receive right");
            require(mach_port_deallocate(mach_task_self(), port) == KERN_SUCCESS,
                    "could not release the repeated eventPort send right");
            require(portRefs(port, MACH_PORT_RIGHT_SEND, &sends) && sends == 0,
                    "send urefs did not reach zero after the caller deallocated");
            require(probeEventPort(event, &missing) == port, "eventPort did not recreate its send right at zero urefs");
            require(portRefs(port, MACH_PORT_RIGHT_SEND, &sends) && sends == 1,
                    "recreated send right does not have one uref");
            report("eventPort: stable receive right, valid make-send right, recreated after zero");

            id<MTLSharedEvent> mirror = probeSharedEventFromPort(device, port, &factoryMissing);
            require(!factoryMissing, "Direct device does not respond to newSharedEventWithMachPort:");
            require(mirror == event, "in-process mach-port lookup did not return the same event object");
            event.signaledValue = 41;
            require(mirror.signaledValue == 41, "signaledValue did not cross the mach-port round trip");
            mirror.signaledValue = 42;
            require(event.signaledValue == 42, "setSignaledValue did not cross back");
            report("newSharedEventWithMachPort: same object and timeline in both directions");

            for (int index = 0; index < 10000; ++index) {
                @autoreleasepool {
                    mach_port_t roundTrip = probeEventPort(event, &missing);
                    id<MTLSharedEvent> opened = probeSharedEventFromPort(device, roundTrip, &factoryMissing);
                    require(opened == event, "a round trip returned another event");
                    require(mach_port_deallocate(mach_task_self(), roundTrip) == KERN_SUCCESS,
                            "a round-trip send right could not be released");
                }
            }
            require(portRefs(port, MACH_PORT_RIGHT_SEND, &sends) && sends == 0,
                    "caller-deallocated round trips did not return send rights to zero");
            require(probeEventPort(event, &missing) == port &&
                    portRefs(port, MACH_PORT_RIGHT_SEND, &sends) && sends == 1,
                    "eventPort did not recreate its send right after urefs reached zero");
            report("10000 caller-deallocated round trips: zero send urefs, then one recreated");

            for (int index = 0; index < 5000; ++index)
                require(probeEventPort(event, &missing) == port,
                        "eventPort failed while the caller retained every send right");
            mach_port_urefs_t retained = 0;
            require(portRefs(port, MACH_PORT_RIGHT_SEND, &retained) && retained <= 1,
                    "5000 caller-retained eventPort calls accumulated more than one send right");
            require(probeSharedEventFromPort(device, port, &factoryMissing) == event,
                    "mach-port import changed events after caller-retained calls");
            report("5000 caller-retained eventPort calls: send urefs stable, port and event stable");

            // dealloc releases the event-owned receive right and the in-process
            // route back to the event.
            mach_port_t dyingPort = MACH_PORT_NULL;
            {
                id<MTLSharedEvent> dying = [device newSharedEvent];
                __weak id<MTLSharedEvent> weakDying = dying;
                dyingPort = probeEventPort(dying, &missing);
                require(dyingPort != MACH_PORT_NULL, "eventPort on the dealloc fixture returned null");
                require(mach_port_deallocate(mach_task_self(), dyingPort) == KERN_SUCCESS,
                        "could not release the dealloc fixture's send right");
                dying = nil;
                require(!weakDying, "event dealloc did not run");
            }
            mach_port_urefs_t deadReceive = 0;
            require(!portRefs(dyingPort, MACH_PORT_RIGHT_RECEIVE, &deadReceive),
                    "event dealloc leaked its receive right");
            require(probeSharedEventFromPort(device, dyingPort, &factoryMissing) == nil,
                    "event dealloc left a live port-table entry");
            report("event dealloc: weak reference and receive right released");

            mach_port_t foreign = MACH_PORT_NULL;
            require(mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &foreign) == KERN_SUCCESS,
                    "could not allocate a foreign-port fixture");
            require(probeSharedEventFromPort(device, foreign, &factoryMissing) == nil,
                    "a foreign port returned an event");
            require(probeSharedEventFromPort(device, MACH_PORT_NULL, &factoryMissing) == nil,
                    "MACH_PORT_NULL returned an event");
            require(mach_port_mod_refs(mach_task_self(), foreign, MACH_PORT_RIGHT_RECEIVE, -1) == KERN_SUCCESS,
                    "could not release the foreign-port fixture");
            report("foreign ports and MACH_PORT_NULL: nil lookup");

            // ================================================================
            // WindowServer replay: per frame encodeWaitForEvent(previous),
            // render pass, encodeSignalEvent(value), commit; values repeat,
            // decrease to zero and skip; a second-device event and a foreign
            // wrapper carry the late frames; eventPort runs every frame.
            // ================================================================
            id<MTLSharedEvent> secondEvent = [second newSharedEvent];
            require(secondEvent != nil, "second device newSharedEvent returned nil");
            ForeignWrapperEvent* wrapper = [ForeignWrapperEvent new];
            uint64_t mainValue = 42; // carries the value set during the port contract
            uint64_t secondValue = 0;
            uint64_t wrapperValue = 0;
            uint64_t failedBuffers = 0;
            // Explicit value plan: climb, repeat, decrease to zero, zero, skip
            // above the reached value, then second-device and foreign events.
            auto frameValue = [](int frame) -> uint64_t {
                if (frame < 500)
                    return 1000 + (uint64_t)frame;   // steady climb
                if (frame < 600)
                    return 1500;                     // the same value, consecutive frames
                if (frame < 750) {
                    const uint64_t step = (uint64_t)(frame - 600) * 20;
                    return (step < 1500) ? 1500 - step : 0; // decreasing through zero
                }
                if (frame < 850)
                    return 0;                        // zero, every frame
                if (frame < 1000)
                    return 1500 + 5 + (uint64_t)(frame - 850) * 25; // skipping ahead
                return 2000 + (uint64_t)(frame - 1000);             // alternating events
            };
            const int frames = 1200;
            for (int frame = 0; frame < frames; ++frame) {
                // Alternate a second-device event and a foreign wrapper late.
                id<MTLSharedEvent> signalEvent =
                    (frame >= 1000) ? ((frame % 2) ? secondEvent : (id<MTLSharedEvent>)wrapper) : event;
                const uint64_t signalValue = frameValue(frame);
                auto buffer = encodeVerifyFrame(queue, attachment, event, mainValue, signalEvent, signalValue);
                NSError* error = commitAndWait(buffer);
                if (error) {
                    ++failedBuffers;
                    std::fprintf(stderr, "FAIL frame %d: %s\n", frame,
                                 error.localizedDescription.UTF8String);
                }
                // The event the frame signalled must carry its monotonic value:
                // a lower, equal, repeated or zero signal never moves it down.
                if (signalEvent == event) {
                    if (signalValue > mainValue)
                        mainValue = signalValue;
                    require(event.signaledValue == mainValue,
                            "frame %d: signaledValue did not carry the expected monotonic value", frame);
                } else if (signalEvent == secondEvent) {
                    require(secondEvent.signaledValue == signalValue,
                            "frame %d: second-device event value not applied", frame);
                    secondValue = signalValue;
                } else {
                    require(wrapper.signaledValue == signalValue,
                            "frame %d: foreign wrapper value not applied through setSignaledValue:", frame);
                    wrapperValue = signalValue;
                }
                // eventPort on the same event every frame: stable right, no
                // accumulation while the caller retains.
                mach_port_t framePort = probeEventPort(event, &missing);
                require(framePort == port, "frame %d: eventPort changed its port", frame);
                mach_port_urefs_t frameSends = 0;
                require(portRefs(port, MACH_PORT_RIGHT_SEND, &frameSends) && frameSends <= 1,
                        "frame %d: retained eventPort calls accumulated send rights", frame);
            }
            require(failedBuffers == 0, "WindowServer replay: %llu failed command buffers over %d frames",
                    (unsigned long long)failedBuffers, frames);
            require(secondEvent.signaledValue == secondValue, "second-device event lost its final value");
            require(wrapper.signaledValue == wrapperValue, "foreign wrapper lost its final value");
            require(portRefs(port, MACH_PORT_RIGHT_SEND, &sends) && sends <= 1,
                    "replay left more than one send right on the event port");
            require(probeSharedEventFromPort(device, port, &factoryMissing) == event,
                    "round-trip lookup after the replay returned another event");
            report("WindowServer replay: 0 failed command buffers over 1200 frames (repeat/decrease/zero/skip, "
                   "second device, foreign wrapper, per-frame eventPort)");

            // ================================================================
            // Metal-legal forms must not fail the command buffer and must not
            // introduce a new refusal branch.
            // ================================================================
            struct LegalCase {
                const char* what;
                id<MTLSharedEvent> target;
                bool isWait;
                uint64_t value;
            };
            const uint64_t current = event.signaledValue;
            const LegalCase legalCases[] = {
                {"signal lower than current", event, false, current / 2},
                {"signal equal to current", event, false, current},
                {"signal zero", event, false, 0},
                {"wait already reached", event, true, current},
                {"wait zero", event, true, 0},
                {"signal second-device event", secondEvent, false, secondValue + 1},
                {"signal foreign wrapper", wrapper, false, wrapperValue + 1},
                {"wait foreign wrapper already reached", wrapper, true, wrapperValue},
            };
            for (const auto& testCase : legalCases) {
                id<MTLCommandBuffer> buffer = [queue commandBuffer];
                if (testCase.isWait)
                    [buffer encodeWaitForEvent:testCase.target value:testCase.value];
                else
                    [buffer encodeSignalEvent:testCase.target value:testCase.value];
                NSError* error = commitAndWait(buffer);
                require(error == nil, "%s failed the command buffer: %s", testCase.what,
                        error.localizedDescription.UTF8String);
            }
            require(event.signaledValue == current, "a lower or equal signal moved the monotonic value");
            // Re-signalling the same value twice in one buffer is legal.
            {
                id<MTLCommandBuffer> buffer = [queue commandBuffer];
                [buffer encodeSignalEvent:event value:current];
                [buffer encodeSignalEvent:event value:current];
                NSError* error = commitAndWait(buffer);
                require(error == nil, "re-signalling the same value failed the command buffer");
            }
            // A CPU wait released by setSignaledValue, seen across the GPU path:
            // the command-buffer wait must hold until the value arrives.
            {
                const uint64_t hold = current + 1000;
                id<MTLCommandBuffer> buffer = [queue commandBuffer];
                [buffer encodeWaitForEvent:event value:hold];
                auto [finished, error] = finishedWithin(buffer, 200 * 1000);
                require(!finished, "event wait passed before the value was reached");
                event.signaledValue = hold;
                require(event.signaledValue >= hold, "setSignaledValue did not raise the event");
                // The earlier handler is bound; poll status for completion.
                const auto deadline = dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC);
                while (buffer.status < MTLCommandBufferStatusCompleted &&
                       dispatch_time(DISPATCH_TIME_NOW, 0) < deadline)
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                require(buffer.status >= MTLCommandBufferStatusCompleted, "event wait did not complete");
                require(buffer.error == nil, "event wait completed with an error");
            }
            // A foreign wrapper wait held by its public value path.
            {
                const uint64_t hold = wrapperValue + 2000;
                id<MTLCommandBuffer> buffer = [queue commandBuffer];
                [buffer encodeWaitForEvent:wrapper value:hold];
                auto [finished, error] = finishedWithin(buffer, 200 * 1000);
                require(!finished, "foreign wrapper wait passed before its signaledValue was reached");
                wrapperValue = hold;
                // Reach the value through the public paths: setSignaledValue and
                // the registered notifyListener block.
                [wrapper publishValue:hold];
                const auto deadline = dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC);
                while (buffer.status < MTLCommandBufferStatusCompleted &&
                       dispatch_time(DISPATCH_TIME_NOW, 0) < deadline)
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                require(buffer.status >= MTLCommandBufferStatusCompleted, "foreign wrapper wait did not complete");
                require(buffer.error == nil, "foreign wrapper wait completed with an error");
            }
            report("Metal-legal signals/waits: no command-buffer failure, no new refusal");

            // ================================================================
            // Real misuse must still fail the command buffer, with a detail
            // naming WHICH condition fired (open encoder vs after commit must
            // be distinguishable, for both signal and wait).
            // ================================================================
            auto messageOf = [](NSError* error) {
                return std::string(error.localizedDescription.UTF8String);
            };
            std::string openEncoderSignal, committedSignal, openEncoderWait, committedWait;

            // The condition that fired is recorded in the failure detail (what
            // the pad-side counter confirms), not in the localized error. Each
            // case is recorded against a clean counter so its first-failure
            // line can be inspected in isolation.
            const uint64_t valueAtMisuse = event.signaledValue;
            auto beginCase = [] {
                piano::direct::reset_failure_accounting_for_tests();
                gFailureSinkLines.clear();
                piano::direct::set_failure_test_hooks(nullptr, captureFailureSink);
            };
            auto endCase = [](const char* expectedReason, const char* what) {
                piano::direct::set_failure_test_hooks(nullptr, nullptr);
                require(piano::direct::failure_count(
                            piano::direct::FailureReason::command_buffer_failed) == 1,
                        "%s recorded %llu command-buffer failures, expected 1", what,
                        (unsigned long long)piano::direct::failure_count(
                            piano::direct::FailureReason::command_buffer_failed));
                require(gFailureSinkLines.size() == 1,
                        "%s recorded %zu first-failure lines, expected 1", what,
                        gFailureSinkLines.size());
                require(gFailureSinkLines[0].find(expectedReason) != std::string::npos,
                        "%s failure detail did not name the fired condition (%s): %s", what,
                        expectedReason, gFailureSinkLines[0].c_str());
            };

            // Signal while a render encoder is still open.
            {
                beginCase();
                id<MTLCommandBuffer> buffer = [queue commandBuffer];
                MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
                pass.colorAttachments[0].texture = attachment;
                pass.colorAttachments[0].loadAction = MTLLoadActionClear;
                pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
                id<MTLRenderCommandEncoder> encoder = [buffer renderCommandEncoderWithDescriptor:pass];
                require(encoder != nil, "render encoder fixture returned nil");
                [buffer encodeSignalEvent:event value:mainValue + 1];
                [encoder endEncoding];
                NSError* error = commitAndWait(buffer);
                require(error != nil, "signalling with an open encoder did not fail the command buffer");
                require([error.domain isEqualToString:MTLCommandBufferErrorDomain],
                        "misuse error is not a command-buffer error");
                openEncoderSignal = messageOf(error);
                endCase("reason=encoder_active", "open-encoder signal");
            }
            // Signal after the buffer was committed.
            {
                beginCase();
                id<MTLCommandBuffer> buffer = [queue commandBuffer];
                NSError* error = commitAndWait(buffer);
                require(error == nil, "empty command buffer failed before the misuse test");
                [buffer encodeSignalEvent:event value:mainValue + 2];
                require(buffer.error != nil, "signalling after commit did not fail the command buffer");
                require([buffer.error.domain isEqualToString:MTLCommandBufferErrorDomain],
                        "after-commit signal error is not a command-buffer error");
                committedSignal = messageOf(buffer.error);
                endCase("reason=committed", "after-commit signal");
            }
            // Wait while a render encoder is still open.
            {
                beginCase();
                id<MTLCommandBuffer> buffer = [queue commandBuffer];
                MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
                pass.colorAttachments[0].texture = attachment;
                pass.colorAttachments[0].loadAction = MTLLoadActionClear;
                pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
                id<MTLRenderCommandEncoder> encoder = [buffer renderCommandEncoderWithDescriptor:pass];
                require(encoder != nil, "render encoder wait fixture returned nil");
                [buffer encodeWaitForEvent:event value:mainValue];
                [encoder endEncoding];
                NSError* error = commitAndWait(buffer);
                require(error != nil, "waiting with an open encoder did not fail the command buffer");
                require([error.domain isEqualToString:MTLCommandBufferErrorDomain],
                        "wait misuse error is not a command-buffer error");
                openEncoderWait = messageOf(error);
                endCase("reason=encoder_active", "open-encoder wait");
            }
            // Wait after the buffer was committed.
            {
                beginCase();
                id<MTLCommandBuffer> buffer = [queue commandBuffer];
                NSError* error = commitAndWait(buffer);
                require(error == nil, "empty command buffer failed before the after-commit wait test");
                [buffer encodeWaitForEvent:event value:mainValue];
                require(buffer.error != nil, "waiting after commit did not fail the command buffer");
                require([buffer.error.domain isEqualToString:MTLCommandBufferErrorDomain],
                        "after-commit wait error is not a command-buffer error");
                committedWait = messageOf(buffer.error);
                endCase("reason=committed", "after-commit wait");
            }

            // The localized errors stay the generic signal/wait refusals and must
            // differ between the two operations.
            require(openEncoderSignal != openEncoderWait,
                    "signal and wait open-encoder failures are indistinguishable");
            require(committedSignal != committedWait,
                    "signal and wait after-commit failures are indistinguishable");
            // The misuse must not have changed the event: nothing was signalled.
            require(event.signaledValue == valueAtMisuse, "misuse signalling moved the event value");
            report("real misuse still fails; accounting names which condition fired (signal and wait)");

            std::printf("RESULT PASS\n");
            return 0;
        } catch (const std::exception& error) {
            std::fprintf(stderr, "FAIL: %s\n", error.what());
            return 1;
        }
    }
}
