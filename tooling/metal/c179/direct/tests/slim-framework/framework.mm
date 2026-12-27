/* SPDX-License-Identifier: MIT */
// What a client sees of a command buffer's transitions. The client cases use Metal's own interface only and run on this Mac's
// device (--reference) and on the real frontend, whose GPU here is a block that ends at once. The Direct cases ask for what
// Metal's base class cannot give: it aborts on a handler that comes after the commit, hangs on a buffer that a handler of its
// own waits for, and runs the completed handlers while a scheduled one still runs.
// callback-order and committers-lock follow commands.callback-order and commands.handlers-want-the-committers-lock of
// tests/metal/conformance/cases/CommandBuffers.mm, onepluspad-2pro-macos 8ba1bacd (behavior, no text).
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#include <atomic>
#include <dispatch/dispatch.h>

static std::atomic<uint64_t> groupsMade;
static dispatch_group_t countedGroup() { ++groupsMade; return dispatch_group_create(); }
#define dispatch_group_create() countedGroup()
#define IOSurfaceIncrementUseCount(s) ((void)(s))
#define IOSurfaceDecrementUseCount(s) ((void)(s))
#include "DirectMetal.mm"
#include "DirectFailureAccounting.cpp"
#include "DriverStats.cpp"
#include "clock.inc"
#include <libproc.h>

extern "C" void piano_render_set_metal_residency_stats(void (*)(uint64_t*, uint64_t*)) {}
thread_local render::RenderResidencyScope* render::RenderResidencyScope::active_ = nullptr;
bool render::RuntimeTrace::any_heap_capturing() { return false; }

// The worker's GPU part. With `gated`, a buffer waits for the test to issue it.
@interface HostCommand : NAMDirectCommandBuffer {
@public
    dispatch_semaphore_t issue;
}
@end
@implementation HostCommand
- (DirectTaskResult)prepareTasksFrom:(NSUInteger)first
{
    if (issue && !self.error) {
        dispatch_semaphore_wait(issue, DISPATCH_TIME_FOREVER);
        [self markScheduledAfterSubmitting:DirectScheduleReason::existingIssue];
        dispatch_semaphore_wait(issue, DISPATCH_TIME_FOREVER);
    }
    return {nil, [^{ [self finishExecution]; } copy]};
}
@end
@implementation NAMDirectQueue (Host)
- (id<MTLCommandBuffer>)commandBuffer
{
    auto* buffer = [HostCommand new];
    buffer.queue = self;
    return buffer;
}
@end

@protocol AsyncWaits
- (void)__waitUntilScheduledAsync:(MTLCommandBufferHandler)handler;
- (void)__waitUntilCompletedAsync:(MTLCommandBufferHandler)handler;
@end
using Commands = id<MTLCommandBuffer>;

static id<MTLDevice> reference;
static id<MTLCommandQueue> makeQueue() { return reference ? [reference newCommandQueue] : [NAMDirectQueue new]; }

static int failures;
static void check(bool ok, const char* what)
{
    if (!ok && ++failures <= 3)
        std::fprintf(stderr, "    %s\n", what);
}
static bool arrives(dispatch_semaphore_t signal, double seconds = 1)
{
    return !dispatch_semaphore_wait(signal, dispatch_time(DISPATCH_TIME_NOW, int64_t(seconds * NSEC_PER_SEC)));
}
static dispatch_semaphore_t flag() { return dispatch_semaphore_create(0); }

// ---- the client cases

static void callbackOrder()
{
    struct Steps { std::atomic<int> next{0}; int at[4] = {-1, -1, -1, -1}; };
    auto queue = makeQueue();
    for (int i = 0; i < 50; ++i) @autoreleasepool {
        auto steps = std::make_shared<Steps>();
        Commands commands = [queue commandBuffer];
        check(commands.status == MTLCommandBufferStatusNotEnqueued, "a new buffer is not enqueued");
        for (int n = 0; n < 2; ++n) {
            [commands addScheduledHandler:^(Commands which) {
                usleep(200);
                check(which.status >= MTLCommandBufferStatusScheduled, "a scheduled handler sees the status Scheduled");
                steps->at[n] = steps->next++;
            }];
            [commands addCompletedHandler:^(Commands which) {
                usleep(200);
                check(which.status == MTLCommandBufferStatusCompleted, "a completed handler sees the status Completed");
                steps->at[2 + n] = steps->next++;
            }];
        }
        [commands commit];
        [commands waitUntilScheduled];
        check(steps->at[0] == 0 && steps->at[1] == 1, "waitUntilScheduled returns after the scheduled handlers");
        [commands waitUntilCompleted];
        check(steps->at[2] == 2 && steps->at[3] == 3, "waitUntilCompleted returns after the completed handlers");
        check(commands.status == MTLCommandBufferStatusCompleted && !commands.error, "it completed");
    }
}

static void committersLock()
{
    auto lock = std::make_shared<std::mutex>();
    auto queue = makeQueue();
    for (int i = 0; i < 50; ++i) @autoreleasepool {
        auto scheduled = std::make_shared<std::atomic<bool>>(false);
        Commands commands = [queue commandBuffer];
        [commands addScheduledHandler:^(Commands) {
            std::lock_guard held(*lock);
            *scheduled = true;
        }];
        [commands addCompletedHandler:^(Commands) { check(*scheduled, "completed handlers run after the scheduled ones"); }];
        {
            std::lock_guard held(*lock);
            [commands commit];
            usleep(500);
        }
        [commands waitUntilCompleted];
        check(*scheduled, "both ran");
    }
}

// A renderer hands a frame on under its lock while the last frame's completed handler wants that lock.
static void scheduledUnderLock(id<MTLCommandQueue> queue, id<MTLCommandQueue> other)
{
    auto lock = std::make_shared<std::mutex>();
    auto entered = flag();
    Commands last = [other commandBuffer], frame = [queue commandBuffer];
    [last addCompletedHandler:^(Commands) {
        dispatch_semaphore_signal(entered);
        std::lock_guard held(*lock);
    }];
    auto handed = std::make_shared<std::atomic<bool>>(false);
    [frame addScheduledHandler:^(Commands) { *handed = true; }];
    std::lock_guard held(*lock);
    [last commit];
    check(arrives(entered), "the last frame completes");
    [frame commit];
    [frame waitUntilScheduled];
    check(*handed, "the frame's scheduled handler ran although a completed one is blocked");
}
static void lockAcrossQueues() { scheduledUnderLock(makeQueue(), makeQueue()); }
// Metal itself hangs here.
static void lockInOneQueue()
{
    auto queue = makeQueue();
    scheduledUnderLock(queue, queue);
}

// Queues are independent: a handler of one can wait for a handler of another.
static void peerQueues()
{
    auto queue = makeQueue(), peer = makeQueue();
    auto entered = flag(), signal = flag(), left = flag();
    __block bool arrived = false;
    Commands waiting = [queue commandBuffer], signalling = [peer commandBuffer];
    [waiting addScheduledHandler:^(Commands) {
        dispatch_semaphore_signal(entered);
        arrived = arrives(signal);
        dispatch_semaphore_signal(left);
    }];
    [signalling addScheduledHandler:^(Commands) { dispatch_semaphore_signal(signal); }];
    [waiting commit];
    check(arrives(entered), "the first queue's handler runs");
    [signalling commit];
    check(arrives(left, 2) && arrived, "the other queue's scheduled handler runs meanwhile");
}

static void asyncWaiters()
{
    auto queue = makeQueue();
    for (int i = 0; i < 50; ++i) @autoreleasepool {
        auto order = std::make_shared<std::atomic<int>>(0);
        auto left = flag();
        Commands commands = [queue commandBuffer];
        auto add = [&](int digit) { return ^(Commands which) { check(which != nil, "a buffer comes"); *order = *order * 10 + digit; }; };
        [(id<AsyncWaits>)commands __waitUntilScheduledAsync:add(2)];
        [commands addScheduledHandler:add(1)];
        [commands addCompletedHandler:^(Commands which) {
            // Its own scheduled waiters may still run: only the scheduled handlers come before.
            check(*order == 1 || *order == 12, "after the scheduled handler");
            check(which.status == MTLCommandBufferStatusCompleted, "completed");
            usleep(200);
        }];
        [(id<AsyncWaits>)commands __waitUntilCompletedAsync:^(Commands) { dispatch_semaphore_signal(left); }];
        [commands commit];
        check(arrives(left), "a waiter that came before the commit is called");
        check(*order == 12, "handlers run before the waiters, once");
        [commands waitUntilCompleted];
        __block int late = 0;
        [(id<AsyncWaits>)commands __waitUntilScheduledAsync:^(Commands) { ++late; }];
        [(id<AsyncWaits>)commands __waitUntilCompletedAsync:^(Commands) { ++late; }];
        check(late == 2, "a waiter that comes afterwards is called at once");
    }
}

static void enqueueOrder()
{
    auto queue = makeQueue();
    auto order = std::make_shared<std::atomic<int>>(0);
    auto* buffers = [NSMutableArray<Commands> array];
    for (int i = 1; i <= 3; ++i) {
        Commands commands = [queue commandBuffer];
        [commands enqueue];
        check(commands.status == MTLCommandBufferStatusEnqueued, "enqueued");
        [commands addScheduledHandler:^(Commands) { *order = *order * 10 + i; }];
        [commands addCompletedHandler:^(Commands) { *order = *order * 10 + i + 3; }];
        [buffers addObject:commands];
    }
    [buffers[2] commit];
    [buffers[1] commit];
    usleep(20000);
    check(*order == 0 && buffers[2].status == MTLCommandBufferStatusCommitted, "nothing overtakes an enqueued buffer");
    [buffers[0] commit];
    [buffers[2] waitUntilCompleted];
    int scheduled = 0, completed = 0;
    for (int all = *order, tens = 1, digit; (digit = all % 10); all /= 10, tens *= 10)
        (digit > 3 ? completed : scheduled) = (digit > 3 ? completed * 10 + digit : scheduled * 10 + digit);
    check(scheduled == 321 && completed == 654, "handlers run in the order of the enqueues");
}

// Waiters on several threads race the completion.
static void completionRace()
{
    auto queue = makeQueue();
    auto wrong = std::make_shared<std::atomic<int>>(0);
    for (int i = 0; i < 300; ++i) @autoreleasepool {
        auto scheduled = std::make_shared<std::atomic<int>>(0), completed = std::make_shared<std::atomic<int>>(0);
        Commands commands = [queue commandBuffer];
        [commands addScheduledHandler:^(Commands) { ++*scheduled; }];
        [commands addCompletedHandler:^(Commands) { ++*completed; }];
        [commands commit];
        auto waiters = dispatch_group_create();
        for (int n = 0; n < 4; ++n)
            dispatch_group_async(waiters, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                if (n & 1) {
                    [commands waitUntilScheduled];
                    if (*scheduled != 1 || commands.status < MTLCommandBufferStatusScheduled) ++*wrong;
                }
                [commands waitUntilCompleted];
                if (*scheduled != 1 || *completed != 1 || commands.status != MTLCommandBufferStatusCompleted) ++*wrong;
            });
        dispatch_group_wait(waiters, DISPATCH_TIME_FOREVER);
    }
    check(!*wrong, "whoever waits finds the status set and every handler called once");
}

static void debugGroups()
{
    Commands commands = [makeQueue() commandBuffer];
    commands.label = @"frame";
    [commands pushDebugGroup:@"outer"];
    [commands pushDebugGroup:@"inner"];
    [commands popDebugGroup];
    [commands popDebugGroup];
    __block bool named = false;
    [commands addCompletedHandler:^(Commands which) { named = [which.label isEqualToString:@"frame"]; }];
    [commands commit];
    [commands waitUntilCompleted];
    check(named && !commands.error, "names and groups change nothing");
}

// Metal tells the handlers of a buffer nobody commits as it goes: a frame that is given up returns its semaphore this way.
static void dropped()
{
    auto order = std::make_shared<std::atomic<int>>(0);
    __weak id kept;
    @autoreleasepool {
        id token = [NSObject new];
        kept = token;
        Commands commands = [makeQueue() commandBuffer];
        [commands addScheduledHandler:^(Commands which) {
            check(token && which.status == MTLCommandBufferStatusNotEnqueued, "it was not even enqueued");
            *order = *order * 10 + 1;
        }];
        [commands addCompletedHandler:^(Commands which) {
            check(token && !which.error, "that is no error");
            *order = *order * 10 + 2;
        }];
        check(!*order, "not before it goes");
    }
    check(*order == 12, "a dropped buffer tells its handlers, once");
    check(!kept, "and frees them");
}

// ---- the Direct cases

static void onQueue(id<MTLCommandQueue> queue, dispatch_queue_t completions) { [(NAMDirectQueue*)queue setCompletionQueue:completions]; }

// Completed handlers run on the queue a client sets, in the order of the commits, and that queue never waits for a scheduled one.
static void clientQueue()
{
    static char key;
    auto client = dispatch_queue_create("client", DISPATCH_QUEUE_SERIAL);
    dispatch_queue_set_specific(client, &key, &key, nullptr);
    auto queue = makeQueue();
    onQueue(queue, client);
    auto order = std::make_shared<std::atomic<int>>(0);
    auto entered = flag(), resume = flag(), free = flag();
    Commands last = nil;
    for (int i = 1; i <= 4; ++i) {
        last = [queue commandBuffer];
        if (i == 1)
            [last addScheduledHandler:^(Commands) {
                check(!dispatch_get_specific(&key), "scheduled handlers stay off the client's queue");
                dispatch_semaphore_signal(entered);
                arrives(resume);
            }];
        [last addCompletedHandler:^(Commands) {
            check(dispatch_get_specific(&key), "completed handlers run on the client's queue");
            *order = *order * 10 + i;
        }];
        [last commit];
    }
    check(arrives(entered), "the scheduled handler runs");
    usleep(20000);
    dispatch_async(client, ^{ dispatch_semaphore_signal(free); });
    check(arrives(free, .5) && !*order, "a scheduled handler holds up the completed ones, not the client's queue");
    dispatch_semaphore_signal(resume);
    [last waitUntilCompleted];
    check(*order == 1234, "in the order of the commits");
}

static void reentrantWaits()
{
    for (bool custom : {false, true}) {
        auto queue = makeQueue();
        if (custom)
            onQueue(queue, dispatch_queue_create("client", DISPATCH_QUEUE_SERIAL));
        auto left = flag(), resume = flag(), outcome = flag();
        Commands commands = [queue commandBuffer];
        [commands addScheduledHandler:^(Commands which) {
            [which waitUntilScheduled];
            [which waitUntilCompleted];
            check(which.status == MTLCommandBufferStatusCompleted, "the outcome is out while a scheduled handler still runs");
            dispatch_semaphore_signal(outcome);
            arrives(resume);
        }];
        __block bool early = true;
        [commands addCompletedHandler:^(Commands which) {
            [which waitUntilScheduled];
            [which waitUntilCompleted];
            check(!early, "completed handlers wait for the scheduled one to return");
            dispatch_semaphore_signal(left);
        }];
        [commands commit];
        check(arrives(outcome), "a scheduled handler can wait for its own buffer");
        usleep(20000);
        early = false;
        dispatch_semaphore_signal(resume);
        check(arrives(left), "a completed handler can wait for its own buffer");
        [commands waitUntilCompleted];
    }
}

static void lateHandlers()
{
    auto queue = makeQueue();
    for (int i = 0; i < 200; ++i) @autoreleasepool {
        auto last = std::make_shared<std::array<std::atomic<int>, 2>>();
        auto left = dispatch_group_create();
        Commands commands = [queue commandBuffer];
        auto add = [&](int number, bool scheduled) {
            dispatch_group_enter(left);
            auto handler = ^(Commands which) {
                check((*last)[scheduled].exchange(number) == number - 1, "each handler once, in the order they were added");
                check(which.status >= (scheduled ? MTLCommandBufferStatusScheduled : MTLCommandBufferStatusCompleted), "not early");
                dispatch_group_leave(left);
            };
            scheduled ? [commands addScheduledHandler:handler] : [commands addCompletedHandler:handler];
        };
        for (int n = 1; n <= 40; ++n) {
            add(n, true);
            add(n, false);
            if (n == 2)
                [commands commit];
        }
        check(!dispatch_group_wait(left, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)), "none is lost");
    }
}

static void errors()
{
    for (bool enqueue : {false, true}) {
        auto queue = makeQueue();
        auto order = std::make_shared<std::atomic<int>>(0);
        Commands failed = [queue commandBuffer], next = [queue commandBuffer];
        [(NAMDirectCommandBuffer*)failed fail:@"before the enqueue"];
        [failed addScheduledHandler:^(Commands) { *order = *order * 10 + 1; }];
        [failed addCompletedHandler:^(Commands which) {
            check(which.status == MTLCommandBufferStatusError && which.error, "a completed handler sees the error");
            *order = *order * 10 + 2;
        }];
        if (enqueue)
            [failed enqueue];
        [failed commit];
        [next commit];
        [next waitUntilCompleted];
        [failed waitUntilCompleted];
        check(failed.status == MTLCommandBufferStatusError && [failed.error.localizedDescription containsString:@"enqueue"],
              "whoever waits sees the first error");
        check(*order == 12 && next.status == MTLCommandBufferStatusCompleted && !next.error, "once each, and the next is sound");
    }
}

// A buffer that writes a surface is scheduled when it is issued, not before, whoever waits and however.
static void surfaceWriter()
{
    auto& state = *gDirectDeviceState;
    auto queue = makeQueue();
    auto* writer = (HostCommand*)[queue commandBuffer];
    auto* next = (HostCommand*)[queue commandBuffer];
    writer->issue = flag();
    [writer addPresent:^{}];   // defers the scheduled point as a surface writer does
    auto scheduled = flag(), asynchronous = flag(), returned = flag();
    [writer addScheduledHandler:^(Commands) { dispatch_semaphore_signal(scheduled); }];
    [writer __waitUntilScheduledAsync:^(Commands) { dispatch_semaphore_signal(asynchronous); }];
    [writer commit];
    [next commit];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        [writer waitUntilScheduled];
        dispatch_semaphore_signal(returned);
    });
    check(!arrives(scheduled, .05) && !arrives(asynchronous, .01) && !arrives(returned, .01) &&
          writer.status == MTLCommandBufferStatusCommitted, "nobody hears of a writer before its issue");
    dispatch_semaphore_signal(writer->issue);
    check(arrives(scheduled) && arrives(asynchronous) && arrives(returned) &&
          writer.status == MTLCommandBufferStatusScheduled, "everybody does at its issue, before the GPU is done");
    dispatch_semaphore_signal(writer->issue);
    [next waitUntilCompleted];
    [writer waitUntilCompleted];
    check(!state.scheduled.timeouts && !state.completed.timeouts && !state.handlers.timeouts, "no wait gave up");
}

// An enqueued buffer that is dropped, and one that is kept and never committed.
static void parkedQueue()
{
    auto queue = makeQueue();
    auto gone = std::make_shared<std::atomic<int>>(0);
    @autoreleasepool {
        Commands reserved = [queue commandBuffer];
        [reserved addCompletedHandler:^(Commands) { ++*gone; }];
        [reserved enqueue];
    }
    check(*gone == 1, "a dropped reservation tells its handler");
    Commands behind = [queue commandBuffer];
    [behind commit];
    [behind waitUntilCompleted];
    check(behind.status == MTLCommandBufferStatusCompleted, "a dropped reservation holds nobody up");
    Commands hole = [queue commandBuffer], blocked = [queue commandBuffer];
    [hole enqueue];
    auto order = std::make_shared<std::atomic<int>>(0);
    [blocked addScheduledHandler:^(Commands) { *order = *order * 10 + 1; }];
    [blocked addCompletedHandler:^(Commands which) { *order = *order * 10 + (which.error ? 2 : 3); }];
    [blocked commit];
    check(blocked.status == MTLCommandBufferStatusCommitted, "held behind the hole");
    [blocked waitUntilCompleted];
    check(blocked.status == MTLCommandBufferStatusError && *order == 12, "it fails in the end, both handlers once");
    [hole commit];
    [hole waitUntilCompleted];
    check(hole.status == MTLCommandBufferStatusCompleted, "the late commit still runs");
}

// What one buffer costs. Instructions of all threads: the load of the machine does not count.
static uint64_t instructions()
{
    rusage_info_v4 usage{};
    proc_pid_rusage(getpid(), RUSAGE_INFO_V4, (rusage_info_t*)&usage);
    return usage.ri_instructions;
}
static void cost()
{
    std::printf("    instance bytes: %zu\n", class_getInstanceSize(NAMDirectCommandBuffer.class));
    auto queue = makeQueue();
    const char* names[] = {"no handler", "completed handler", "both handlers"};
    for (int handlers = 0; handlers < 3; ++handlers) {
        constexpr int count = 20000;
        double best = 1e30;
        uint64_t groups = 0;
        for (int round = 0; round < 4; ++round) {
            const auto groupsBefore = groupsMade.load();
            const auto before = instructions();
            for (int i = 0; i < count; ++i) @autoreleasepool {
                Commands commands = [queue commandBuffer];
                if (handlers == 2) [commands addScheduledHandler:^(Commands) {}];
                if (handlers >= 1) [commands addCompletedHandler:^(Commands) {}];
                [commands commit];
                if (i % 8 == 7) [commands waitUntilCompleted];
            }
            dispatch_sync(gDirectDeviceState->cleanup, ^{});
            best = std::min(best, double(instructions() - before) / count);
            groups = groupsMade - groupsBefore;
        }
        std::printf("    %s: %.0f instructions, %.2f dispatch groups a buffer\n", names[handlers], best, double(groups) / count);
    }
}

struct Case { const char* name; void (*run)(); bool client; };
static constexpr Case cases[] = {
    {"callback-order", callbackOrder, true}, {"committers-lock", committersLock, true},
    {"lock-across-queues", lockAcrossQueues, true}, {"peer-queues", peerQueues, true},
    {"async-waiters", asyncWaiters, true}, {"enqueue-order", enqueueOrder, true},
    {"completion-race", completionRace, true}, {"debug-groups", debugGroups, true}, {"dropped", dropped, true},
    {"client-queue", clientQueue, false}, {"reentrant-waits", reentrantWaits, false}, {"late-handlers", lateHandlers, false}, {"errors", errors, false},
    {"surface-writer", surfaceWriter, false}, {"parked-queue", parkedQueue, false},
    {"lock-in-one-queue", lockInOneQueue, false}, {"cost", cost, false},
};

int main(int count, char** words)
{
    @autoreleasepool {
        const std::string_view first = count > 1 ? words[1] : "";
        if (first == "--list") {
            for (const auto& one : cases)
                std::printf("%s %s\n", one.name, one.client ? "client" : "direct");
            return 0;
        }
        if (first == "--reference") {
            reference = MTLCreateSystemDefaultDevice();
        } else {
            directrecord::gGate = directrecord::kOff;
            gDirectDeviceState = new DirectDeviceState;
            auto& state = *gDirectDeviceState;
            state.worker = dispatch_queue_create("host.worker", DISPATCH_QUEUE_SERIAL);
            state.cleanup = dispatch_queue_create("host.cleanup", DISPATCH_QUEUE_SERIAL);
            state.callbacks = dispatch_queue_create("host.callbacks", DISPATCH_QUEUE_SERIAL);
            state.presentation = dispatch_queue_create("host.presentation", DISPATCH_QUEUE_SERIAL);
            dispatch_queue_set_specific(state.worker, &state.worker, &state, nullptr);
            dispatch_queue_set_specific(state.cleanup, &state.cleanup, &state, nullptr);
            dispatch_queue_set_specific(state.callbacks, &state.callbacks, &state, nullptr);
            piano::direct::set_failure_test_hooks(nullptr, [](const auto&) noexcept {});
        }
        for (const auto& one : cases)
            if (one.name == std::string_view(words[count - 1]))
                one.run();
        std::fflush(nullptr);
        std::_Exit(failures != 0);
    }
}
