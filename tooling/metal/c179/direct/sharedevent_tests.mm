/* SPDX-License-Identifier: MIT */
// Host test for Direct shared events, pure Direct mode (real DirectMetal.mm +
// *.inc over a mock transport; PIANO_TEST_NO_REAL_DEVICE=1).
//
// Replays the WindowServer pattern that failed on pad1 (capture 2026-12-15 23:45):
// per frame encodeWaitForEvent(prev value), encodeSignalEvent(value) on the event
// obtained by round-tripping eventPort through newSharedEventWithMachPort:, with
// values that repeat, go back to 0 and skip; plus an event from a second Direct
// device object and a non-Direct MTLSharedEvent wrapper. 0 failed command buffers
// over >= 1,000 frames. Also checks the eventPort mach-right contract (stable
// receive right, one make-send right, dealloc releases) and that real misuse
// (open encoder, encoding after commit) still fails with a detail naming the
// condition that fired.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "DirectFailureAccounting.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mach/mach.h>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

using piano::direct::FailureLogEvent;
using piano::direct::FailureReason;
using piano::direct::failure_count;
using piano::direct::reset_failure_accounting_for_tests;
using piano::direct::set_failure_test_hooks;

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

void requireContains(std::string_view haystack, std::string_view needle, const char* context)
{
    if (haystack.find(needle) == std::string_view::npos)
        throw std::runtime_error(std::string(context) + ": expected \"" + std::string(needle) +
                                 "\" in \"" + std::string(haystack) + "\"");
}

struct CapturedFailure {
    bool is_fault = false;
    uint64_t count = 0;
    std::string message;
};

struct FailureCapture {
    std::mutex mutex;
    std::vector<CapturedFailure> events;

    void clear()
    {
        std::lock_guard lock(mutex);
        events.clear();
    }

    std::string firstMessage(std::string_view needle)
    {
        std::lock_guard lock(mutex);
        for (const auto& event : events)
            if (event.message.find(needle) != std::string::npos)
                return event.message;
        return {};
    }
};

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wexit-time-destructors"
FailureCapture gCapture;
#pragma clang diagnostic pop

uint64_t captureClock() noexcept { return 100'000'000'000ULL; }

void captureSink(const FailureLogEvent& event) noexcept
{
    try {
        std::lock_guard lock(gCapture.mutex);
        gCapture.events.push_back({event.is_fault, event.count, event.message ?: ""});
    } catch (...) {}
}

} // namespace

// ============================================================================
// Real DirectMetal.mm + *.inc over the mock transport (same harness as the
// pure mode of failure_accounting_tests.mm).
// ============================================================================

#include "NativeAdrenoDirectShared.h"
#include "mock.hpp"
#include "render/DirectMetalBackend.hpp"
#include "render/DirectRenderC.h"
#include "tests/shared_event_transport.hpp"
#include "transport.hpp"

namespace piano::a830::render {

struct PureMockBackend {
    std::shared_ptr<test::GraphicsMock> transport;
    std::unique_ptr<piano::a830::Engine> compute;
    piano_render_engine *render = nullptr;
    piano::a830::detail::MockLedger ledger{};

    static std::atomic<bool> fail_open;

    explicit PureMockBackend(mach_port_t)
    {
        if (fail_open.load(std::memory_order_acquire))
            throw std::runtime_error("simulated accelerator open failure");
        constexpr uint64_t vaSize = UINT64_C(4) << 30;
        // GraphicsMock extends the stock compute mock at the test boundary: the
        // render engine's blit/render submissions arrive as tagged manifest
        // submits (its Query advertises the manifest flag), which the stock
        // compute-only transport refuses. BO, IOVA and CPU-map calls still run
        // through the stock implementation.
        transport = std::make_shared<test::GraphicsMock>(true, piano::a830::detail::MockOptions{
            .raytracing = false,
            .window_bytes = vaSize,
            .ledger = &ledger,
        });
        NativeAdrenoAbiDeviceInfo info{};
        piano::a830::IovaWindow upper{};
        if (transport->query(NativeAdrenoMethodGetDeviceInfo, info) != kIOReturnSuccess ||
            !native_adreno_direct_partition(info.va_start, info.va_size, 4096, &upper.base, &upper.bytes))
            throw std::runtime_error("mock direct partition failed");
        setenv("PIANO_DIRECT_SHADER_CACHE", "0", 1);
        compute = std::make_unique<piano::a830::Engine>(transport, upper);

        struct Holder {
            std::shared_ptr<test::GraphicsMock> io;
            std::atomic<unsigned> refs{1};
        };
        auto *holder = new Holder{transport};
        piano_render_transport callbacks{
            .context = holder,
            .call = +[](void *ctx, uint32_t method, const void *in, size_t in_bytes,
                        void *out, size_t *out_bytes) -> int32_t {
                return test::callWithRenderProgress(*static_cast<Holder *>(ctx)->io,
                                                    method, in, in_bytes, out, out_bytes);
            },
            .map_cpu = +[](void *ctx, uint32_t token, uint8_t coherent, uintptr_t *address,
                           size_t *bytes) -> int32_t {
                return static_cast<Holder *>(ctx)->io->map_cpu(token, coherent != 0, *address, *bytes);
            },
            .unmap_cpu = +[](void *ctx, uint32_t token, uintptr_t address) -> int32_t {
                return static_cast<Holder *>(ctx)->io->unmap_cpu(token, address);
            },
            .retain = +[](void *ctx) { ++static_cast<Holder *>(ctx)->refs; },
            .release = +[](void *ctx) {
                auto *h = static_cast<Holder *>(ctx);
                if (--h->refs == 0)
                    delete h;
            },
        };
        const int st = piano_render_engine_create_with_transport(
            &callbacks, info.va_start, upper.base - info.va_start, &render);
        callbacks.release(holder);
        if (st != PIANO_RENDER_OK || !render)
            throw std::runtime_error(piano_render_last_error());
    }

    ~PureMockBackend()
    {
        if (render)
            piano_render_engine_destroy(render);
    }

    PureMockBackend(const PureMockBackend &) = delete;
    PureMockBackend &operator=(const PureMockBackend &) = delete;
};

std::atomic<bool> PureMockBackend::fail_open{false};

} // namespace piano::a830::render
using piano::a830::render::PureMockBackend;

// Route DirectMetal.mm's render::MetalBackend directly to PureMockBackend so
// the full production DirectMetal.mm + *.inc stack runs without a real GPU.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wprotocol"
#pragma clang diagnostic ignored "-Wincomplete-implementation"
#pragma clang diagnostic ignored "-Wobjc-protocol-property-synthesis"
#pragma clang diagnostic ignored "-Wobjc-protocol-method-implementation"
#define MetalBackend PureMockBackend
#include "DirectMetal.mm"
#undef MetalBackend
#pragma clang diagnostic pop

// ============================================================================
// Shared-event helpers and the eventPort mach-right contract.
// ============================================================================

static bool portRefs(mach_port_t port, mach_port_right_t right, mach_port_urefs_t* count)
{
    return mach_port_get_refs(mach_task_self(), port, right, count) == KERN_SUCCESS;
}

// The eventPort selector is not declared by the MTLSharedEvent protocol.
@interface NSObject (NAMHostSharedEventPort)
- (mach_port_t)eventPort;
@end
static mach_port_t directEventPort(id event)
{
    SEL selector = sel_registerName("eventPort");
    NSMethodSignature* signature = [event methodSignatureForSelector:selector];
    if (!signature)
        return MACH_PORT_NULL;
    NSInvocation* invocation = [NSInvocation invocationWithMethodSignature:signature];
    invocation.target = event;
    invocation.selector = selector;
    [invocation invoke];
    mach_port_t port = MACH_PORT_NULL;
    [invocation getReturnValue:&port];
    return port;
}
static mach_port_t directEventPortOfShared(id<MTLSharedEvent> event)
{
    return directEventPort(event);
}

// The same-process round trip WindowServer performs: eventPort on the event,
// newSharedEventWithMachPort: on the device. A factory missing from the MTLDevice
// protocol answers through forwarding, so probe without dispatching the selector.
static id sharedEventFromPort(id device, mach_port_t port)
{
    SEL selector = sel_registerName("newSharedEventWithMachPort:");
    NSMethodSignature* signature = [device methodSignatureForSelector:selector];
    if (!signature)
        return nil;
    NSInvocation* invocation = [NSInvocation invocationWithMethodSignature:signature];
    invocation.target = device;
    invocation.selector = selector;
    mach_port_t argument = port;
    [invocation setArgument:&argument atIndex:2];
    [invocation invoke];
    __unsafe_unretained id result = nil;
    [invocation getReturnValue:&result];
    return result;
}

static void testEventPortContract(id<MTLDevice> device)
{
    // Stable receive right owned by the event; a valid make-send right per call.
    id<MTLSharedEvent> event = [device newSharedEvent];
    require([event respondsToSelector:@selector(eventPort)], "eventPort selector is missing");
    mach_port_t port = directEventPort(event);
    require(port != MACH_PORT_NULL, "eventPort returned MACH_PORT_NULL");
    mach_port_urefs_t sends = 0, receives = 0;
    require(portRefs(port, MACH_PORT_RIGHT_SEND, &sends) && sends == 1,
            "eventPort did not return one send right over one event-owned receive right");
    require(portRefs(port, MACH_PORT_RIGHT_RECEIVE, &receives) && receives == 1,
            "eventPort receive right is not one");
    require(directEventPort(event) == port, "eventPort allocated more than one receive right");
    require(mach_port_deallocate(mach_task_self(), port) == KERN_SUCCESS,
            "could not release the repeated eventPort send right");

    // An in-process lookup of our own port returns the same event object.
    id<MTLSharedEvent> other = sharedEventFromPort(device, port);
    require(other != nil && other == event, "mach-port import did not return the same event");
    event.signaledValue = 41;
    require(other.signaledValue == 41, "signaledValue did not cross the mach-port round trip");
    other.signaledValue = 42;
    require(event.signaledValue == 42, "setSignaledValue did not cross back");

    // Round trips whose send right the caller deallocates return send urefs to
    // zero, then eventPort recreates one. No accumulation when retained.
    for (int index = 0; index < 10000; ++index) {
        @autoreleasepool {
            mach_port_t roundTrip = directEventPort(event);
            require(roundTrip == port, "a round trip changed the port");
            require(sharedEventFromPort(device, roundTrip) == event, "a round trip returned another event");
            require(mach_port_deallocate(mach_task_self(), roundTrip) == KERN_SUCCESS,
                    "a round-trip send right could not be released");
        }
    }
    mach_port_urefs_t afterSends = 0, afterReceives = 0;
    require(portRefs(port, MACH_PORT_RIGHT_SEND, &afterSends) && afterSends == 0,
            "caller-deallocated round trips did not return send rights to zero");
    require(portRefs(port, MACH_PORT_RIGHT_RECEIVE, &afterReceives) && afterReceives == 1,
            "caller-deallocated round trips changed the receive right");
    require(directEventPort(event) == port, "eventPort did not recreate its send right after urefs reached zero");

    // Calls whose send right the caller retains must not accumulate rights.
    for (int index = 0; index < 70000; ++index) {
        if (directEventPort(event) != port)
            throw std::runtime_error("eventPort changed during caller-retained calls");
    }
    mach_port_urefs_t retainedSends = 0;
    require(portRefs(port, MACH_PORT_RIGHT_SEND, &retainedSends) && retainedSends <= 1,
            "70000 caller-retained eventPort calls accumulated more than one send right");
    require(sharedEventFromPort(device, port) == event, "mach-port import changed events after caller-retained calls");
    require(directEventPort(event) == port, "eventPort was invalid after caller-retained calls");

    // Dealloc removes the table entry and releases the receive right; a foreign
    // port returns nil without a crash.
    mach_port_t dyingPort = MACH_PORT_NULL;
    {
        id<MTLSharedEvent> dying = [device newSharedEvent];
        __weak id weakDying = dying;
        dyingPort = directEventPort(dying);
        require(dyingPort != MACH_PORT_NULL, "dealloc fixture eventPort failed");
        require(mach_port_deallocate(mach_task_self(), dyingPort) == KERN_SUCCESS,
                "could not release the dealloc fixture's send right");
        dying = nil;
        require(!weakDying, "event dealloc did not run");
    }
    mach_port_urefs_t deadReceive = 0;
    require(!portRefs(dyingPort, MACH_PORT_RIGHT_RECEIVE, &deadReceive),
            "event dealloc leaked its receive right");
    require(sharedEventFromPort(device, dyingPort) == nil, "event dealloc left a live port-table entry");

    mach_port_t foreign = MACH_PORT_NULL;
    require(mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &foreign) == KERN_SUCCESS,
            "could not allocate a foreign-port fixture");
    for (int index = 0; index < 3; ++index)
        require(sharedEventFromPort(device, foreign) == nil, "a foreign port returned an event");
    require(sharedEventFromPort(device, MACH_PORT_NULL) == nil, "MACH_PORT_NULL returned an event");
    require(mach_port_mod_refs(mach_task_self(), foreign, MACH_PORT_RIGHT_RECEIVE, -1) == KERN_SUCCESS,
            "could not release the foreign-port fixture");

    // The original send right releases cleanly.
    require(mach_port_deallocate(mach_task_self(), port) == KERN_SUCCESS,
            "could not release the original send right");
    puts("PASS eventPort contract: stable receive right, make-send rights, dealloc releases");
}

static void testEventPortDeallocation(id<MTLDevice> device)
{
    for (bool releaseSend : {false, true}) {
        id<MTLSharedEvent> event = [device newSharedEvent];
        __weak id weakEvent = event;
        const auto port = directEventPort(event);
        require(MACH_PORT_VALID(port), "deallocation fixture did not export a port");
        if (releaseSend)
            require(mach_port_deallocate(mach_task_self(), port) == KERN_SUCCESS,
                    "could not release the deallocation fixture's send uref");
        event = nil;
        require(!weakEvent, "exported event did not deallocate");
        mach_port_type_t type = 0;
        require(mach_port_type(mach_task_self(), port, &type) == KERN_INVALID_NAME,
                "destroying an exported event leaked a Mach name");
    }
    puts("PASS exported event deallocation: cached and already-released send urefs leave no Mach name");
}

// ============================================================================
// The WindowServer replay: per frame a new command buffer waits for the
// previous value, renders through a blit (the composite work) and signals the
// event, over >= 1,000 frames with values that repeat, go back to 0 and skip.
// The event is the one WindowServer holds: created, round-tripped through its
// mach port, and signaled through that imported reference.
// ============================================================================

// A non-Direct MTLSharedEvent wrapper. Metal allows signaling it on any Direct
// command buffer; the value lands on completion through the public
// setSignaledValue:, not through the Direct event timeline.
@interface NAMHostForeignSharedEvent : NSObject <MTLSharedEvent> {
@public
    struct ForeignNotification {
        uint64_t target;
        dispatch_queue_t queue;
        MTLSharedEventNotificationBlock block;
    };
    std::mutex mutex;
    std::condition_variable changed;
    uint64_t value;
    std::vector<ForeignNotification> notifications;
}
@property(nonatomic, weak) id<MTLDevice> device;
@end

@implementation NAMHostForeignSharedEvent
- (uint64_t)signaledValue
{
    std::lock_guard lock(mutex);
    return value;
}
- (void)setSignaledValue:(uint64_t)next
{
    {
        std::lock_guard lock(mutex);
        if (next <= value)
            return;
        value = next;
        for (auto it = notifications.begin(); it != notifications.end();) {
            if (it->target > next) {
                ++it;
                continue;
            }
            auto block = it->block;
            dispatch_async(it->queue, ^{ block(self, next); });
            it = notifications.erase(it);
        }
    }
    changed.notify_all();
}
- (void)notifyListener:(MTLSharedEventListener*)listener atValue:(uint64_t)target block:(MTLSharedEventNotificationBlock)block
{
    if (!block)
        return;
    std::lock_guard lock(mutex);
    auto queue = listener.dispatchQueue ?: dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
    if (target <= value) {
        const uint64_t reached = value;
        dispatch_async(queue, ^{ block(self, reached); });
    } else {
        notifications.push_back({target, queue, [block copy]});
    }
}
- (MTLSharedEventHandle*)newSharedEventHandle { return nil; }
- (BOOL)waitUntilSignaledValue:(uint64_t)target timeoutMS:(uint64_t)milliseconds
{
    std::unique_lock lock(mutex);
    return changed.wait_for(lock, std::chrono::milliseconds(milliseconds), [&] { return value >= target; });
}
@end

static uint64_t failuresOf(FailureReason reason)
{
    return failure_count(reason);
}

static void testWindowServerReplay(id<MTLDevice> device)
{
    // The pad1 pattern: one event per WindowServer, kept as the imported
    // reference, signaled and waited through that reference.
    id<MTLSharedEvent> owned = [device newSharedEvent];
    require(owned != nil, "newSharedEvent returned nil");
    mach_port_t port = directEventPort(owned);
    require(port != MACH_PORT_NULL, "eventPort returned MACH_PORT_NULL");
    id<MTLSharedEvent> event = sharedEventFromPort(device, port);
    require(event != nil && event == owned, "mach-port import did not return the same event");

    id<MTLCommandQueue> queue = [device newCommandQueue];
    require(queue != nil, "newCommandQueue returned nil");

    id<MTLSharedEvent> second = [device newSharedEvent];
    require(second != nil, "second device event returned nil");
    NAMHostForeignSharedEvent* foreign = [NAMHostForeignSharedEvent new];
    require(foreign != nil, "foreign event wrapper returned nil");
    uint64_t previous = 0;
    // WindowServer signals each frame's value, then waits on the previous one.
    // Values repeat, drop back to 0 and skip ahead; every value is legal.
    for (uint64_t frame = 1; frame <= 1100; ++frame) {
        id<MTLCommandBuffer> buffer = [queue commandBuffer];
        require(buffer != nil, "commandBuffer returned nil");
        [buffer encodeWaitForEvent:event value:previous];
        auto* blit = [buffer blitCommandEncoder];
        require(blit != nil, "blitCommandEncoder returned nil");
        [blit fillBuffer:[device newBufferWithLength:64 options:MTLResourceStorageModeShared]
                   range:NSMakeRange(0, 64) value:(uint8_t)(frame & 0xff)];
        [blit endEncoding];
        [buffer encodeSignalEvent:event value:frame];
        if (frame % 3 == 0)
            [buffer encodeSignalEvent:second value:frame];
        if (frame % 5 == 0)
            [buffer encodeSignalEvent:foreign value:frame * 2];
        // Wait on the second event for a value it has already reached: it is
        // signaled with value == frame on every third frame, so the largest
        // multiple of three below this frame is its current timeline value.
        // Waiting on a future value would deadlock the serial worker.
        if (frame % 7 == 0)
            [buffer encodeWaitForEvent:second value:((frame - 1) / 3) * 3];
        [buffer commit];
        [buffer waitUntilCompleted];
        require(buffer.status == MTLCommandBufferStatusCompleted, "frame %llu command buffer did not complete",
                frame);
        require(!buffer.error, "frame %llu command buffer failed", frame);
        previous = frame;
    }
    // Drain any signal still queued behind the worker.
    dispatch_sync(gDirectDeviceState->worker, ^{});
    require(event.signaledValue >= 1100, "replay did not signal the event timeline");
    require(second.signaledValue >= 366, "second-device event timeline did not advance");
    require(foreign.signaledValue >= 2200, "foreign event setSignaledValue did not land on completion");
    require(failuresOf(FailureReason::command_buffer_failed) == 0, "replay failed a command buffer");
    require(failuresOf(FailureReason::selector_fallthrough) == 0, "replay logged a missing selector");
    puts("PASS WindowServer replay: 1100 frames, repeated/zero/skip values, zero failures");
}

// Foreign MTLSharedEvent events and nil must not fail the command buffer.
static void testForeignEventEncoding(id<MTLDevice> device)
{
    id<MTLCommandQueue> queue = [device newCommandQueue];
    NAMHostForeignSharedEvent* wrapper = [NAMHostForeignSharedEvent new];
    for (uint64_t round = 0; round < 100; ++round) {
        id<MTLCommandBuffer> buffer = [queue commandBuffer];
        [buffer encodeSignalEvent:wrapper value:round + 1];
        [buffer encodeWaitForEvent:wrapper value:0];
        [buffer encodeSignalEvent:nil value:round + 1];
        [buffer encodeWaitForEvent:nil value:0];
        [buffer commit];
        [buffer waitUntilCompleted];
        require(buffer.status == MTLCommandBufferStatusCompleted, "foreign-event buffer %llu failed", round);
        require(!buffer.error, "foreign-event buffer %llu errored", round);
    }
    dispatch_sync(gDirectDeviceState->worker, ^{});
    require(wrapper.signaledValue >= 100, "foreign signal did not land on completion");
    require(failuresOf(FailureReason::command_buffer_failed) == 0, "foreign-event encoding failed a command buffer");
    puts("PASS foreign MTLSharedEvent: signal and wait encode without failing the buffer");
}

static id<MTLCommandBuffer> encodeEventCopy(id<MTLCommandQueue> queue, id<MTLEvent> event, uint64_t value,
                                          id<MTLBuffer> source, id<MTLBuffer> destination)
{
    auto buffer = [queue commandBuffer];
    [buffer encodeWaitForEvent:event value:value];
    auto blit = [buffer blitCommandEncoder];
    [blit copyFromBuffer:source sourceOffset:0 toBuffer:destination destinationOffset:0 size:64];
    [blit endEncoding];
    return buffer;
}

static void testCrossQueueEventOrder(id<MTLDevice> device, id<MTLEvent> event)
{
    id<MTLCommandQueue> consumer = [device newCommandQueue];
    id<MTLCommandQueue> producer = [device newCommandQueue];
    auto source = [device newBufferWithLength:64 options:MTLResourceStorageModeShared];
    auto destination = [device newBufferWithLength:64 options:MTLResourceStorageModeShared];
    require(source && destination, "allocate foreign event blit buffers");
    std::memset(source.contents, 0, 64);
    std::memset(destination.contents, 0, 64);
    auto read = encodeEventCopy(consumer, event, 1, source, destination);
    [read commit];
    [read waitUntilScheduled];

    auto write = [producer commandBuffer];
    auto blit = [write blitCommandEncoder];
    [blit fillBuffer:source range:NSMakeRange(0, 64) value:0x5a];
    [blit endEncoding];
    [write encodeSignalEvent:event value:1];
    [write commit];
    [write waitUntilCompleted];
    [read waitUntilCompleted];
    require(write.status == MTLCommandBufferStatusCompleted, "foreign event producer failed: %s",
            write.error.localizedDescription.UTF8String ?: "no error");
    require(read.status == MTLCommandBufferStatusCompleted, "foreign event consumer failed: %s",
            read.error.localizedDescription.UTF8String ?: "no error");
    for (size_t i = 0; i < 64; ++i)
        require(static_cast<const uint8_t*>(destination.contents)[i] == 0x5a,
                "foreign event consumer copied before its producer signaled");
}

static void testForeignSharedEventWait(id<MTLDevice> device)
{
    auto* event = [NAMHostForeignSharedEvent new];
    testCrossQueueEventOrder(device, event);

    auto queue = [device newCommandQueue];
    auto source = [device newBufferWithLength:64 options:MTLResourceStorageModeShared];
    auto destination = [device newBufferWithLength:64 options:MTLResourceStorageModeShared];
    require(source && destination, "allocate timed-out foreign event blit buffers");
    std::memset(source.contents, 0x5a, 64);
    std::memset(destination.contents, 0, 64);
    auto timedOut = encodeEventCopy(queue, event, 2, source, destination);
    [timedOut commit];
    [timedOut waitUntilCompleted];
    require(timedOut.status == MTLCommandBufferStatusError &&
            [timedOut.error.localizedDescription isEqualToString:@"Direct event wait timed out"],
            "unsignaled foreign event did not report a timeout");
    event.signaledValue = 2;
    dispatch_sync(gDirectDeviceState->worker, ^{});
    for (size_t i = 0; i < 64; ++i)
        require(static_cast<const uint8_t*>(destination.contents)[i] == 0,
                "expired foreign event wait executed its dependent blit");
    puts("PASS foreign shared event: later queue produces before the copy, timeout skips the copy");
}

// A foreign ordinary event has only a device and a label. In the mock, only
// commands on that device can access the underlying timeline.
@interface NAMHostOrdinaryEvent : NSObject <MTLEvent>
@property(nonatomic,strong) id<MTLDevice> device;
@property(atomic,copy) NSString* label;
@property(nonatomic,strong) id<MTLEvent> timeline;
@end
@implementation NAMHostOrdinaryEvent
@end

@interface NAMHostEventBuffer : NAMDirectCommandBuffer
@end
@implementation NAMHostEventBuffer
- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value
{
    [super encodeSignalEvent:((NAMHostOrdinaryEvent*)event).timeline value:value];
}
- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value
{
    [super encodeWaitForEvent:((NAMHostOrdinaryEvent*)event).timeline value:value];
}
@end

@interface NAMHostEventQueue : NAMDirectQueue
@end
@implementation NAMHostEventQueue
- (id<MTLCommandBuffer>)commandBuffer
{
    auto* buffer = [NAMHostEventBuffer new];
    buffer.device = self.device;
    buffer.queue = self;
    return buffer;
}
@end

@interface NAMHostEventDevice : NSObject
- (id<MTLCommandQueue>)newCommandQueue;
@end
@implementation NAMHostEventDevice
- (id<MTLCommandQueue>)newCommandQueue
{
    auto* queue = [NAMHostEventQueue new];
    queue.device = (id<MTLDevice>)self;
    return queue;
}
@end

static void testOrdinaryForeignEvent(id<MTLDevice> device)
{
    id<MTLEvent> event = [MTLCreateSystemDefaultDevice() newEvent];
    if (!event) {
        auto* mock = [NAMHostOrdinaryEvent new];
        mock.device = (id<MTLDevice>)[NAMHostEventDevice new];
        mock.timeline = [device newEvent];
        event = mock;
        puts("Native GPU unavailable, exercised a host fixture for the foreign event device");
    }
    require(![event respondsToSelector:@selector(setSignaledValue:)] &&
            ![event respondsToSelector:@selector(waitUntilSignaledValue:timeoutMS:)],
            "ordinary event fixture exposes shared-event selectors");
    testCrossQueueEventOrder(device, event);
    puts("PASS foreign MTLEvent: signal and wait complete on the owning device in order");
}

static void testRenderTransportProgress(id<MTLDevice> device)
{
    auto& io = *gDirectDeviceState->backend->transport;
    const auto before = io.stats();
    auto queue = [device newCommandQueue];
    auto buffer = [queue commandBuffer];
    auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = [device newTextureWithDescriptor:
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                          width:16 height:16 mipmapped:NO]];
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    [[buffer renderCommandEncoderWithDescriptor:pass] endEncoding];
    auto done = dispatch_semaphore_create(0);
    [buffer addCompletedHandler:^(id<MTLCommandBuffer>) {
        dispatch_semaphore_signal(done);
    }];
    [buffer commit];
    require(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0,
            "mock transient render submission did not complete by polling");
    const auto after = io.stats();
    require(buffer.status == MTLCommandBufferStatusCompleted && after.submitted == before.submitted + 1 &&
            after.retired == before.retired + 1, "mock transient render fence did not retire");
    puts("PASS render transport progress: transient submit completes through the registered handler");
}

static void testRenderOnlyCommandJoin(id<MTLDevice> device)
{
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLTexture> texture = [device newTextureWithDescriptor:
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                          width:16 height:16 mipmapped:NO]];
    auto encode = ^id<MTLCommandBuffer> {
        id<MTLCommandBuffer> buffer = [queue commandBuffer];
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        [[buffer renderCommandEncoderWithDescriptor:pass] endEncoding];
        return buffer;
    };
    auto orderMutex = std::make_shared<std::mutex>();
    auto completionOrder = std::make_shared<std::vector<int>>();
    auto record = ^(int index) {
        return ^(id<MTLCommandBuffer>) {
            std::lock_guard lock(*orderMutex);
            completionOrder->push_back(index);
        };
    };

    // Queue both buffers before the worker can start. QuartzCore's radial-gradient
    // may_flush produces exactly this shape: independent, adjacent render-only CBs.
    dispatch_sync(gDirectDeviceState->worker, ^{});
    const uint64_t drains = gDirectDeviceState->renderDrains.load();
    const uint64_t joined = gDirectDeviceState->joinedRenderBuffers.load();
    dispatch_suspend(gDirectDeviceState->worker);
    id<MTLCommandBuffer> first = encode();
    id<MTLCommandBuffer> second = encode();
    [first addCompletedHandler:record(1)];
    [second addCompletedHandler:record(2)];
    [first commit];
    [second commit];
    dispatch_resume(gDirectDeviceState->worker);
    [first waitUntilCompleted];
    [second waitUntilCompleted];
    require(first.status == MTLCommandBufferStatusCompleted &&
            second.status == MTLCommandBufferStatusCompleted,
            "render-only join did not complete both buffers");
    // 474d49712 retires render work on demand (no end-of-batch drain; pad1 live 85u1: drains_* 0, pictures correct).
    require(gDirectDeviceState->renderDrains.load() == drains,
            "two adjacent render-only buffers drained (got %llu, wanted %llu)",
            (unsigned long long)(gDirectDeviceState->renderDrains.load() - drains), 0ULL);
    require(gDirectDeviceState->joinedRenderBuffers.load() == joined + 1,
            "the second render-only buffer was not joined");
    require(*completionOrder == std::vector<int>({1, 2}),
            "render-only join changed FIFO completion order");

    // An event boundary is never folded into the preceding render batch, even
    // when the event is already signaled and cannot park the worker.
    id<MTLSharedEvent> event = [device newSharedEvent];
    event.signaledValue = 1;
    dispatch_sync(gDirectDeviceState->worker, ^{});
    const uint64_t eventDrains = gDirectDeviceState->renderDrains.load();
    const uint64_t eventJoined = gDirectDeviceState->joinedRenderBuffers.load();
    dispatch_suspend(gDirectDeviceState->worker);
    id<MTLCommandBuffer> plain = encode();
    id<MTLCommandBuffer> waiting = encode();
    [waiting encodeWaitForEvent:event value:1];
    [plain commit];
    [waiting commit];
    dispatch_resume(gDirectDeviceState->worker);
    [plain waitUntilCompleted];
    [waiting waitUntilCompleted];
    require(plain.status == MTLCommandBufferStatusCompleted &&
            waiting.status == MTLCommandBufferStatusCompleted,
            "event-separated render buffers did not complete");
    // 474d49712: no drain at the boundary either; the separation is the unchanged join count below.
    require(gDirectDeviceState->renderDrains.load() == eventDrains,
            "an event boundary drained render work");
    require(gDirectDeviceState->joinedRenderBuffers.load() == eventJoined,
            "an event-waiting buffer was joined");

    // Presentation is a host boundary too. A render-only follower may not be pulled ahead of the
    // leader's present block merely because the leader itself is not eligible to be followed.
    dispatch_sync(gDirectDeviceState->worker, ^{});
    const uint64_t presentDrains = gDirectDeviceState->renderDrains.load();
    const uint64_t presentJoined = gDirectDeviceState->joinedRenderBuffers.load();
    dispatch_suspend(gDirectDeviceState->worker);
    id<MTLCommandBuffer> presenting = encode();
    id<MTLCommandBuffer> afterPresent = encode();
    [(NAMDirectCommandBuffer*)presenting addPresent:^{}];
    [presenting commit];
    [afterPresent commit];
    dispatch_resume(gDirectDeviceState->worker);
    [presenting waitUntilCompleted];
    [afterPresent waitUntilCompleted];
    require(presenting.status == MTLCommandBufferStatusCompleted &&
            afterPresent.status == MTLCommandBufferStatusCompleted,
            "present-separated render buffers did not complete");
    require(gDirectDeviceState->renderDrains.load() == presentDrains,
            "a present boundary drained render work");
    require(gDirectDeviceState->joinedRenderBuffers.load() == presentJoined,
            "a render follower was joined across a present boundary");
    puts("PASS render-only commands: adjacent CBs join without a drain; event and present boundaries stay unjoined");
}

// ============================================================================
// Real misuse still fails, with a detail naming the condition that fired.
// ============================================================================

static void testMisuseStillFails(id<MTLDevice> device)
{
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLSharedEvent> event = [device newSharedEvent];
    id<MTLTexture> texture = [device newTextureWithDescriptor:
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                          width:16 height:16 mipmapped:NO]];
    auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;

    // Each case records one failure with its own (op, class) accounting key, but
    // the accounting forwards to the sink only at key_count 1, 10, ... — so reset
    // the counters and the capture before every case, and judge the recorded
    // detail (the fail text itself is never in the message when a detail is set).
    {
        reset_failure_accounting_for_tests();
        gCapture.clear();
        id<MTLCommandBuffer> buffer = [queue commandBuffer];
        [buffer renderCommandEncoderWithDescriptor:pass];
        [buffer encodeSignalEvent:event value:1];
        [buffer commit];
        [buffer waitUntilCompleted];
        require(buffer.status == MTLCommandBufferStatusError, "signal with an open encoder did not fail");
        require(failuresOf(FailureReason::command_buffer_failed) == 1,
                "signal with an open encoder was not counted once");
        requireContains(gCapture.firstMessage("op=command_buffer"), "reason=encoder_active",
                        "encoder-active signal detail");
    }

    {
        reset_failure_accounting_for_tests();
        gCapture.clear();
        id<MTLCommandBuffer> buffer = [queue commandBuffer];
        [buffer renderCommandEncoderWithDescriptor:pass];
        [buffer encodeWaitForEvent:event value:1];
        [buffer commit];
        [buffer waitUntilCompleted];
        require(buffer.status == MTLCommandBufferStatusError, "wait with an open encoder did not fail");
        require(failuresOf(FailureReason::command_buffer_failed) == 1,
                "wait with an open encoder was not counted once");
        requireContains(gCapture.firstMessage("op=command_buffer"), "reason=encoder_active",
                        "encoder-active wait detail");
    }

    {
        reset_failure_accounting_for_tests();
        gCapture.clear();
        id<MTLCommandBuffer> buffer = [queue commandBuffer];
        [buffer commit];
        [buffer waitUntilCompleted];
        [buffer encodeSignalEvent:event value:2];
        require(buffer.error != nil, "after-commit signal did not fail the buffer");
        require(failuresOf(FailureReason::command_buffer_failed) == 1,
                "after-commit signal was not counted once");
        requireContains(gCapture.firstMessage("op=command_buffer"), "reason=committed",
                        "committed signal detail");
    }

    {
        reset_failure_accounting_for_tests();
        gCapture.clear();
        id<MTLCommandBuffer> buffer = [queue commandBuffer];
        [buffer commit];
        [buffer waitUntilCompleted];
        [buffer encodeWaitForEvent:event value:2];
        require(buffer.error != nil, "after-commit wait did not fail the buffer");
        require(failuresOf(FailureReason::command_buffer_failed) == 1,
                "after-commit wait was not counted once");
        requireContains(gCapture.firstMessage("op=command_buffer"), "reason=committed",
                        "committed wait detail");
    }
    puts("PASS misuse: open encoder and after-commit still fail with named reasons");
}

// ============================================================================
// notifyListener: queue resolution — the directListenerQueue helper of
// DirectCommands.inc, compiled into this test through DirectMetal.mm (the
// production helper itself, not a copy). QuartzCore passes an
// IOSurfaceSharedEventListener: no dispatchQueue accessor, the queue in the
// _dispatchQueue ivar. The pad1 S44 WindowServer abort was the unrecognized
// selector that sent. CA::CASharedEvent::force_complete expects the block to
// run, so every listener type must schedule it.
// ============================================================================

// A listener with neither a dispatchQueue accessor nor a _dispatchQueue ivar.
@interface NAMHostQueuelessListener : NSObject
@end
@implementation NAMHostQueuelessListener
@end

static char listenerQueueKey;

// One notification: register at `value`, advance the timeline to `signalTo`
// when the value is pending, and wait for the block. The block records that it
// ran and whether it ran on the listener's queue (`expect`) or on the global
// default-QoS queue (`expect == NULL`).
static void requireListenerBlock(id<MTLSharedEvent> event, id listener, uint64_t value,
                                 uint64_t signalTo, dispatch_queue_t expect, const char* what)
{
    auto ran = std::make_shared<std::atomic<bool>>(false);
    auto onQueue = std::make_shared<std::atomic<bool>>(false);
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [event notifyListener:listener atValue:value block:^(id<MTLSharedEvent>, uint64_t) {
        ran->store(true, std::memory_order_release);
        bool here = expect
            ? dispatch_get_specific(&listenerQueueKey) == (void *)1
            : dispatch_get_current_queue() == dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
        onQueue->store(here, std::memory_order_release);
        dispatch_semaphore_signal(done);
    }];
    if (signalTo > 0)
        event.signaledValue = signalTo;
    require(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0,
            "%s: the notification block did not run", what);
    require(ran->load(std::memory_order_acquire), "%s: the block did not record its run", what);
    require(onQueue->load(std::memory_order_acquire), "%s: the block did not run on its queue", what);
}

static void testListenerQueueResolution(id<MTLDevice> device)
{
    id<MTLSharedEvent> event = [device newSharedEvent];
    require(event != nil, "listener-queue fixture event returned nil");

    // (a) The real IOSurfaceSharedEventListener: the block runs on the queue the
    // listener was created with, for a value already reached AND for a pending
    // value signalled later. No exception on either path.
    Class surfaceClass = NSClassFromString(@"IOSurfaceSharedEventListener");
    require(surfaceClass != nil, "host lacks IOSurfaceSharedEventListener");
    require(![surfaceClass instancesRespondToSelector:@selector(dispatchQueue)],
            "IOSurfaceSharedEventListener gained a dispatchQueue accessor");
    dispatch_queue_t surfaceQueue = dispatch_queue_create("sharedevent.surface.listener", NULL);
    require(surfaceQueue != NULL, "could not create the surface listener queue");
    dispatch_queue_set_specific(surfaceQueue, &listenerQueueKey, (void *)1, NULL);
    id surface = [[surfaceClass alloc] initWithDispatchQueue:surfaceQueue];
    require(surface != nil, "IOSurfaceSharedEventListener init failed");
    require(directListenerQueue(surface) == surfaceQueue,
            "the helper did not resolve the surface listener's queue");
    event.signaledValue = 10;
    requireListenerBlock(event, surface, 5, 0, surfaceQueue, "surface reached");
    requireListenerBlock(event, surface, 20, 20, surfaceQueue, "surface pending");

    // (b) A listener with no dispatchQueue and no ivar: the block still runs
    // (the global default-QoS queue).
    NAMHostQueuelessListener *queueless = [NAMHostQueuelessListener new];
    require(![queueless respondsToSelector:@selector(dispatchQueue)] &&
            class_getInstanceVariable([queueless class], "_dispatchQueue") == nil,
            "the queueless fixture exposes a queue path");
    require(directListenerQueue(queueless) == dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0),
            "the helper did not fall back to the global queue");
    requireListenerBlock(event, queueless, 15, 0, NULL, "queueless reached");
    requireListenerBlock(event, queueless, 25, 25, NULL, "queueless pending");

    // (c) MTLSharedEventListener with a queue: unchanged behaviour.
    dispatch_queue_t metalQueue = dispatch_queue_create("sharedevent.metal.listener", NULL);
    require(metalQueue != NULL, "could not create the MTL listener queue");
    dispatch_queue_set_specific(metalQueue, &listenerQueueKey, (void *)1, NULL);
    MTLSharedEventListener *metal = [[MTLSharedEventListener alloc] initWithDispatchQueue:metalQueue];
    require(metal != nil && [metal respondsToSelector:@selector(dispatchQueue)],
            "MTLSharedEventListener fixture failed");
    require(directListenerQueue(metal) == metalQueue,
            "the helper did not resolve the MTL listener's queue");
    requireListenerBlock(event, metal, 20, 0, metalQueue, "MTL reached");
    requireListenerBlock(event, metal, 30, 30, metalQueue, "MTL pending");

    // (d) A nil listener: the block still runs (the global queue).
    require(directListenerQueue(nil) == dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0),
            "the helper did not fall back to the global queue for nil");
    requireListenerBlock(event, nil, 25, 0, NULL, "nil reached");
    requireListenerBlock(event, nil, 35, 35, NULL, "nil pending");
    puts("PASS listener queue: IOSurface ivar, MTL accessor, queueless and nil run the block on its queue");
}

int main()
{
    @autoreleasepool {
        const char* noReal = std::getenv("PIANO_TEST_NO_REAL_DEVICE");
        require(noReal && std::strcmp(noReal, "1") == 0, "run with PIANO_TEST_NO_REAL_DEVICE=1");
        set_failure_test_hooks(&captureClock, &captureSink);
        reset_failure_accounting_for_tests();

        setenv("NMB_DEVICE_BASE_NSOBJECT", "1", 1);
        id<MTLDevice> device = native_bridge_metal_open_direct(0x1000, 42);
        require(device != nil, "failed to open mock NAMDirectDevice");

        testRenderTransportProgress(device);
        testEventPortContract(device);
        testEventPortDeallocation(device);
        testWindowServerReplay(device);
        testForeignEventEncoding(device);
        testForeignSharedEventWait(device);
        testOrdinaryForeignEvent(device);
        testRenderOnlyCommandJoin(device);
        testMisuseStillFails(device);
        testListenerQueueResolution(device);
        puts("RESULT PASS");
        return 0;
    }
}
