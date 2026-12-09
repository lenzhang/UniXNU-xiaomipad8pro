// SPDX-License-Identifier: MIT
// Fixture around the production blocks spliced in by test-sharedevent-machport-host.py.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurfaceRef.h>
#import <IOSurface/IOSurfaceObjC.h>
#include <mach/mach.h>
#include <objc/runtime.h>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct NmbDevice;
struct NmbCommandBuffer;
using NmbSharedEventMerge = uint64_t (*)(void *, uint64_t);
using NmbSharedEventRelease = void (*)(void *);
struct NmbEvent {
    std::mutex lock;
    std::condition_variable changed;
    uint64_t value = 0;
    void *context = nullptr;
    NmbSharedEventMerge merge = nullptr;
    NmbSharedEventRelease release = nullptr;
    struct Notification { uint64_t value; void (*handler)(void *, uint64_t); void *context; };
    std::vector<Notification> notifications;
};
static NmbDevice *gDevice = reinterpret_cast<NmbDevice *>(uintptr_t{1});
static std::vector<std::string> gLogs;
#define NBLOG(...) do { \
    NSString *line = [NSString stringWithFormat:__VA_ARGS__]; \
    gLogs.emplace_back(line.UTF8String ?: "?"); \
    fprintf(stderr, "%s\n", line.UTF8String ?: "?"); \
} while (0)
static NSString *lastError() { return @"host bridge error"; }
static NSMethodSignature *bridgeMethodSignature(id, SEL) {
    return [NSMethodSignature signatureWithObjCTypes:"v@:"];
}
static void answerMissing(id, NSInvocation *) {}

@interface NBObject : NSObject
@property(atomic, copy) NSString *label;
@end
@implementation NBObject
@end

extern "C" NmbEvent *nmb_event_new(NmbDevice *, bool) { return new NmbEvent; }
extern "C" void nmb_event_release(NmbEvent *event) {
    if (!event) return;
    if (event->release) event->release(event->context);
    delete event;
}
extern "C" bool nmb_shared_event_attach(const NmbEvent *constant, void *context,
                                         NmbSharedEventMerge merge, NmbSharedEventRelease release) {
    NmbEvent *event = const_cast<NmbEvent *>(constant);
    std::lock_guard<std::mutex> held(event->lock);
    if (event->release) return false;
    event->context = context;
    event->merge = merge;
    event->release = release;
    return true;
}
static uint64_t publishEvent(NmbEvent *event, uint64_t value) {
    uint64_t merged = event->merge ? event->merge(event->context, value) : value;
    std::vector<NmbEvent::Notification> due;
    {
        std::lock_guard<std::mutex> held(event->lock);
        if (merged < event->value) merged = event->value;
        event->value = merged;
        for (auto at = event->notifications.begin(); at != event->notifications.end();) {
            if (at->value <= merged) {
                due.push_back(*at);
                at = event->notifications.erase(at);
            } else ++at;
        }
    }
    event->changed.notify_all();
    for (const auto &notification : due) notification.handler(notification.context, merged);
    return merged;
}
extern "C" uint64_t nmb_shared_event_value(const NmbEvent *event) {
    return publishEvent(const_cast<NmbEvent *>(event), 0);
}
extern "C" bool nmb_shared_event_set_value(NmbEvent *event, uint64_t value) {
    publishEvent(event, value);
    return true;
}
extern "C" bool nmb_shared_event_wait(NmbEvent *event, uint64_t value, uint64_t timeoutMS) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMS);
    while (nmb_shared_event_value(event) < value) {
        std::unique_lock<std::mutex> held(event->lock);
        if (event->value >= value) return true;
        if (event->changed.wait_until(held, deadline) == std::cv_status::timeout && event->value < value)
            return false;
    }
    return true;
}
extern "C" bool nmb_shared_event_notify(NmbEvent *event, uint64_t value,
                                         void (*handler)(void *, uint64_t), void *context) {
    if (nmb_shared_event_value(event) >= value) {
        handler(context, event->value);
        return true;
    }
    std::lock_guard<std::mutex> held(event->lock);
    event->notifications.push_back({value, handler, context});
    return true;
}
extern "C" bool nmb_command_buffer_signal_event(NmbCommandBuffer *, NmbEvent *event, uint64_t value) {
    return nmb_shared_event_set_value(event, value);
}
extern "C" bool nmb_command_buffer_wait_event(NmbCommandBuffer *, NmbEvent *event, uint64_t value) {
    return nmb_shared_event_wait(event, value, 5000);
}

// @PRODUCTION_EVENTS@

@interface NBDeviceMethods : NSObject
@end
@implementation NBDeviceMethods
// @PRODUCTION_DEVICE_METHODS@
@end

struct NBEncodedSignal { NBEvent *event; uint64_t value; };
@interface NBCommandBuffer : NBObject {
@public
    std::vector<NBEncodedSignal> encodedSignals;
}
@property(nonatomic) NmbCommandBuffer *handle;
@property(nonatomic) BOOL committed;
@property(nonatomic, copy) NSString *refusal;
- (void)refuse:(NSString *)what;
@end
@implementation NBCommandBuffer
- (void)refuse:(NSString *)what {
    self.refusal = what;
    NBLOG(@"native-metal: command buffer refused: %@", what);
}
template<class F> static void encodeLater(F &&work) { work(); }
#define ENCODE(...) encodeLater([=] { __VA_ARGS__; })
// @PRODUCTION_COMMAND_METHODS@
#undef ENCODE
@end

@interface NSObject (NAMSharedEventMachPortCheck)
- (mach_port_t)eventPort;
- (id<MTLSharedEvent>)newSharedEventWithMachPort:(mach_port_t)port;
@end

static int fail(const char *what) {
    fprintf(stderr, "FAIL: %s\n", what);
    return 1;
}
static bool refs(mach_port_t port, mach_port_right_t right, mach_port_urefs_t *count) {
    return mach_port_get_refs(mach_task_self(), port, right, count) == KERN_SUCCESS;
}
static long foreignLogCount() {
    long count = 0;
    for (const auto &line : gLogs)
        if (line == "native-metal: foreign shared-event port (cross-process not supported)") ++count;
    return count;
}

int main() {
    @autoreleasepool {
        NBDeviceMethods *device = [NBDeviceMethods new];
        NBSharedEvent *event = (NBSharedEvent *)[device newSharedEvent];
        bool missing = false;
        if (![event respondsToSelector:@selector(eventPort)]) {
            fprintf(stderr, "FAIL: NBSharedEvent eventPort selector is missing\n");
            missing = true;
        }
        if (![device respondsToSelector:@selector(newSharedEventWithMachPort:)]) {
            fprintf(stderr, "FAIL: NativeBridgeMetalDevice newSharedEventWithMachPort: selector is missing\n");
            missing = true;
        }
        if (missing) return 1;

        mach_port_t port = event.eventPort;
        mach_port_urefs_t sends = 0, receives = 0;
        if (!port || !refs(port, MACH_PORT_RIGHT_SEND, &sends) || sends != 1 ||
            !refs(port, MACH_PORT_RIGHT_RECEIVE, &receives) || receives != 1)
            return fail("eventPort did not return one send right over one event-owned receive right");
        if (event.eventPort != port) return fail("eventPort allocated more than one receive right");
        if (mach_port_deallocate(mach_task_self(), port) != KERN_SUCCESS)
            return fail("could not release the repeated eventPort send right");
        printf("PASS eventPort: stable receive right, valid make-send right\n");

        id<MTLSharedEvent> other = [device newSharedEventWithMachPort:port];
        if (other != event) return fail("mach-port import did not return the same NBSharedEvent");
        event.signaledValue = 41;
        if (other.signaledValue != 41) return fail("signaledValue did not cross the mach-port round trip");
        other.signaledValue = 42;
        if (event.signaledValue != 42) return fail("setSignaledValue did not cross back");
        printf("PASS newSharedEventWithMachPort: same object and timeline in both directions\n");

        auto waiting = std::async(std::launch::async, [event] {
            return [event waitUntilSignaledValue:73 timeoutMS:5000];
        });
        NBCommandBuffer *buffer = [NBCommandBuffer new];
        [buffer encodeSignalEvent:other value:73];
        if (waiting.wait_for(std::chrono::seconds(5)) != std::future_status::ready || !waiting.get())
            return fail("command-buffer signal did not release the other reference's CPU wait");
        dispatch_semaphore_t notified = dispatch_semaphore_create(0);
        MTLSharedEventListener *listener = [[MTLSharedEventListener alloc]
            initWithDispatchQueue:dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0)];
        __block BOOL notificationOK = NO;
        [event notifyListener:listener atValue:74 block:^(id<MTLSharedEvent> observed, uint64_t value) {
            notificationOK = observed == other && value >= 74;
            dispatch_semaphore_signal(notified);
        }];
        [buffer encodeSignalEvent:other value:74];
        if (dispatch_semaphore_wait(notified, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)))
            return fail("command-buffer signal did not notify the other reference's listener");
        if (!notificationOK) return fail("listener observed another event or an older value");
        printf("PASS encodeSignalEvent: CPU wait and notifyListener released across the round trip\n");

        for (int index = 0; index < 10000; ++index) {
            @autoreleasepool {
                mach_port_t roundTrip = event.eventPort;
                id<MTLSharedEvent> opened = [device newSharedEventWithMachPort:roundTrip];
                if (opened != event) return fail("a round trip returned another event");
                if (mach_port_deallocate(mach_task_self(), roundTrip) != KERN_SUCCESS)
                    return fail("a round-trip send right could not be released");
            }
        }
        mach_port_urefs_t afterSends = 0, afterReceives = 0;
        if (!refs(port, MACH_PORT_RIGHT_SEND, &afterSends) || afterSends != 0 ||
            !refs(port, MACH_PORT_RIGHT_RECEIVE, &afterReceives) || afterReceives != receives)
            return fail("caller-deallocated round trips did not return send rights to zero");
        if (event.eventPort != port || !refs(port, MACH_PORT_RIGHT_SEND, &afterSends) || afterSends != 1)
            return fail("eventPort did not recreate its send right after urefs reached zero");
        printf("PASS 10000 caller-deallocated round trips: zero send urefs, then one recreated\n");

        for (int index = 0; index < 70000; ++index) {
            if (event.eventPort != port)
                return fail("eventPort failed while the caller retained every send right");
        }
        mach_port_urefs_t retainedSends = 0;
        if (!refs(port, MACH_PORT_RIGHT_SEND, &retainedSends) || retainedSends > 1)
            return fail("70000 caller-retained eventPort calls accumulated more than one send right");
        if (event.eventPort != port)
            return fail("eventPort was invalid after caller-retained calls");
        if ([device newSharedEventWithMachPort:port] != event)
            return fail("mach-port import changed events after caller-retained calls");
        printf("PASS 70000 caller-retained eventPort calls: send urefs %u, port and event stable\n", retainedSends);

        mach_port_t dyingPort = MACH_PORT_NULL;
        {
            NBSharedEvent *dying = (NBSharedEvent *)[device newSharedEvent];
            __weak NBSharedEvent *weakDying = dying;
            dyingPort = dying.eventPort;
            if (mach_port_deallocate(mach_task_self(), dyingPort) != KERN_SUCCESS)
                return fail("could not release the dealloc fixture's send right");
            dying = nil;
            if (weakDying) return fail("event dealloc did not run");
        }
        mach_port_urefs_t deadReceive = 0;
        if (refs(dyingPort, MACH_PORT_RIGHT_RECEIVE, &deadReceive))
            return fail("event dealloc leaked its receive right");
        if ([device newSharedEventWithMachPort:dyingPort])
            return fail("event dealloc left a live port-table entry");
        printf("PASS event dealloc: weak-table entry and receive right released\n");

        mach_port_t foreign = MACH_PORT_NULL;
        if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &foreign) != KERN_SUCCESS)
            return fail("could not allocate a foreign-port fixture");
        for (int index = 0; index < 3; ++index)
            if ([device newSharedEventWithMachPort:foreign]) return fail("a foreign port returned an event");
        if ([device newSharedEventWithMachPort:MACH_PORT_NULL]) return fail("MACH_PORT_NULL returned an event");
        if (foreignLogCount() != 1) return fail("foreign-port refusal was not logged exactly once");
        kern_return_t foreignReleased = mach_port_mod_refs(mach_task_self(), foreign, MACH_PORT_RIGHT_RECEIVE, -1);
        if (foreignReleased != KERN_SUCCESS) {
            fprintf(stderr, "FAIL: foreign receive-right release returned %d for port %u\n", foreignReleased, foreign);
            return fail("could not release the foreign-port fixture");
        }
        printf("PASS foreign ports: nil, no crash, one process-wide log line\n");

        NBCommandBuffer *diagnostic = [NBCommandBuffer new];
        [diagnostic encodeSignalEvent:(id<MTLEvent>)[NSObject new] value:1];
        if (![diagnostic.refusal containsString:@"NSObject"]) return fail("foreign-event refusal omitted the class name");
        [diagnostic encodeSignalEvent:nil value:1];
        if (![diagnostic.refusal containsString:@"nil"]) return fail("nil-event refusal omitted the nil class marker");
        printf("PASS foreign-event diagnostics: class name and nil are named\n");
        if (mach_port_deallocate(mach_task_self(), port) != KERN_SUCCESS)
            return fail("could not release the original send right");
        other = nil;
        event = nil;
        printf("RESULT PASS\n");
        return 0;
    }
}
